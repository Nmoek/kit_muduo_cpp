/** @brief 历史 API；业务和完整性预检在 HTTP business worker，分块读在独立 I/O pool。 */
#include "web/web_history.h"
#include "web/history_vo.h"
#include "domain/user.h"
#include "base/thread_pool.h"
#include "base/util.h"
#include "net/http/http_context.h"
#include "net/http/http_response.h"
#include "net/event_loop.h"
#include "net/tcp_connection.h"
#include <atomic>
#include <charconv>
#include <mutex>
namespace kit_domain {
namespace {
using Json=nlohmann::json;
using kit_muduo::HttpContextPtr;
using kit_muduo::TcpConnectionPtr;
struct WebError { HistoryError value; };
template<class T> T Require(HistoryResult<T> result)
{ if(!result.ok()) { throw WebError{result.error}; } return std::move(result.val); }
void Require(HistoryResult<void> result)
{ if(!result.ok()) { throw WebError{result.error}; } }
int64_t Integer(const std::string& text,int64_t minimum=0)
{
    int64_t value=0; const auto result=std::from_chars(text.data(),text.data()+text.size(),value);
    if(result.ec!=std::errc{} || result.ptr!=text.data()+text.size() || text.empty() || value<minimum)
    { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid history numeric parameter"}}; }
    return value;
}
std::optional<int64_t> OptionalNumber(HttpContextPtr ctx,const char* name)
{ const auto value=ctx->queryParam(name); return value.empty() ? std::nullopt : std::optional<int64_t>{Integer(value)}; }
int32_t PageLimit(HttpContextPtr ctx)
{
    const auto value=ctx->queryParam("limit"); const auto limit=value.empty() ? 50 : Integer(value,1);
    if(limit>100) { throw WebError{{HistoryErrorCode::kInvalidArgument,"history page limit exceeds 100"}}; }
    return static_cast<int32_t>(limit);
}
const std::string Uuid(HttpContextPtr ctx,const char* field)
{
    auto id=ctx->routeParam(field);
    if(!kit_muduo::IsCanonicalUuid(id)) { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid history UUID"}}; }
    return id;
}
void Ok(HttpContextPtr ctx,const Json& data=Json::object())
{
    auto response=ctx->response(); response->setVersion(kit_muduo::http::Version::kHttp11); response->setStateCode(200);
    response->setJson({{"code",0},{"data",data},{"message","success"}});
}
void Error(HttpContextPtr ctx,const HistoryError& error)
{
    using Code=HistoryErrorCode; int status=500;
    if(error.code==Code::kInvalidArgument) { status=400; }
    else if(error.code==Code::kForbidden) { status=403; }
    else if(error.code==Code::kNotFound) { status=404; }
    else if(error.code==Code::kConflict) { status=409; }
    else if(error.code==Code::kOverLimit) { status=413; }
    else if(error.code==Code::kQuotaExceeded) { status=507; }
    else if(error.code==Code::kUnavailable || error.code==Code::kStorageFailed || error.code==Code::kBackendError) { status=503; }
    auto response=ctx->response(); response->setVersion(kit_muduo::http::Version::kHttp11); response->setStateCode(status);
    response->setJson({{"code",-static_cast<int32_t>(error.code)},{"message",error.message},{"data",Json::object()}});
}
template<class Fn> auto Handler(Fn fn)
{
    return [fn=std::move(fn)](TcpConnectionPtr connection,HttpContextPtr context) {
        context->response()->addHeader("Cache-Control","no-store");
        try { fn(std::move(connection),context); }
        catch(const WebError& error) { Error(context,error.value); }
        catch(const std::exception&) { Error(context,{HistoryErrorCode::kInvalidArgument,"invalid history request"}); }
    };
}
HistoryQuery Query(HttpContextPtr ctx,const std::string& session)
{
    HistoryQuery query; query.session_id=session; query.limit=PageLimit(ctx);
    query.received_from_ms=OptionalNumber(ctx,"received_from_ms"); query.received_to_ms=OptionalNumber(ctx,"received_to_ms");
    if(query.received_from_ms && query.received_to_ms && *query.received_from_ms>*query.received_to_ms)
    { throw WebError{{HistoryErrorCode::kInvalidArgument,"history time range is reversed"}}; }
    query.protocol_id=OptionalNumber(ctx,"protocol_id");
    if(!ctx->queryParam("peer_ip").empty()) { query.peer_ip=ctx->queryParam("peer_ip"); }
    const auto scope=ctx->queryParam("scope");
    if(!scope.empty())
    {
        if(scope!="project" && scope!="protocol") { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid history scope"}}; }
        query.scope=scope=="project" ? InteractionScope::kProject : InteractionScope::kProtocol;
    }
    const auto result=ctx->queryParam("result");
    if(!result.empty())
    {
        const auto parsed=Json(result).get<InteractionResult>();
        if(Json(parsed)!=Json(result)) { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid history result"}}; }
        query.result=parsed;
    }
    const auto time=OptionalNumber(ctx,"cursor_time"); const auto id=ctx->queryParam("cursor_id");
    if(time.has_value()!=!id.empty() || (!id.empty() && !kit_muduo::IsCanonicalUuid(id)))
    { throw WebError{{HistoryErrorCode::kInvalidArgument,"history cursor requires time and canonical UUID"}}; }
    if(time) { query.cursor=HistoryCursor{*time,id}; }
    return query;
}
struct ExportBody
{
    Json selection;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(ExportBody,selection)
};
class ContentProducer final:public kit_muduo::http::HttpBodyProducer,public std::enable_shared_from_this<ContentProducer>
{
public:
    ContentProducer(HistoryContent content,std::shared_ptr<kit_muduo::ThreadPool> pool)
        :content_(std::move(content)),pool_(std::move(pool)) { }
    uint64_t ContentLength() const override { return content_.size_bytes; }
    void RequestNext(size_t max_bytes,ReadyCallback callback) override
    {
        bool expected=false;
        if(!inflight_.compare_exchange_strong(expected,true)) { callback({nullptr,false,"history read already in flight"}); return; }
        if(cancelled_) { inflight_=false; callback({nullptr,false,"history content cancelled"}); return; }
        auto self=shared_from_this();
        auto submitted=pool_->trySubmitTask(0,[self,max_bytes,callback=std::move(callback)]() mutable {
            kit_muduo::http::HttpBodyChunk result;
            try
            {
                if(!self->cancelled_)
                {
                    std::vector<uint8_t> bytes(std::min<size_t>(max_bytes,1<<20));
                    const size_t count=self->content_.reader->Read(bytes.data(),bytes.size());
                    bytes.resize(count); self->read_+=count;
                    result.bytes=kit_muduo::FreezeSharedBytes(std::move(bytes));
                    result.eof=self->read_==self->content_.size_bytes;
                    if(!count && !result.eof) { result.error="history content ended early"; }
                }
                else { result.error="history content cancelled"; }
            }
            catch(...) { result.error="history content read failed"; }
            self->inflight_=false;
            if(!self->cancelled_) { callback(std::move(result)); }
        });
        if(!submitted.ok())
        {
            inflight_=false;
            // 提交失败时 callback 已被移动进未执行任务，发送端 deadline 会中止；主动报告由共享回调承担。
            throw std::runtime_error("history I/O worker unavailable");
        }
    }
    void OnAborted() override { cancelled_=true; }
private:
    HistoryContent content_;
    std::shared_ptr<kit_muduo::ThreadPool> pool_;
    std::atomic_bool inflight_{false},cancelled_{false};
    uint64_t read_{0};
};
}
struct InteractionHistoryHandler::Impl
{
    std::shared_ptr<HistorySvcInterface> service;
    std::shared_ptr<kit_muduo::ThreadPool> io=std::make_shared<kit_muduo::ThreadPool>(2,"history-read");
    explicit Impl(std::shared_ptr<HistorySvcInterface> value):service(std::move(value))
    { io->setMode(kit_muduo::ThreadPool::FIXED_MOD); io->setTaskQueMaxThreshHold(128); io->start(); }
    ~Impl() { io->stop(); }
    void Content(TcpConnectionPtr connection,HttpContextPtr ctx,HistoryContent content)
    {
        auto response=ctx->response(); response->setVersion(kit_muduo::http::Version::kHttp11); response->setStateCode(200);
        response->addHeader("Content-Type",content.safe_content_type);
        response->addHeader("Content-Disposition","attachment; filename=\""+content.download_name+"\"");
        response->addHeader("Cache-Control","no-store"); response->addHeader("X-Content-Type-Options","nosniff");
        response->setBodyProducer(std::make_shared<ContentProducer>(std::move(content),io));
    }
};
InteractionHistoryHandler::InteractionHistoryHandler(std::shared_ptr<HistorySvcInterface> service)
    :impl_(std::make_shared<Impl>(std::move(service)))
{ if(!impl_->service) { throw std::invalid_argument("history handler service missing"); } }
InteractionHistoryHandler::~InteractionHistoryHandler()=default;
void InteractionHistoryHandler::RegisterRoutes(std::shared_ptr<kit_muduo::http::HttpServer> server)
{
    const auto self=impl_;
    server->Get("/api/projects/:project_id/interaction-sessions",Handler([self](auto,HttpContextPtr ctx) {
        HistorySessionListQuery query; query.project_id=Integer(ctx->routeParam("project_id"),1); query.limit=PageLimit(ctx);
        const auto state=ctx->queryParam("state");
        if(!state.empty())
        {
            if(state!="recording" && state!="paused" && state!="sealed") { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid session state"}}; }
            query.state=Json(state).get<HistorySessionState>();
        }
        query.before_started_at_ms=OptionalNumber(ctx,"before_started_at_ms");
        const auto before=ctx->queryParam("before_id"); if(!before.empty()) { query.before_id=before; }
        const auto sessions=Require(self->service->ListSessions(ctx,query)); Json items=Json::array();
        for(const auto& session:sessions) { items.push_back(HistoryJson(session)); }
        Json data={{"sessions",items},{"content_delivery","proxy"},{"next_cursor",nullptr}};
        if(sessions.size()==static_cast<size_t>(query.limit))
        { data["next_cursor"]={{"before_started_at_ms",sessions.back().started_at_ms},{"before_id",sessions.back().id}}; }
        Ok(ctx,data);
    }));
    server->Get("/api/interaction-sessions/:session_id",Handler([self](auto,HttpContextPtr ctx) {
        const auto id=Uuid(ctx,"session_id"); auto data=HistoryJson(Require(self->service->GetSession(ctx,id)));
        data["content_delivery"]="proxy"; Ok(ctx,data);
    }));
    server->Post("/api/interaction-sessions/:session_id/pause",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,HistoryJson(Require(self->service->Pause(ctx,Uuid(ctx,"session_id"),CurrentUserFromContext(ctx).user_id))));
    }));
    server->Post("/api/interaction-sessions/:session_id/resume",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,HistoryJson(Require(self->service->Resume(ctx,Uuid(ctx,"session_id"),CurrentUserFromContext(ctx).user_id))));
    }));
    server->Post("/api/interaction-sessions/:session_id/seal",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,HistoryJson(Require(self->service->Seal(ctx,Uuid(ctx,"session_id"),CurrentUserFromContext(ctx).user_id))));
    }));
    server->Delete("/api/interaction-sessions/:session_id",Handler([self](auto,HttpContextPtr ctx) {
        Require(self->service->DeleteSession(ctx,Uuid(ctx,"session_id"))); Ok(ctx);
    }));
    server->Get("/api/interaction-sessions/:session_id/gaps",Handler([self](auto,HttpContextPtr ctx) {
        const auto gaps=Require(self->service->ListGaps(ctx,Uuid(ctx,"session_id"))); Json items=Json::array();
        for(const auto& gap:gaps) { items.push_back(HistoryJson(gap)); } Ok(ctx,{{"gaps",items}});
    }));
    server->Get("/api/interaction-sessions/:session_id/records",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,HistoryJson(Require(self->service->Query(ctx,Query(ctx,Uuid(ctx,"session_id"))))));
    }));
    server->Get("/api/interaction-sessions/:session_id/records/:record_id",Handler([self](auto,HttpContextPtr ctx) {
        const auto id=Uuid(ctx,"session_id"); Require(self->service->GetSession(ctx,id));
        const auto detail=Require(self->service->GetDetail(ctx,Uuid(ctx,"record_id")));
        if(detail.summary.session_id!=id) { throw WebError{{HistoryErrorCode::kNotFound,"record does not belong to requested session"}}; }
        Ok(ctx,HistoryJson(detail));
    }));
    server->addRoute(kit_muduo::http::ExpectHttpMethods::Get | kit_muduo::http::ExpectHttpMethods::Head,"/api/interaction-history/records/:record_id/request",std::make_shared<kit_muduo::http::FunctionServlet>(Handler([self](auto connection,HttpContextPtr ctx) {
        self->Content(connection,ctx,Require(self->service->OpenRecordContent(ctx,Uuid(ctx,"record_id"),HistorySide::kRequest)));
    })));
    server->addRoute(kit_muduo::http::ExpectHttpMethods::Get | kit_muduo::http::ExpectHttpMethods::Head,"/api/interaction-history/records/:record_id/response",std::make_shared<kit_muduo::http::FunctionServlet>(Handler([self](auto connection,HttpContextPtr ctx) {
        self->Content(connection,ctx,Require(self->service->OpenRecordContent(ctx,Uuid(ctx,"record_id"),HistorySide::kResponse)));
    })));
    server->addRoute(kit_muduo::http::ExpectHttpMethods::Get | kit_muduo::http::ExpectHttpMethods::Head,"/api/interaction-payloads/:payload_ref_id/content",std::make_shared<kit_muduo::http::FunctionServlet>(Handler([self](auto connection,HttpContextPtr ctx) {
        self->Content(connection,ctx,Require(self->service->OpenPayloadContent(ctx,Uuid(ctx,"payload_ref_id"))));
    })));
    server->Post("/api/interaction-sessions/:session_id/exports",Handler([self](auto,HttpContextPtr ctx) {
        ExportBody body; const auto bind=ctx->bindJson(body);
        if(!bind.ok || !body.selection.is_object()) { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid export selection"}}; }
        CreateExportRequest request; request.session_id=Uuid(ctx,"session_id");
        const auto mode=body.selection.value("mode",std::string());
        if(mode=="record_ids")
        {
            if(body.selection.contains("filter")) { throw WebError{{HistoryErrorCode::kInvalidArgument,"export selection modes are exclusive"}}; }
            request.record_ids=body.selection.at("record_ids").get<std::vector<std::string>>();
            for(const auto& id:request.record_ids) { if(!kit_muduo::IsCanonicalUuid(id)) { throw WebError{{HistoryErrorCode::kInvalidArgument,"invalid export record UUID"}}; } }
        }
        else if(mode=="filter")
        {
            if(body.selection.contains("record_ids")) { throw WebError{{HistoryErrorCode::kInvalidArgument,"export selection modes are exclusive"}}; }
            request.mode=HistoryExportSelectionMode::kFilterSnapshot; HistoryQuery filter; filter.session_id=request.session_id;
            const auto& json=body.selection.at("filter");
            if(json.contains("received_from_ms")) { filter.received_from_ms=json.at("received_from_ms").get<int64_t>(); }
            if(json.contains("received_to_ms")) { filter.received_to_ms=json.at("received_to_ms").get<int64_t>(); }
            if(json.contains("protocol_id")) { filter.protocol_id=json.at("protocol_id").get<int64_t>(); }
            if(json.contains("peer_ip")) { filter.peer_ip=json.at("peer_ip").get<std::string>(); }
            if(json.contains("scope")) { filter.scope=json.at("scope").get<InteractionScope>(); }
            if(json.contains("result")) { filter.result=json.at("result").get<InteractionResult>(); }
            request.filter=filter;
        }
        else { throw WebError{{HistoryErrorCode::kInvalidArgument,"unknown export selection mode"}}; }
        Ok(ctx,HistoryJson(Require(self->service->CreateExport(ctx,request))));
    }));
    server->Get("/api/interaction-export-jobs",Handler([self](auto,HttpContextPtr ctx) {
        HistoryExportListQuery query; query.limit=PageLimit(ctx); Json items=Json::array();
        for(const auto& job:Require(self->service->ListExportJobs(ctx,query))) { items.push_back(HistoryJson(job)); }
        Ok(ctx,{{"jobs",items}});
    }));
    server->Get("/api/interaction-export-jobs/:job_id",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,HistoryJson(Require(self->service->GetExportJob(ctx,Uuid(ctx,"job_id")))));
    }));
    server->addRoute(kit_muduo::http::ExpectHttpMethods::Get | kit_muduo::http::ExpectHttpMethods::Head,"/api/interaction-export-jobs/:job_id/download",std::make_shared<kit_muduo::http::FunctionServlet>(Handler([self](auto connection,HttpContextPtr ctx) {
        self->Content(connection,ctx,Require(self->service->OpenArtifact(ctx,Uuid(ctx,"job_id"))));
    })));
    server->Delete("/api/interaction-export-jobs/:job_id/artifact",Handler([self](auto,HttpContextPtr ctx) {
        Require(self->service->DeleteArtifact(ctx,Uuid(ctx,"job_id"))); Ok(ctx);
    }));
    server->Get("/api/notifications/summary",Handler([self](auto,HttpContextPtr ctx) {
        const auto after=OptionalNumber(ctx,"after_event_id").value_or(0);
        Ok(ctx,HistoryJson(Require(self->service->GetNotificationSummary(ctx,CurrentUserFromContext(ctx).user_id,after))));
    }));
    server->Get("/api/admin/interaction-history/metrics",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,Json(Require(self->service->GetMetrics(ctx))));
    }));
    server->Get("/api/admin/interaction-history/capacity",Handler([self](auto,HttpContextPtr ctx) {
        Ok(ctx,HistoryJson(Require(self->service->GetCapacity(ctx))));
    }));
    server->Post("/api/admin/interaction-sessions/:session_id/force-seal",Handler([self](auto,HttpContextPtr ctx) {
        Require(self->service->ForceSeal(ctx,Uuid(ctx,"session_id"),CurrentUserFromContext(ctx).user_id)); Ok(ctx);
    }));
    server->Delete("/api/admin/interaction-sessions/:session_id",Handler([self](auto,HttpContextPtr ctx) {
        Require(self->service->ForceDelete(ctx,Uuid(ctx,"session_id"),CurrentUserFromContext(ctx).user_id)); Ok(ctx);
    }));
}
} // namespace kit_domain
