/** @brief 历史接纳之外的会话控制、配额与导出/清理 worker。 */
#include "service/history_service.h"
#include "domain/protocol_interaction_hub.h"
#include "domain/user.h"
#include "base/time_stamp.h"
#include "base/util.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <map>
#include <set>
#include <thread>

namespace kit_domain {
namespace {
using Clock=std::chrono::steady_clock;
int64_t Now() { return kit_muduo::TimeStamp::NowMs(); }
struct ServiceError { HistoryError error; };
void Check(bool condition,HistoryErrorCode code,const char* message)
{ if(!condition) { throw ServiceError{{code,message}}; } }
template<class T> T Value(HistoryResult<T> result)
{ if(!result.ok()) { throw ServiceError{std::move(result.error)}; } return std::move(result.val); }
void Value(HistoryResult<void> result)
{ if(!result.ok()) { throw ServiceError{std::move(result.error)}; } }
template<class Fn> auto Run(Fn fn)->HistoryResult<std::invoke_result_t<Fn>>
{
    using T=std::invoke_result_t<Fn>; HistoryResult<T> out;
    try { if constexpr(std::is_void_v<T>) { fn(); } else { out.val=fn(); } }
    catch(const ServiceError& error) { out.error=error.error; }
    catch(const std::exception&) { out.error={HistoryErrorCode::kInternalError,"history service operation failed"}; }
    return out;
}
}
struct HistoryService::Impl
{
    struct Runtime
    {
        std::mutex control;
        HistoryRuntimeBinding binding;
        bool running{false};
        bool draining{false};
    };
    std::shared_ptr<HistoryRepoInterface> repo;
    HistoryServiceConfig config;
    AccessCheck check;
    std::function<std::string(kit_muduo::HttpContextPtr,int64_t)> project_name;
    std::shared_ptr<HistoryCaptureSink> sink;
    std::mutex registry_mutex;
    std::map<int64_t,std::shared_ptr<Runtime>> runtimes;
    // worker 的建库/配额/保存只持有此锁；从不申请 Runtime::control。
    std::mutex write_mutex;
    std::mutex lifecycle_mutex;
    std::mutex worker_mutex;
    std::condition_variable wake;
    std::thread worker;
    std::atomic_bool stopping{false};
    std::atomic_bool started{false};
    std::atomic_bool degraded{false};
    std::atomic_bool worker_running{false};
    std::atomic<int64_t> last_reconcile_ms{0};
    std::atomic<uint64_t> export_completed{0};
    std::atomic<uint64_t> export_failed{0};
    std::mutex gap_mutex;
    struct Boundary { HistorySessionId id; std::string gap_id; int64_t at; };
    std::vector<Boundary> boundaries;

    std::shared_ptr<Runtime> Control(int64_t project)
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        auto& runtime=runtimes[project]; if(!runtime) { runtime=std::make_shared<Runtime>(); }
        return runtime;
    }
    std::vector<std::shared_ptr<Runtime>> Controls()
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        std::vector<std::shared_ptr<Runtime>> out;
        for(const auto& entry:runtimes) { out.push_back(entry.second); } return out;
    }
    void Access(kit_muduo::HttpContextPtr ctx,int64_t project,bool admin=false)
    { Check(ctx && check && check(ctx,project,admin),HistoryErrorCode::kForbidden,"history access forbidden"); }
    int64_t Actor(kit_muduo::HttpContextPtr ctx,int64_t supplied)
    {
        const auto user=CurrentUserFromContext(ctx);
        Check(user.user_id>0 && user.user_id==supplied,HistoryErrorCode::kForbidden,"history actor does not match current user");
        return user.user_id;
    }
    HistorySession Lazy(const HistoryRuntimeBinding& binding)
    {
        auto result=repo->GetSession(binding.session_id);
        if(result.ok())
        {
            Check(result.val.project_id==binding.project_id && result.val.owner_user_id==binding.owner_user_id,
                HistoryErrorCode::kConflict,"history binding identity mismatch");
            return result.val;
        }
        if(result.error.code!=HistoryErrorCode::kNotFound) { throw ServiceError{result.error}; }
        HistorySession session;
        session.id=binding.session_id; session.project_id=binding.project_id; session.owner_user_id=binding.owner_user_id;
        session.quota_bytes=config.session_quota_bytes; session.quota_records=config.session_quota_records;
        session.started_at_ms=session.last_activity_ms=Now();
        auto created=repo->OpenSession(session);
        if(!created.ok())
        {
            auto reread=repo->GetSession(session.id);
            if(reread.ok() && reread.val.project_id==binding.project_id && reread.val.owner_user_id==binding.owner_user_id) { return reread.val; }
            throw ServiceError{created.error};
        }
        return created.val;
    }
    void BindNext(Runtime& runtime,bool lazy)
    {
        runtime.binding.session_id=kit_muduo::GenerateUuidV7(); runtime.binding.lazy_create=lazy;
        sink->registerSession(runtime.binding);
    }
    void Transition(const HistorySession& next,HistorySessionState previous,HistorySessionAuditAction action,
        std::optional<int64_t> actor,const std::optional<HistorySessionGap>& gap,const char* kind)
    {
        const int64_t at=Now();
        HistorySessionAudit audit{kit_muduo::GenerateUuidV7(),next.id,action,actor,"history session state changed",at};
        HistoryNotification event{0,next.owner_user_id,kind,1,
            {{"session_id",next.id},{"project_id",next.project_id},{"at_ms",at}},at};
        event.payload["operator_user_id"]=actor ? nlohmann::json(*actor) : nlohmann::json(nullptr);
        Value(repo->CommitSessionTransition(next,previous,audit,gap,event));
    }
    HistorySession Change(Runtime& runtime,const HistorySessionId& id,HistorySessionState target,
        HistorySessionAuditAction action,std::optional<int64_t> actor,HistorySessionGapReason pause_reason,bool next_session)
    {
        auto session=Value(repo->GetSession(id)); const auto previous=session.state;
        Check(previous!=HistorySessionState::kSealed,HistoryErrorCode::kConflict,"sealed history session is terminal");
        if(target==HistorySessionState::kRecording)
        {
            Check(runtime.running && runtime.binding.session_id==id && previous==HistorySessionState::kPaused && !runtime.draining,
                HistoryErrorCode::kConflict,"history session cannot resume without its current runtime");
            std::string error; Check(session.resume(Now(),error),HistoryErrorCode::kConflict,"history session cannot resume");
            session.last_activity_ms=Now();
            const auto gaps=Value(repo->ListGaps(id));
            std::string gap_id;
            for(const auto& gap:gaps) { if(!gap.to_ms) { gap_id=gap.id; break; } }
            Check(!gap_id.empty(),HistoryErrorCode::kConflict,"paused history session has no open gap");
            Transition(session,previous,action,actor,std::nullopt,"session_resumed");
            const auto opened=sink->openAdmission(id);
            auto extended=repo->ExtendGapBoundary(id,gap_id,opened);
            if(!extended.ok())
            {
                degraded=true; std::lock_guard<std::mutex> lock(gap_mutex);
                boundaries.push_back({id,gap_id,opened});
            }
            return Value(repo->GetSession(id));
        }
        Check(target==HistorySessionState::kSealed || previous==HistorySessionState::kRecording,
            HistoryErrorCode::kConflict,"history session is already paused");
        const bool current=runtime.running && runtime.binding.session_id==id;
        int64_t closed=Now();
        if(current)
        {
            closed=sink->closeAdmission(id); runtime.draining=true;
            auto drained=sink->drainSession(id,Clock::now()+std::chrono::milliseconds(config.drain_timeout_ms));
            if(!drained.ok()) { degraded=true; throw ServiceError{drained.error}; }
        }
        std::string error; std::optional<HistorySessionGap> gap;
        if(target==HistorySessionState::kPaused)
        {
            Check(session.pause(closed,error),HistoryErrorCode::kConflict,"history session cannot pause");
            gap=HistorySessionGap{kit_muduo::GenerateUuidV7(),id,pause_reason,closed,std::nullopt,0,0};
        }
        else { Check(session.seal(Now(),actor,error),HistoryErrorCode::kConflict,"history session cannot seal"); }
        session.last_activity_ms=Now();
        try { Transition(session,previous,action,actor,gap,target==HistorySessionState::kPaused ? "session_paused" : "session_sealed"); }
        catch(...) { if(current) { degraded=true; } throw; }
        runtime.draining=false;
        if(target==HistorySessionState::kSealed && current)
        {
            if(next_session && !stopping) { BindNext(runtime,true); }
            else { sink->unregisterRuntime(runtime.binding.project_id,runtime.binding.runtime_generation); runtime.running=false; }
        }
        return Value(repo->GetSession(id));
    }
    HistoryWriteResult Loss(const HistoryInteraction& record,HistoryError error)
    {
        HistoryDropBatch batch;
        batch.id=record.record_id; batch.session_id=record.session_id;
        batch.binding={record.project_id,record.owner_user_id,record.runtime_generation,record.session_id,true};
        batch.reason=HistorySessionGapReason::kPersistFailed;
        batch.from_ms=batch.to_ms=record.request_received_ms; batch.dropped_records=1; batch.dropped_bytes=record.bundleSize();
        auto saved=repo->RecordDrop(batch);
        if(!saved.ok()) { degraded=true; return {std::move(error),batch}; }
        return {std::move(error),std::nullopt};
    }
    void Maintain()
    {
        std::vector<Boundary> retries;
        { std::lock_guard<std::mutex> lock(gap_mutex); retries.swap(boundaries); }
        for(const auto& boundary:retries)
        {
            if(!repo->ExtendGapBoundary(boundary.id,boundary.gap_id,boundary.at).ok())
            { std::lock_guard<std::mutex> lock(gap_mutex); boundaries.push_back(boundary); degraded=true; }
        }
        if(!repo->RecoverPending(Now()-InteractionHistoryLimits::kPendingGraceMs).ok()) { degraded=true; }
        if(!repo->ReconcileReadyObjects(10).ok()) { degraded=true; }
        else { last_reconcile_ms=Now(); }
        if(!repo->SweepDeletingObjects().ok()) { degraded=true; }
        if(!repo->SweepStaleTemp(Now()-InteractionHistoryLimits::kTmpGraceMs).ok()) { degraded=true; }
        const auto expired=repo->ListExpiredExportJobs(Now(),100);
        if(expired.ok()) { for(const auto& job:expired.val) { if(!repo->DeleteArtifact(job.id).ok()) { degraded=true; } } }
        else { degraded=true; }
        const auto usage=repo->GetGlobalUsage();
        if(usage.ok() && (usage.val.total_bytes>=usage.val.limit_bytes
            || (usage.val.available_bytes && *usage.val.available_bytes<(1ULL<<30))))
        {
            degraded=true;
            for(const auto& runtime:Controls())
            {
                std::lock_guard<std::mutex> lock(runtime->control);
                if(!runtime->running || runtime->draining) { continue; }
                const auto session=repo->GetSession(runtime->binding.session_id);
                if(session.ok() && session.val.isRecording())
                {
                    const auto paused=Run([&] { return Change(*runtime,session.val.id,HistorySessionState::kPaused,
                        HistorySessionAuditAction::kAutoPauseCapacity,std::nullopt,HistorySessionGapReason::kCapacityAutoPause,false); });
                    if(!paused.ok()) { degraded=true; }
                }
            }
        }
        // 封存配额只在对应 owner 内按最旧整会话淘汰，活动导出保护由事务再次复核。
        std::map<int64_t,std::vector<HistorySession>> owners;
        HistorySessionListQuery query; query.state=HistorySessionState::kSealed; query.limit=100;
        for(;;)
        {
            const auto page=repo->ListSessions(query);
            if(!page.ok()) { degraded=true; break; }
            for(const auto& session:page.val) { owners[session.owner_user_id].push_back(session); }
            if(page.val.size()<100) { break; }
            query.before_id=page.val.back().id; query.before_started_at_ms=page.val.back().started_at_ms;
        }
        for(auto& owner:owners)
        {
            auto capacity=repo->GetUserSealedUsage(owner.first);
            if(!capacity.ok()) { degraded=true; continue; }
            uint64_t used=capacity.val.sealed_bytes;
            for(auto it=owner.second.rbegin();it!=owner.second.rend() && used>config.user_sealed_quota_bytes;++it)
            {
                const auto deleted=repo->DeleteSession(it->id);
                if(deleted.ok()) { used=it->used_bytes>used ? 0 : used-it->used_bytes; }
                else if(deleted.error.code!=HistoryErrorCode::kConflict) { degraded=true; }
            }
            if(used>config.user_sealed_quota_bytes) { degraded=true; }
        }
    }
    void Work()
    {
        worker_running=true;
        while(!stopping)
        {
            try
            {
                Maintain();
                if(stopping) { break; }
                auto claimed=repo->ClaimNextExportJob(Now());
                if(!claimed.ok()) { degraded=true; }
                else if(claimed.val)
                {
                    const auto& job=*claimed.val;
                    auto artifact=repo->BuildExportArtifact(job);
                    if(artifact.ok())
                    {
                        // ready artifact + snapshot 在完成事务故障时保持，重读/重试，绝不标假失败删文件。
                        bool completed=false;
                        for(int attempt=0;attempt<3 && !completed;++attempt)
                        {
                            completed=repo->CompleteExportJob(job.id,artifact.val,Now()+config.export_ttl_seconds*1000LL).ok();
                            if(!completed) { const auto state=repo->GetExportJob(job.id); completed=state.ok() && state.val.state==HistoryExportJobState::kCompleted; }
                        }
                        if(completed) { ++export_completed; }
                        else { degraded=true; repo->RecoverInterruptedExports(); }
                    }
                    else if(artifact.error.code==HistoryErrorCode::kUnavailable || artifact.error.code==HistoryErrorCode::kBackendError)
                    { degraded=true; repo->RecoverInterruptedExports(); } // 单 worker 已结束本次尝试，保留 artifact 并重排任务。
                    else { if(!repo->FailExportJob(job.id,artifact.error.message).ok()) { degraded=true; } else { ++export_failed; } }
                    std::unique_lock<std::mutex> lock(worker_mutex);
                    wake.wait_for(lock,std::chrono::milliseconds(50),[&] { return stopping.load(); });
                    continue;
                }
            }
            catch(...) { degraded=true; }
            std::unique_lock<std::mutex> lock(worker_mutex);
            wake.wait_for(lock,std::chrono::milliseconds(config.maintenance_interval_ms),[&] { return stopping.load(); });
        }
        worker_running=false;
    }
};
HistoryService::HistoryService(std::shared_ptr<HistoryRepoInterface> repo,HistoryServiceConfig config,AccessCheck check)
    :impl_(std::make_unique<Impl>())
{
    if(!repo || !check || !config.session_quota_bytes || config.session_quota_records<=0
       || config.drain_timeout_ms<=0 || config.maintenance_interval_ms<=0 || config.export_ttl_seconds<=0)
    { throw std::invalid_argument("invalid history service configuration"); }
    impl_->repo=std::move(repo); impl_->config=config; impl_->check=std::move(check);
}
HistoryService::~HistoryService() { Shutdown(); }
bool HistoryService::degraded() const
{
    if(impl_->degraded || !impl_->started || impl_->stopping || !impl_->worker_running
       || (impl_->sink && !impl_->sink->statistics().worker_running)) { return true; }
    const auto usage=impl_->repo->GetGlobalUsage();
    return !usage.ok() || usage.val.degraded;
}
HistoryResult<HistoryMetrics> HistoryService::GetMetrics(kit_muduo::HttpContextPtr ctx)
{
    return Run([&] {
        Check(CurrentUserFromContext(ctx).IsAdmin(),HistoryErrorCode::kForbidden,"history metrics require administrator");
        HistoryMetrics metrics;
        metrics.storage=Value(impl_->repo->GetMetrics());
        if(impl_->sink) { metrics.capture=impl_->sink->statistics(); }
        metrics.worker_running=impl_->worker_running; metrics.last_reconcile_timestamp_ms=impl_->last_reconcile_ms;
        metrics.export_completed_total=impl_->export_completed; metrics.export_failed_total=impl_->export_failed;
        return metrics;
    });
}
void HistoryService::setProjectNameResolver(std::function<std::string(kit_muduo::HttpContextPtr,int64_t)> resolver)
{
    if(impl_->started) { throw std::logic_error("history project resolver must attach before Start"); }
    impl_->project_name=std::move(resolver);
}
void HistoryService::AttachCaptureSink(std::shared_ptr<HistoryCaptureSink> sink)
{
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if(impl_->started || impl_->sink || !sink) { throw std::logic_error("capture sink must attach once before Start"); }
    impl_->sink=std::move(sink);
}
HistoryResult<void> HistoryService::Start()
{
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    auto result=Run([&] {
        Check(!impl_->started && !impl_->stopping && impl_->sink,HistoryErrorCode::kConflict,"history service cannot start twice");
        Value(impl_->repo->Migrate());
        Value(impl_->repo->RecoverPending(std::numeric_limits<int64_t>::max()));
        Value(impl_->repo->RecoverInterruptedExports());
        Value(impl_->repo->SealInterruptedSessions());
        Value(impl_->repo->ReconcileReadyObjects(100));
        impl_->sink->start(); impl_->started=true;
        impl_->worker_running=true;
        impl_->worker=std::thread([this] { impl_->Work(); });
    });
    if(!result.ok()) { impl_->degraded=true; } return result;
}
HistoryResult<HistorySession> HistoryService::EnsureSession(kit_muduo::HttpContextPtr,int64_t project,int64_t owner,uint64_t generation)
{
    return Run([&] {
        Check(impl_->started && !impl_->stopping && project>0 && owner>0 && generation>0,HistoryErrorCode::kUnavailable,"history runtime admission unavailable");
        auto runtime=impl_->Control(project); std::lock_guard<std::mutex> lock(runtime->control);
        if(runtime->running)
        {
            Check(runtime->binding.runtime_generation==generation,HistoryErrorCode::kConflict,"old history runtime has not stopped");
            std::lock_guard<std::mutex> write(impl_->write_mutex); return impl_->Lazy(runtime->binding);
        }
        HistoryRuntimeBinding binding{project,owner,generation,kit_muduo::GenerateUuidV7(),false};
        HistorySession session;
        { std::lock_guard<std::mutex> write(impl_->write_mutex); session=impl_->Lazy(binding); }
        runtime->binding=binding; runtime->running=true; runtime->draining=false;
        impl_->sink->registerSession(binding); return session;
    });
}
HistoryResult<HistorySession> HistoryService::Pause(kit_muduo::HttpContextPtr ctx,const std::string& id,int64_t actor)
{
    return Run([&] { const auto session=Value(impl_->repo->GetSession(id)); impl_->Access(ctx,session.project_id); impl_->Actor(ctx,actor);
        auto runtime=impl_->Control(session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
        return impl_->Change(*runtime,id,HistorySessionState::kPaused,HistorySessionAuditAction::kManualPause,actor,HistorySessionGapReason::kManualPause,false); });
}
HistoryResult<HistorySession> HistoryService::Resume(kit_muduo::HttpContextPtr ctx,const std::string& id,int64_t actor)
{
    return Run([&] { const auto session=Value(impl_->repo->GetSession(id)); impl_->Access(ctx,session.project_id); impl_->Actor(ctx,actor);
        auto runtime=impl_->Control(session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
        return impl_->Change(*runtime,id,HistorySessionState::kRecording,HistorySessionAuditAction::kManualResume,actor,HistorySessionGapReason::kManualPause,false); });
}
HistoryResult<HistorySession> HistoryService::Seal(kit_muduo::HttpContextPtr ctx,const std::string& id,int64_t actor)
{
    return Run([&] { const auto session=Value(impl_->repo->GetSession(id)); impl_->Access(ctx,session.project_id); impl_->Actor(ctx,actor);
        auto runtime=impl_->Control(session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
        return impl_->Change(*runtime,id,HistorySessionState::kSealed,HistorySessionAuditAction::kManualSeal,actor,HistorySessionGapReason::kManualPause,true); });
}
HistoryResult<void> HistoryService::SealByProject(kit_muduo::HttpContextPtr,int64_t project,uint64_t generation)
{
    return Run([&] { auto runtime=impl_->Control(project); std::lock_guard<std::mutex> lock(runtime->control);
        if(!runtime->running || runtime->binding.runtime_generation!=generation) { return; }
        impl_->sink->closeAdmission(runtime->binding.session_id); runtime->draining=true;
        Value(impl_->sink->drainSession(runtime->binding.session_id,Clock::now()+std::chrono::milliseconds(impl_->config.drain_timeout_ms)));
        auto session=impl_->repo->GetSession(runtime->binding.session_id);
        if(session.ok()) { impl_->Change(*runtime,session.val.id,HistorySessionState::kSealed,HistorySessionAuditAction::kAutoSealServerStop,std::nullopt,HistorySessionGapReason::kManualPause,false); }
        else if(session.error.code==HistoryErrorCode::kNotFound)
        { impl_->sink->unregisterRuntime(project,generation); runtime->running=false; runtime->draining=false; }
        else { throw ServiceError{session.error}; }
    });
}
HistoryResult<void> HistoryService::SealAllOnShutdown()
{
    return Run([&] { for(const auto& runtime:impl_->Controls())
        { std::lock_guard<std::mutex> lock(runtime->control); if(!runtime->running) { continue; }
            auto session=impl_->repo->GetSession(runtime->binding.session_id);
            if(!session.ok() && session.error.code==HistoryErrorCode::kNotFound) { runtime->running=false; continue; }
            Value(session);
            impl_->Change(*runtime,session.val.id,HistorySessionState::kSealed,HistorySessionAuditAction::kAutoSealShutdown,std::nullopt,HistorySessionGapReason::kManualPause,false);
        }
    });
}
HistoryWriteResult HistoryService::AcceptInteraction(HistoryInteraction interaction)
{
    std::lock_guard<std::mutex> write(impl_->write_mutex);
    HistorySession session;
    try { session=impl_->Lazy({interaction.project_id,interaction.owner_user_id,interaction.runtime_generation,interaction.session_id,true}); }
    catch(const ServiceError& error) { impl_->degraded=true; return {error.error,std::nullopt}; }
    const auto size=interaction.bundleSize();
    if(size>session.quota_bytes || session.quota_records<=0)
    { return impl_->Loss(interaction,{HistoryErrorCode::kQuotaExceeded,"capture exceeds session quota"}); }
    if(!session.isRecording()) { return impl_->Loss(interaction,{HistoryErrorCode::kConflict,"history admission session is not recording"}); }
    const uint64_t need_bytes=session.used_bytes>session.quota_bytes-size ? session.used_bytes-(session.quota_bytes-size) : 0;
    const int64_t need_records=session.used_records>=session.quota_records ? session.used_records-session.quota_records+1 : 0;
    if(need_bytes || need_records)
    {
        EvictionPlan plan; plan.session_id=session.id;
        for(int32_t offset=0;plan.freed_bytes<need_bytes || plan.freed_records<need_records;offset+=100)
        {
            const auto candidates=impl_->repo->ListEvictionCandidates(session.id,offset,100);
            if(!candidates.ok()) { return {candidates.error,std::nullopt}; }
            if(candidates.val.empty()) { plan.insufficient=true; break; }
            for(const auto& candidate:candidates.val)
            {
                plan.record_ids.push_back(candidate.record_id); plan.object_ids.push_back(candidate.object_id);
                plan.freed_bytes+=candidate.bundle_size_bytes; ++plan.freed_records;
                if(plan.freed_bytes>=need_bytes && plan.freed_records>=need_records) { break; }
            }
        }
        if(plan.insufficient) { return impl_->Loss(interaction,{HistoryErrorCode::kQuotaExceeded,"no evictable history records"}); }
        const auto evicted=impl_->repo->CommitEviction(plan);
        if(!evicted.ok()) { return impl_->Loss(interaction,evicted.error); }
    }
    auto saved=impl_->repo->SaveInteraction(interaction);
    if(saved.ok()) { return {}; }
    if(saved.error.code==HistoryErrorCode::kStorageFailed)
    { impl_->degraded=true; impl_->sink->closeAdmission(interaction.session_id); return {saved.error,std::nullopt}; }
    if(saved.error.code==HistoryErrorCode::kUnavailable || saved.error.code==HistoryErrorCode::kBackendError)
    { impl_->degraded=true; return {saved.error,std::nullopt}; }
    return impl_->Loss(interaction,saved.error);
}
HistoryResult<void> HistoryService::RecordDrop(const HistoryDropBatch& batch)
{
    return Run([&] { std::lock_guard<std::mutex> write(impl_->write_mutex); impl_->Lazy(batch.binding); Value(impl_->repo->RecordDrop(batch)); });
}
HistoryResult<std::vector<HistorySession>> HistoryService::ListSessions(kit_muduo::HttpContextPtr ctx,const HistorySessionListQuery& supplied)
{
    return Run([&] { auto query=supplied; const auto user=CurrentUserFromContext(ctx);
        Check(user.user_id>0,HistoryErrorCode::kForbidden,"history login required");
        if(query.project_id) { impl_->Access(ctx,*query.project_id); }
        if(!user.IsAdmin()) { query.owner_user_id=user.user_id; }
        return Value(impl_->repo->ListSessions(query)); });
}
HistoryResult<HistorySession> HistoryService::GetSession(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { auto session=Value(impl_->repo->GetSession(id)); impl_->Access(ctx,session.project_id); return session; }); }
HistoryResult<std::vector<HistorySessionGap>> HistoryService::ListGaps(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { Value(GetSession(ctx,id)); return Value(impl_->repo->ListGaps(id)); }); }
HistoryResult<void> HistoryService::DeleteSession(kit_muduo::HttpContextPtr ctx,const std::string& id)
{
    return Run([&] { auto session=Value(GetSession(ctx,id));
        auto runtime=impl_->Control(session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
        Check(!runtime->draining || runtime->binding.session_id!=id,HistoryErrorCode::kConflict,"history session still draining");
        const auto user=CurrentUserFromContext(ctx);
        Value(impl_->repo->DeleteSession(id,user.user_id,
            user.IsAdmin() ? HistorySessionAuditAction::kAdminForceDelete : HistorySessionAuditAction::kManualDelete));
        if(runtime->running && runtime->binding.session_id==id)
        {
            impl_->sink->unregisterRuntime(session.project_id,runtime->binding.runtime_generation);
            runtime->running=false;
        }
    });
}
HistoryResult<HistoryPage> HistoryService::Query(kit_muduo::HttpContextPtr ctx,const HistoryQuery& query)
{ return Run([&] { Value(GetSession(ctx,query.session_id)); return Value(impl_->repo->Query(query)); }); }
HistoryResult<HistoryDetail> HistoryService::GetDetail(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { auto detail=Value(impl_->repo->GetDetail(id)); impl_->Access(ctx,detail.summary.project_id); return detail; }); }
HistoryResult<std::vector<uint8_t>> HistoryService::ReadPayload(kit_muduo::HttpContextPtr ctx,const std::string& id,uint64_t max)
{ return Run([&] { auto ref=Value(impl_->repo->GetPayloadRef(id)); Value(GetDetail(ctx,ref.record_id)); return Value(impl_->repo->ReadPayload(ref,max)); }); }
HistoryResult<HistoryContent> HistoryService::OpenRecordContent(kit_muduo::HttpContextPtr ctx,const std::string& id,HistorySide side)
{ return Run([&] { Value(GetDetail(ctx,id)); return Value(impl_->repo->OpenRecordContent(id,side)); }); }
HistoryResult<HistoryContent> HistoryService::OpenPayloadContent(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { auto ref=Value(impl_->repo->GetPayloadRef(id)); Value(GetDetail(ctx,ref.record_id)); return Value(impl_->repo->OpenPayloadContent(id)); }); }
HistoryResult<HistoryExportJob> HistoryService::CreateExport(kit_muduo::HttpContextPtr ctx,const CreateExportRequest& supplied)
{
    return Run([&] { const auto session=Value(GetSession(ctx,supplied.session_id));
        auto runtime=impl_->Control(session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
        Check(!runtime->draining || runtime->binding.session_id!=session.id,HistoryErrorCode::kConflict,"history session still draining");
        auto request=supplied; request.created_by=CurrentUserFromContext(ctx).user_id;
        auto job=Value(impl_->repo->CreateExportJob(request)); impl_->wake.notify_one(); return job; });
}
HistoryResult<std::vector<HistoryExportJob>> HistoryService::ListExportJobs(kit_muduo::HttpContextPtr ctx,const HistoryExportListQuery& supplied)
{
    return Run([&] { auto query=supplied; const auto user=CurrentUserFromContext(ctx);
        Check(user.user_id>0,HistoryErrorCode::kForbidden,"history login required");
        if(!user.IsAdmin()) { query.created_by=user.user_id; }
        auto jobs=Value(impl_->repo->ListExportJobs(query));
        jobs.erase(std::remove_if(jobs.begin(),jobs.end(),[&](const auto& job) { return !impl_->check(ctx,job.project_id,false); }),jobs.end());
        return jobs; });
}
HistoryResult<HistoryExportJob> HistoryService::GetExportJob(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { auto job=Value(impl_->repo->GetExportJob(id)); impl_->Access(ctx,job.project_id); return job; }); }
HistoryResult<HistoryContent> HistoryService::OpenArtifact(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { Value(GetExportJob(ctx,id)); return Value(impl_->repo->OpenArtifact(id)); }); }
HistoryResult<void> HistoryService::DeleteArtifact(kit_muduo::HttpContextPtr ctx,const std::string& id)
{ return Run([&] { Value(GetExportJob(ctx,id)); Value(impl_->repo->DeleteArtifact(id)); }); }
HistoryResult<HistoryCapacity> HistoryService::GetCapacity(kit_muduo::HttpContextPtr ctx)
{ return Run([&] { Check(CurrentUserFromContext(ctx).IsAdmin(),HistoryErrorCode::kForbidden,"history capacity requires administrator"); auto capacity=Value(impl_->repo->GetGlobalUsage()); capacity.degraded=capacity.degraded || degraded(); return capacity; }); }
HistoryResult<NotificationSummary> HistoryService::GetNotificationSummary(kit_muduo::HttpContextPtr ctx,int64_t user,int64_t after)
{
    return Run([&] { impl_->Actor(ctx,user); auto summary=Value(impl_->repo->QueryNotifications(user,after,InteractionHistoryLimits::kNotificationMaxEvents));
        for(auto& view:summary.sessions)
        {
            if(impl_->project_name) { view.project_name=impl_->project_name(ctx,view.session.project_id); }
            auto runtime=impl_->Control(view.session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
            view.draining=runtime->binding.session_id==view.session.id && (runtime->draining || impl_->sink->isDraining(view.session.id)); }
        summary.capacity.degraded=summary.capacity.degraded || degraded(); return summary; });
}
HistoryResult<void> HistoryService::ForceSeal(kit_muduo::HttpContextPtr ctx,const std::string& id,int64_t admin)
{
    return Run([&] { auto session=Value(impl_->repo->GetSession(id)); impl_->Access(ctx,session.project_id,true); impl_->Actor(ctx,admin);
        auto runtime=impl_->Control(session.project_id); std::lock_guard<std::mutex> lock(runtime->control);
        impl_->Change(*runtime,id,HistorySessionState::kSealed,HistorySessionAuditAction::kAdminForceSeal,admin,HistorySessionGapReason::kManualPause,false); });
}
HistoryResult<void> HistoryService::ForceDelete(kit_muduo::HttpContextPtr ctx,const std::string& id,int64_t admin)
{ return Run([&] { auto session=Value(impl_->repo->GetSession(id)); impl_->Access(ctx,session.project_id,true); impl_->Actor(ctx,admin); Value(DeleteSession(ctx,id)); }); }
HistoryResult<void> HistoryService::Shutdown()
{
    std::lock_guard<std::mutex> lifecycle(impl_->lifecycle_mutex);
    if(!impl_->started) { return {}; }
    impl_->stopping=true; impl_->wake.notify_all();
    if(impl_->worker.joinable()) { impl_->worker.join(); }
    for(const auto& runtime:impl_->Controls())
    { std::lock_guard<std::mutex> lock(runtime->control); if(runtime->running) { impl_->sink->closeAdmission(runtime->binding.session_id); } }
    auto drained=impl_->sink->stop();
    if(!drained.ok()) { impl_->degraded=true; impl_->started=false; return drained; }
    auto sealed=SealAllOnShutdown(); impl_->started=false;
    if(!sealed.ok()) { impl_->degraded=true; return sealed; }
    return impl_->repo->Checkpoint();
}
} // namespace kit_domain
