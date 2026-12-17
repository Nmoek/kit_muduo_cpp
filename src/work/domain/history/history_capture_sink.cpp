/**
 * @file history_capture_sink.cpp
 * @brief Observation 历史接纳、会话边界、排空与丢弃留证
 * @author Kewin Li
 */
#include "domain/protocol_interaction_hub.h"

#include "base/time_stamp.h"
#include "base/util.h"
#include "net/http/multiform.h"

#include <array>
#include <condition_variable>
#include <deque>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace kit_domain {
namespace {

using Clock = std::chrono::steady_clock;

HistoryResult<void> Unavailable(const std::string& detail)
{ return {{HistoryErrorCode::kUnavailable, detail}}; }

void AddBytes(uint64_t& total, uint64_t bytes) noexcept
{
    total = bytes > std::numeric_limits<uint64_t>::max() - total
        ? std::numeric_limits<uint64_t>::max() : total + bytes;
}

uint64_t JsonRetained(const nlohmann::json& value) noexcept
{
    uint64_t total = sizeof(value);
    if(value.is_string()) { AddBytes(total, value.get_ref<const std::string&>().capacity()); }
    else if(value.is_array())
    {
        AddBytes(total, value.get_ref<const nlohmann::json::array_t&>().capacity() * sizeof(nlohmann::json));
        for(const auto& item : value) { AddBytes(total, JsonRetained(item)); }
    }
    else if(value.is_object())
    {
        for(auto it = value.begin(); it != value.end(); ++it)
        {
            AddBytes(total, sizeof(nlohmann::json::object_t::value_type) + 4 * sizeof(void*));
            AddBytes(total, it.key().capacity());
            AddBytes(total, JsonRetained(it.value()));
        }
    }
    return total;
}

InteractionPayloadKind GuessKind(const InteractionSideCapture& side, ProtocolType protocol)
{
    ProtocolBodyType type = side.expect_body_type;
    if(protocol == ProtocolType::kHttp || protocol == ProtocolType::kHttps)
    { type = kit_muduo::http::GuessProtocolBodyTypeFromContentMeta(side.content_meta); }
    auto kind = (protocol == ProtocolType::kHttp || protocol == ProtocolType::kHttps)
        ? ContentMetaToInteractionKind(side.content_meta) : ProtocolBodyTypeToInterKind(type);
    return kind == InteractionPayloadKind::kUnknown ? InteractionPayloadKind::kBinary : kind;
}

} // namespace

uint64_t RetainedObservationBytes(const ProtocolInteractionObservation& observation) noexcept
{
    uint64_t bytes = sizeof(observation);
    AddBytes(bytes, observation.peer_addr.capacity());
    AddBytes(bytes, observation.peer_ip.capacity());
    AddBytes(bytes, observation.error_message.capacity());
    const kit_muduo::SharedBytes* first = nullptr;
    for(const auto* side : {&observation.request, &observation.response})
    {
        if(side->wire_bytes && side->wire_bytes.get() != first)
        {
            AddBytes(bytes, side->wire_bytes->retainedBytes());
            first = side->wire_bytes.get();
        }
        AddBytes(bytes, side->body_ranges.capacity() * sizeof(kit_muduo::ByteRange));
        AddBytes(bytes, JsonRetained(side->meta));
        AddBytes(bytes, side->head_text.capacity());
        const auto& meta = side->content_meta;
        for(const auto* text : {&meta.raw_content_type, &meta.media_type,
                &meta.parsed_media_type.type, &meta.parsed_media_type.subtype, &meta.parsed_media_type.suffix})
        { AddBytes(bytes, text->capacity()); }
        for(const auto& item : meta.params)
        {
            AddBytes(bytes, sizeof(item) + 3 * sizeof(void*));
            AddBytes(bytes, item.first.capacity()); AddBytes(bytes, item.second.capacity());
        }
    }
    return bytes;
}

HistoryResult<HistoryInteraction> BuildHistoryInteraction(
    const ProtocolInteractionObservation& observation, const HistoryRuntimeBinding& binding)
{
    HistoryResult<HistoryInteraction> result;
    const auto fail = [&](const char* detail, HistoryErrorCode code = HistoryErrorCode::kInvalidArgument) {
        result.error = {code, detail}; return result;
    };
    if(observation.project_id != binding.project_id || observation.runtime_generation != binding.runtime_generation
       || !kit_muduo::IsCanonicalUuid(binding.session_id)
       || (observation.scope != InteractionScope::kProtocol && observation.scope != InteractionScope::kProject)
       || (observation.scope == InteractionScope::kProtocol && observation.protocol_id <= 0))
    { return fail("invalid capture identity or session binding"); }
    auto& record = result.val;
    record.record_id = kit_muduo::GenerateUuidV7();
    record.object_id = kit_muduo::GenerateUuidV7();
    record.session_id = binding.session_id;
    record.project_id = binding.project_id;
    record.owner_user_id = binding.owner_user_id;
    record.runtime_generation = binding.runtime_generation;
    record.protocol_id = observation.scope == InteractionScope::kProject ? 0 : observation.protocol_id;
    record.scope = observation.scope; record.protocol_type = observation.protocol_type;
    record.result = observation.result;
    record.request_received_ms = observation.request_received_ms > 0 ? observation.request_received_ms : observation.time_ms;
    record.response_queued_ms = observation.response_queued_ms;
    record.duration_ms = observation.duration_ms;
    record.peer_ip = observation.peer_ip; record.peer_port = observation.peer_port;
    record.error_message = observation.error_message;
    record.capture = {observation.request.wire_bytes, observation.response.wire_bytes};
    record.request_length = record.capture.requestLength();
    record.response_offset = record.request_length;
    record.response_length = record.capture.responseLength();
    if(record.request_length > InteractionHistoryLimits::kMaxRequestWireBytes
       || record.response_length > InteractionHistoryLimits::kMaxResponseWireBytes
       || record.bundleSize() > InteractionHistoryLimits::kMaxBundleBytes
       || observation.request.wire_over_limit || observation.response.wire_over_limit)
    { return fail("wire capture exceeds configured side limit", HistoryErrorCode::kOverLimit); }
    record.protocol_meta = nlohmann::json::object();
    size_t index = 0;
    for(const auto* side : {&observation.request, &observation.response})
    {
        const bool response = index++ != 0;
        const char* name = response ? "response" : "request";
        auto meta = side->meta;
        if(!meta.is_object()) { meta = nlohmann::json::object(); }
        meta["head_text"] = side->head_text;
        if(side->wire_error_sample || side->wire_truncated) { meta["capture_status"] = "error_sample"; }
        else if(!meta.contains("capture_status")) { meta["capture_status"] = "complete"; }
        meta["truncated"] = side->wire_truncated;
        meta["captured_bytes"] = side->wire_bytes ? side->wire_bytes->size() : 0;
        (*record.protocol_meta)[name] = std::move(meta);
        if(side->wire_error_sample || side->wire_truncated || side->body_size == 0) { continue; }
        std::string error;
        if(!side->wire_bytes || !ValidatePayloadRanges(side->body_ranges, side->wire_bytes->size(), side->body_size, error))
        {
            result.error = {HistoryErrorCode::kInvalidArgument, "invalid capture payload ranges: " + error};
            return result;
        }
        HistoryPayloadRef ref;
        ref.id = kit_muduo::GenerateUuidV7(); ref.record_id = record.record_id;
        ref.source_object_id = record.object_id;
        ref.side = response ? HistorySide::kResponse : HistorySide::kRequest;
        ref.ranges = side->body_ranges; ref.size_bytes = side->body_size;
        ref.content_kind = GuessKind(*side, observation.protocol_type);
        HistoryPayloadSourceMeta source;
        source.media_type = side->content_meta.media_type;
        const auto charset = side->content_meta.params.find("charset");
        if(charset != side->content_meta.params.end()) { source.charset = charset->second; }
        if(!ValidatePayloadSourceMeta(source, error))
        {
            result.error = {HistoryErrorCode::kInvalidArgument, error};
            return result;
        }
        ref.source_meta = std::move(source);
        ref.parse_state = HistoryPayloadParseState::kOk;
        record.payload_refs.push_back(std::move(ref));
        if(side->content_meta.media_type == "multipart/form-data")
        {
            auto& whole = record.payload_refs.back();
            try
            {
                const auto boundary = kit_muduo::http::GetContentTypeParam(side->content_meta, "boundary");
                if(!boundary) { throw std::invalid_argument("multipart boundary missing"); }
                const kit_muduo::SharedByteRanges body(side->wire_bytes, side->body_ranges);
                const auto parts = kit_muduo::http::MultiForm::ParseLayout(body, *boundary);
                whole.content_kind = InteractionPayloadKind::kMultiForm;
                std::vector<HistoryPayloadRef> refs;
                int32_t part_index = 0;
                for(const auto& part : parts)
                {
                    HistoryPayloadRef part_ref;
                    part_ref.id = kit_muduo::GenerateUuidV7(); part_ref.record_id = record.record_id;
                    part_ref.source_object_id = record.object_id;
                    part_ref.side = response ? HistorySide::kResponse : HistorySide::kRequest;
                    part_ref.ref_kind = HistoryPayloadRefKind::kMultipartPart;
                    part_ref.part_index = part_index++;
                    part_ref.ranges = body.Slice(part.body_offset, part.body_length)->ranges();
                    part_ref.size_bytes = part.body_length;
                    InteractionSideCapture part_hint;
                    part_hint.content_meta = part.metadata.meta;
                    part_ref.content_kind = GuessKind(part_hint, observation.protocol_type);
                    HistoryPayloadSourceMeta part_source;
                    part_source.media_type = part.metadata.meta.media_type;
                    part_source.field_name = part.metadata.name;
                    part_source.filename = part.metadata.filename;
                    const auto charset = part.metadata.meta.params.find("charset");
                    if(charset != part.metadata.meta.params.end()) { part_source.charset = charset->second; }
                    if(!ValidatePayloadSourceMeta(part_source, error))
                    { throw std::invalid_argument("invalid multipart source metadata"); }
                    part_ref.source_meta = std::move(part_source);
                    part_ref.parse_state = HistoryPayloadParseState::kOk;
                    refs.push_back(std::move(part_ref));
                }
                record.payload_refs.insert(record.payload_refs.end(),
                    std::make_move_iterator(refs.begin()), std::make_move_iterator(refs.end()));
            }
            catch(const std::exception&)
            {
                whole.parse_state = HistoryPayloadParseState::kFailed;
                whole.parse_error = "multipart layout parsing failed";
            }
        }
    }
    return result;
}

struct HistoryCaptureSink::Impl
{
    struct Session
    {
        HistoryRuntimeBinding binding;
        bool open{true};
        bool bookkeeping_failed{false};
        size_t outstanding{0};
        std::array<std::optional<HistoryDropBatch>, 5> aggregated;
        std::deque<HistoryDropBatch> retries;
        bool reporting{false};
    };
    struct Item
    {
        ProtocolInteractionObservation observation;
        std::shared_ptr<Session> session;
        uint64_t bytes{0};
    };

    Impl(HistoryCaptureSinkConfig value, PersistHandler on_persist, DropHandler on_drop)
        :config(value), persist(std::move(on_persist)), drop(std::move(on_drop)), queue(value.queue_max_records)
    {
        if(!persist || !drop || config.queue_max_records < 2 || config.queue_max_bytes == 0
           || config.stop_drain_timeout_ms < 0) { throw std::invalid_argument("invalid history capture configuration"); }
    }

    bool Pending(const Session& session) const
    {
        if(session.outstanding || session.reporting || !session.retries.empty()) { return true; }
        for(const auto& batch : session.aggregated) { if(batch) { return true; } }
        return false;
    }

    void Aggregate(Session& session, HistorySessionGapReason reason, uint64_t bytes, int64_t time)
    {
        ++dropped;
        ++dropped_by_reason[static_cast<size_t>(reason)-1];
        auto& slot = session.aggregated.at(static_cast<size_t>(reason) - 1);
        if(!slot)
        {
            HistoryDropBatch batch;
            batch.id = kit_muduo::GenerateUuidV7();
            batch.session_id = session.binding.session_id; batch.binding = session.binding;
            batch.reason = reason; batch.from_ms = batch.to_ms = time;
            slot = std::move(batch);
        }
        slot->from_ms = std::min(time, slot->from_ms);
        slot->to_ms = std::max(time, slot->to_ms);
        ++slot->dropped_records;
        AddBytes(slot->dropped_bytes, bytes);
    }

    void Process(std::shared_ptr<Item> item)
    {
        HistoryWriteResult outcome;
        bool persisted = false;
        try
        {
            auto built = BuildHistoryInteraction(item->observation, item->session->binding);
            if(built.ok()) { outcome = persist(std::move(built.val)); persisted = outcome.ok(); }
            else
            {
                outcome.error = built.error;
                std::lock_guard<std::mutex> lock(mutex);
                Aggregate(*item->session, HistorySessionGapReason::kPersistFailed,
                    built.val.bundleSize(),
                    item->observation.time_ms);
            }
        }
        catch(...)
        {
            std::lock_guard<std::mutex> lock(mutex);
            item->session->open = false;
            Aggregate(*item->session, HistorySessionGapReason::kPersistFailed,
                (item->observation.request.wire_bytes ? item->observation.request.wire_bytes->size() : 0)
                + (item->observation.response.wire_bytes ? item->observation.response.wire_bytes->size() : 0), item->observation.time_ms);
        }
        std::lock_guard<std::mutex> lock(mutex);
        if(!outcome.retry_drop && (outcome.error.code == HistoryErrorCode::kUnavailable
           || outcome.error.code == HistoryErrorCode::kBackendError))
        {
            // 事务结果不确定时不能伪造已丢失/已入库；关闭接入并使 drain 明确失败。
            item->session->open = false;
            item->session->bookkeeping_failed = true;
            ++unreported;
        }
        if(outcome.retry_drop)
        {
            item->session->open = false;
            item->session->retries.push_back(std::move(*outcome.retry_drop));
        }
        const auto session = item->session;
        const auto bytes = item->bytes;
        item.reset(); // 内容释放后才归还预算，避免下一条与在途大包叠加。
        if(persisted) { ++persisted_total; } else { ++persist_failed_total; }
        admission_times.pop_front();
        --queued_records; queued_bytes -= bytes;
        --session->outstanding;
        condition.notify_all();
    }

    bool ReportOne()
    {
        std::shared_ptr<Session> session;
        HistoryDropBatch batch;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for(const auto& entry : sessions)
            {
                if(entry.second->retries.empty())
                {
                    for(auto& slot : entry.second->aggregated)
                    {
                        if(slot)
                        {
                            entry.second->retries.push_back(std::move(*slot)); slot.reset();
                            break;
                        }
                    }
                }
                if(!entry.second->retries.empty())
                {
                    session = entry.second; session->reporting = true;
                    batch = session->retries.front(); break;
                }
            }
        }
        if(!session) { return false; }
        bool success = false;
        try { success = drop(batch).ok(); } catch(...) { }
        {
            std::lock_guard<std::mutex> lock(mutex);
            session->reporting = false;
            if(success) { session->retries.pop_front(); }
            else { session->open = false; }
            condition.notify_all();
        }
        if(!success)
        {
            std::unique_lock<std::mutex> lock(mutex);
            condition.wait_for(lock, std::chrono::milliseconds(50));
        }
        return true;
    }

    void Run() noexcept
    {
        try
        {
            for(;;)
            {
                std::shared_ptr<Item> item;
                bool timed_out = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    timed_out = stopping && Clock::now() >= stop_deadline;
                    queue.tryPop(item);
                    if(timed_out && item)
                    {
                        Aggregate(*item->session, HistorySessionGapReason::kShutdownDrop,
                            (item->observation.request.wire_bytes ? item->observation.request.wire_bytes->size() : 0)
                            + (item->observation.response.wire_bytes ? item->observation.response.wire_bytes->size() : 0),
                            item->observation.time_ms);
                        const auto session = item->session;
                        const auto bytes = item->bytes;
                        item.reset(); --session->outstanding; --queued_records; queued_bytes -= bytes;
                        admission_times.pop_front();
                        condition.notify_all();
                    }
                }
                if(item) { Process(std::move(item)); }
                const bool reported = ReportOne();
                std::unique_lock<std::mutex> lock(mutex);
                bool pending = false;
                for(const auto& entry : sessions) { pending = pending || Pending(*entry.second); }
                if(stopping && !queued_records && (!pending || timed_out)) { break; }
                if(!item && !reported && !queued_records)
                { condition.wait_for(lock, std::chrono::milliseconds(50)); }
            }
        }
        catch(...)
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++unreported;
            for(auto& entry : sessions) { entry.second->open = false; entry.second->bookkeeping_failed = true; }
        }
        std::lock_guard<std::mutex> lock(mutex);
        exited = true;
        condition.notify_all();
    }

    HistoryCaptureSinkConfig config;
    PersistHandler persist;
    DropHandler drop;
    kit_muduo::BoundedLockFreeQueue<std::shared_ptr<Item>> queue;
    mutable std::mutex mutex;
    std::mutex lifecycle_mutex;
    std::condition_variable condition;
    std::unordered_map<int64_t, std::shared_ptr<Session>> projects;
    std::unordered_map<std::string, std::shared_ptr<Session>> sessions;
    size_t queued_records{0};
    uint64_t queued_bytes{0};
    uint64_t enqueued_total{0};
    uint64_t persisted_total{0};
    uint64_t persist_failed_total{0};
    std::deque<Clock::time_point> admission_times;
    uint64_t dropped{0};
    std::array<uint64_t,5> dropped_by_reason{};
    uint64_t unreported{0};
    std::unique_ptr<kit_muduo::Thread> worker;
    bool worker_started{false};
    bool stopping{false};
    bool exited{false};
    Clock::time_point stop_deadline;
};

HistoryCaptureSink::HistoryCaptureSink(HistoryCaptureSinkConfig config, PersistHandler persist, DropHandler drop)
    :impl_(std::make_unique<Impl>(config, std::move(persist), std::move(drop))) { }
HistoryCaptureSink::~HistoryCaptureSink() { stop(); }

void HistoryCaptureSink::start()
{
    std::lock_guard<std::mutex> lifecycle(impl_->lifecycle_mutex);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->worker || impl_->stopping) { throw std::logic_error("history sink cannot be started twice"); }
    impl_->worker = std::make_unique<kit_muduo::Thread>([this]() { impl_->Run(); }, "history-capture");
    impl_->worker->start();
    impl_->worker_started = true;
}

void HistoryCaptureSink::registerSession(HistoryRuntimeBinding binding)
{
    if(binding.project_id <= 0 || binding.owner_user_id <= 0 || binding.runtime_generation == 0
       || !kit_muduo::IsCanonicalUuid(binding.session_id))
    { throw std::invalid_argument("invalid history runtime binding"); }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->stopping || impl_->exited) { throw std::logic_error("history sink is stopping"); }
    const auto old = impl_->projects.find(binding.project_id);
    if(old != impl_->projects.end())
    {
        if(old->second->binding.session_id == binding.session_id
           && old->second->binding.runtime_generation == binding.runtime_generation) { return; }
        if(old->second->open || impl_->Pending(*old->second))
        { throw std::logic_error("previous history session has not drained"); }
    }
    if(impl_->sessions.count(binding.session_id)) { throw std::logic_error("history session already bound"); }
    auto session = std::make_shared<Impl::Session>(); session->binding = std::move(binding);
    if(old != impl_->projects.end()) { impl_->sessions.erase(old->second->binding.session_id); }
    impl_->sessions[session->binding.session_id] = session;
    impl_->projects[session->binding.project_id] = session;
}

void HistoryCaptureSink::publish(const ProtocolInteractionObservation& observation) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto found = impl_->projects.find(observation.project_id);
        if(found == impl_->projects.end() || !found->second->open || impl_->stopping || impl_->exited
           || !impl_->worker || found->second->binding.runtime_generation != observation.runtime_generation) { return; }
        auto& session = *found->second;
        const auto bytes = RetainedObservationBytes(observation);
        const auto wire_bytes = (observation.request.wire_bytes ? observation.request.wire_bytes->size() : 0)
            + (observation.response.wire_bytes ? observation.response.wire_bytes->size() : 0);
        if(impl_->queued_records >= impl_->config.queue_max_records
           || bytes > impl_->config.queue_max_bytes - impl_->queued_bytes)
        {
            impl_->Aggregate(session, HistorySessionGapReason::kQueueFull, wire_bytes, observation.time_ms);
            impl_->condition.notify_all(); return;
        }
        auto item = std::make_shared<Impl::Item>();
        item->observation = observation; item->session = found->second; item->bytes = bytes;
        impl_->admission_times.push_back(Clock::now());
        if(!impl_->queue.tryPush(std::move(item)))
        {
            impl_->admission_times.pop_back();
            impl_->Aggregate(session, HistorySessionGapReason::kQueueFull, wire_bytes, observation.time_ms);
            impl_->condition.notify_all(); return;
        }
        ++impl_->enqueued_total;
        ++session.outstanding; ++impl_->queued_records; impl_->queued_bytes += bytes;
        impl_->condition.notify_all();
    }
    catch(...)
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        ++impl_->unreported;
        const auto found = impl_->projects.find(observation.project_id);
        if(found != impl_->projects.end())
        { found->second->open = false; found->second->bookkeeping_failed = true; }
        impl_->condition.notify_all();
    }
}

int64_t HistoryCaptureSink::openAdmission(const HistorySessionId& id)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto found = impl_->sessions.find(id);
    if(found == impl_->sessions.end() || impl_->stopping || impl_->exited
       || impl_->Pending(*found->second) || found->second->bookkeeping_failed)
    { throw std::logic_error("history session cannot reopen before complete drain"); }
    const auto at = kit_muduo::TimeStamp::NowMs();
    found->second->open = true;
    return at;
}
int64_t HistoryCaptureSink::closeAdmission(const HistorySessionId& id)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto found = impl_->sessions.find(id);
    if(found != impl_->sessions.end()) { found->second->open = false; }
    return kit_muduo::TimeStamp::NowMs();
}
HistoryResult<void> HistoryCaptureSink::drainSession(const HistorySessionId& id, Clock::time_point deadline)
{
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const auto found = impl_->sessions.find(id);
    if(found == impl_->sessions.end()) { return {}; }
    const auto session = found->second;
    if(session->open) { return {{HistoryErrorCode::kConflict, "close history admission before draining"}}; }
    if(!impl_->condition.wait_until(lock, deadline, [&]() {
        return !impl_->Pending(*session) || session->bookkeeping_failed || impl_->exited;
    })) { return Unavailable("history session drain timed out; admission remains closed"); }
    if(impl_->Pending(*session) || session->bookkeeping_failed)
    { return Unavailable("history session still has unreported or unfinished records"); }
    return {};
}
void HistoryCaptureSink::unregisterRuntime(int64_t project, uint64_t generation)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto found = impl_->projects.find(project);
    if(found == impl_->projects.end() || found->second->binding.runtime_generation != generation) { return; }
    if(found->second->open || impl_->Pending(*found->second) || found->second->bookkeeping_failed)
    { throw std::logic_error("cannot unregister undrained history runtime"); }
    impl_->sessions.erase(found->second->binding.session_id); impl_->projects.erase(found);
}
HistoryResult<void> HistoryCaptureSink::stop()
{
    std::lock_guard<std::mutex> lifecycle(impl_->lifecycle_mutex);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if(!impl_->stopping)
        {
            impl_->stopping = true;
            impl_->stop_deadline = Clock::now() + std::chrono::milliseconds(impl_->config.stop_drain_timeout_ms);
        }
        for(auto& entry : impl_->sessions) { entry.second->open = false; }
        impl_->condition.notify_all();
    }
    if(impl_->worker) { impl_->worker->join(); impl_->worker.reset(); }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for(const auto& entry : impl_->sessions)
    {
        if(impl_->Pending(*entry.second) || entry.second->bookkeeping_failed)
        { return Unavailable("history stopped with unreported records or gaps"); }
    }
    return {};
}
bool HistoryCaptureSink::isDraining(const HistorySessionId& id) const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto found = impl_->sessions.find(id);
    return found != impl_->sessions.end() && !found->second->open
        && (impl_->Pending(*found->second) || found->second->bookkeeping_failed);
}
size_t HistoryCaptureSink::queuedRecords() const
{ std::lock_guard<std::mutex> lock(impl_->mutex); return impl_->queued_records; }
uint64_t HistoryCaptureSink::queuedBytes() const
{ std::lock_guard<std::mutex> lock(impl_->mutex); return impl_->queued_bytes; }
uint64_t HistoryCaptureSink::droppedRecords() const
{ std::lock_guard<std::mutex> lock(impl_->mutex); return impl_->dropped; }
uint64_t HistoryCaptureSink::unreportedDrops() const
{ std::lock_guard<std::mutex> lock(impl_->mutex); return impl_->unreported; }

HistoryCaptureStats HistoryCaptureSink::statistics() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    HistoryCaptureStats stats;
    stats.enqueued_total=impl_->enqueued_total; stats.persisted_total=impl_->persisted_total;
    stats.persist_failed_total=impl_->persist_failed_total; stats.queue_records=impl_->queued_records;
    stats.queue_bytes=impl_->queued_bytes; stats.dropped_total=impl_->dropped;
    stats.unreported_drops=impl_->unreported;
    static constexpr const char* reasons[]={"manual_pause","queue_full","persist_failed","capacity_auto_pause","shutdown_drop"};
    for(size_t i=0;i<impl_->dropped_by_reason.size();++i) { stats.dropped_by_reason[reasons[i]]=impl_->dropped_by_reason[i]; }
    stats.worker_running=impl_->worker_started && !impl_->exited && !impl_->stopping;
    if(!impl_->admission_times.empty())
    { stats.queue_oldest_age_ms=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-impl_->admission_times.front()).count(); }
    return stats;
}
} // namespace kit_domain
