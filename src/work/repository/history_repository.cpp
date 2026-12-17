/** @brief 历史元数据和不可变对象的转换、校验、内容读取与恢复。 */
#include "history_repository_internal.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace kit_domain {
using namespace history_repo;
namespace {
int64_t Now() { return kit_muduo::TimeStamp::NowMs(); }
void CheckRepositoryRoot(const std::string& value)
{
    const std::filesystem::path path(value);
    if(!path.is_absolute()) { throw std::invalid_argument("history repository roots must be absolute"); }
    std::filesystem::path current="/";
    for(const auto& part:path.relative_path())
    {
        if(part=="..") { throw std::invalid_argument("history repository root contains parent traversal"); }
        if(part==".") { continue; }
        current/=part;
        const auto status=std::filesystem::symlink_status(current);
        if(!std::filesystem::is_directory(status) || std::filesystem::is_symlink(status))
        { throw std::invalid_argument("history repository root must contain only real directories"); }
    }
    struct stat info{};
    if(::lstat(value.c_str(),&info)!=0 || info.st_uid!=::geteuid() || (info.st_mode&(S_IWGRP|S_IWOTH)))
    { throw std::invalid_argument("history repository root must be owned and not writable by others"); }
}
HistoryDetail Detail(const kit_dao::HistoryInteraction& row, kit_dao::HistoryDaoInterface& dao)
{
    HistoryDetail result;
    result.summary = FromRow(row); result.wire_object_id = row.wire_object_id;
    result.request_offset = row.request_offset; result.request_length = row.request_length;
    result.response_offset = row.response_offset; result.response_length = row.response_length;
    if(row.protocol_meta_json) { result.protocol_meta = Json::parse(*row.protocol_meta_json); }
    for(const auto& ref : dao.ListPayloadRefs(row.id)) { result.payload_refs.push_back(FromRow(ref)); }
    return result;
}
class ContentReader final: public HistoryContentReader
{
public:
    ContentReader(std::unique_ptr<kit_dao::ObjectReadStream> stream,
        std::vector<kit_muduo::ByteRange> ranges, std::shared_ptr<void> lease)
        :stream_(std::move(stream)), ranges_(std::move(ranges)), lease_(std::move(lease))
    { if(!ranges_.empty()) { cursor_ = ranges_.front().offset; } }
    size_t Read(uint8_t* dst, size_t length) override
    {
        if(length && !dst) { throw std::invalid_argument("null history read buffer"); }
        size_t copied = 0;
        std::array<uint8_t, 65536> discard;
        while(copied < length && index_ < ranges_.size())
        {
            const auto& range = ranges_[index_];
            while(cursor_ < range.offset)
            {
                const size_t count = stream_->Read(discard.data(), std::min<uint64_t>(discard.size(), range.offset - cursor_));
                if(count == 0) { throw std::runtime_error("unexpected EOF before payload range"); }
                cursor_ += count;
            }
            const uint64_t end = range.offset + range.length;
            if(cursor_ == end) { ++index_; continue; }
            const size_t count = stream_->Read(dst + copied, std::min<uint64_t>(length - copied, end - cursor_));
            if(count == 0) { throw std::runtime_error("unexpected EOF inside history content"); }
            copied += count; cursor_ += count;
        }
        return copied;
    }
private:
    std::unique_ptr<kit_dao::ObjectReadStream> stream_;
    std::vector<kit_muduo::ByteRange> ranges_;
    std::shared_ptr<void> lease_;
    size_t index_{0};
    uint64_t cursor_{0};
};
}

HistoryRepository::HistoryRepository(std::shared_ptr<kit_dao::HistoryDaoInterface> dao,
    std::shared_ptr<kit_dao::InteractionObjectStorage> raw,
    std::shared_ptr<kit_dao::InteractionObjectStorage> exports, HistoryRepositoryConfig config)
    :impl_(std::make_unique<Impl>())
{
    if(!dao || !raw || !exports || raw->StorageLocationId() == exports->StorageLocationId()
       || config.export_max_bytes == 0 || config.export_max_bytes > InteractionHistoryLimits::kMaxExportUncompressedBytes
       || config.export_max_records <= 0 || config.export_max_records > InteractionHistoryLimits::kMaxExportSnapshotRecords)
    { throw std::invalid_argument("invalid history repository configuration"); }
    CheckRepositoryRoot(config.temp_root); CheckRepositoryRoot(config.capacity_root);
    struct stat temp{},root{};
    if(::stat(config.temp_root.c_str(),&temp)!=0 || ::stat(config.capacity_root.c_str(),&root)!=0 || temp.st_dev!=root.st_dev)
    { throw std::invalid_argument("history staging and capacity roots must share a filesystem"); }
    impl_->dao = std::move(dao); impl_->raw = std::move(raw); impl_->exports = std::move(exports);
    impl_->config = std::move(config);
}
HistoryRepository::~HistoryRepository() = default;
kit_dao::InteractionObjectStorage& HistoryRepository::Impl::Storage(const kit_dao::HistoryObject& object)
{
    if(object.storage_location_id == raw->StorageLocationId()) { return *raw; }
    if(object.storage_location_id == exports->StorageLocationId()) { return *exports; }
    throw Failure(HistoryErrorCode::kUnavailable, "unknown history storage location");
}
kit_dao::HistoryObject HistoryRepository::Impl::Object(const std::string& id, bool ready)
{
    Uuid(id); const auto object = dao->GetObjectById(id);
    Require(object.has_value(), HistoryErrorCode::kNotFound, "history object not found");
    Require(!ready || object->state == 2, HistoryErrorCode::kConflict, "history object is not ready");
    return *object;
}
kit_dao::HistoryInteraction HistoryRepository::Impl::Record(const std::string& id)
{
    Uuid(id); auto record = dao->GetRecordById(id);
    Require(record.has_value(), HistoryErrorCode::kNotFound, "ready history record not found");
    return *record;
}
void HistoryRepository::Impl::Verify(const kit_dao::HistoryObject& object)
{
    auto& storage = Storage(object);
    const auto stat = storage.Stat(object.object_key);
    bool valid = stat && stat->size_bytes == static_cast<uint64_t>(object.expected_size_bytes);
    if(valid)
    {
        auto stream = storage.OpenRead(object.object_key, {});
        kit_muduo::Sha256Stream hash;
        std::vector<uint8_t> buffer(1 << 20);
        uint64_t count = 0;
        for(;;)
        {
            const size_t read = stream->Read(buffer.data(), buffer.size());
            if(!read) { break; }
            hash.Update(buffer.data(), read); count += read;
        }
        valid = count == static_cast<uint64_t>(object.expected_size_bytes) && hash.HexDigest() == object.expected_sha256;
    }
    if(!valid)
    {
        dao->MarkObjectFailed(object.id, "history object integrity check failed", Now());
        { std::lock_guard<std::mutex> lock(capacity_mutex); capacity_cache.degraded=true; }
        throw Failure(HistoryErrorCode::kStorageFailed, "history object is missing or corrupt");
    }
}
HistoryContent HistoryRepository::Impl::Open(const kit_dao::HistoryObject& object,
    std::vector<kit_muduo::ByteRange> ranges, std::string name, bool verify)
{
    // 先登记读取租约，清理器在同一 registry 锁下决定物理删除。
    auto lease = AcquireReader(readers, object.id);
    Require(Object(object.id).state == 2, HistoryErrorCode::kConflict, "history content no longer ready");
    uint64_t size = 0;
    for(const auto& range : ranges) { size += range.length; }
    if(size > 0)
    {
        std::string error;
        Require(ValidatePayloadRanges(ranges, object.expected_size_bytes, size, error),
            HistoryErrorCode::kStorageFailed, "invalid stored content ranges");
    }
    else { Require(ranges.empty(), HistoryErrorCode::kStorageFailed, "invalid empty content ranges"); }
    if(verify) { Verify(object); }
    const uint64_t offset = ranges.empty() ? 0 : ranges.front().offset;
    const uint64_t length = ranges.empty() ? 0 : ranges.back().offset + ranges.back().length - offset;
    auto stream = Storage(object).OpenRead(object.object_key, {offset, length});
    return {std::make_shared<ContentReader>(std::move(stream), std::move(ranges), std::move(lease)),
        size, "application/octet-stream", std::move(name)};
}
HistoryResult<HistorySession> HistoryRepository::OpenSession(const HistorySession& session)
{ return Call([&] { Uuid(session.id); Require(impl_->dao->InsertSession(ToRow(session)), HistoryErrorCode::kConflict, "active history session already exists"); return session; }); }
HistoryResult<HistorySession> HistoryRepository::GetSession(const std::string& id)
{ return Call([&] { Uuid(id); auto row = impl_->dao->GetSessionById(id); Require(row.has_value(), HistoryErrorCode::kNotFound, "history session not found"); return FromRow(*row); }); }
HistoryResult<HistorySession> HistoryRepository::GetActiveSessionByProject(int64_t project)
{ return Call([&] { auto row = impl_->dao->GetActiveSessionByProject(project); Require(row.has_value(), HistoryErrorCode::kNotFound, "active history session not found"); return FromRow(*row); }); }
HistoryResult<std::vector<HistorySession>> HistoryRepository::ListSessions(const HistorySessionListQuery& query)
{ return Call([&] { ListLimit(query.limit); std::vector<HistorySession> out; for(const auto& row : impl_->dao->ListSessions(ToRow(query))) { out.push_back(FromRow(row)); } return out; }); }
HistoryResult<void> HistoryRepository::CommitSessionTransition(const HistorySession& next,
    HistorySessionState expect, const HistorySessionAudit& audit, const std::optional<HistorySessionGap>& gap,
    const HistoryNotification& event)
{
    return Call([&] {
        Uuid(next.id); kit_dao::SessionTransitionCommand command;
        command.next = ToRow(next); command.expect_state = static_cast<int32_t>(expect);
        command.audit = {audit.id, audit.session_id, static_cast<int32_t>(audit.action), audit.actor_user_id, audit.detail, audit.created_at_ms};
        if(gap) { command.opened_gap = ToRow(*gap); } command.notification = ToRow(event);
        Require(impl_->dao->CommitSessionTransition(command), HistoryErrorCode::kConflict, "history transition conflicts with state, writes or exports");
    });
}
HistoryResult<void> HistoryRepository::DeleteSession(const std::string& id, std::optional<int64_t> actor, HistorySessionAuditAction action)
{ return Call([&] { Uuid(id); Require(impl_->dao->DeleteSession(id, kit_dao::HistorySessionAudit{kit_muduo::GenerateUuidV7(),id,static_cast<int32_t>(action),actor,"history session deleted",Now()}), HistoryErrorCode::kConflict, "history session is active or protected by export"); }); }
HistoryResult<void> HistoryRepository::SaveInteraction(const HistoryInteraction& interaction)
{
    return Call([&] {
        Uuid(interaction.record_id); Uuid(interaction.object_id); Uuid(interaction.session_id);
        Require(interaction.request_length == interaction.capture.requestLength()
            && interaction.response_length == interaction.capture.responseLength()
            && interaction.request_offset == 0 && interaction.response_offset == interaction.request_length
            && interaction.request_length <= InteractionHistoryLimits::kMaxRequestWireBytes
            && interaction.response_length <= InteractionHistoryLimits::kMaxResponseWireBytes,
            HistoryErrorCode::kInvalidArgument, "history capture layout mismatch");
        auto source = std::make_shared<kit_dao::WireCaptureInputStream>(interaction.capture);
        kit_muduo::Sha256Stream hash; std::vector<uint8_t> buffer(1 << 20);
        for(size_t n = source->Read(buffer.data(), buffer.size()); n; n = source->Read(buffer.data(), buffer.size()))
        { hash.Update(buffer.data(), n); }
        source->Rewind();
        const std::string digest = hash.HexDigest();
        const std::string key = "sessions/" + interaction.session_id + '/' + interaction.object_id + ".wire";
        kit_dao::PendingWriteCommand command;
        auto& object = command.object;
        object.id = interaction.object_id; object.object_kind = 1;
        object.storage_location_id = impl_->raw->StorageLocationId(); object.object_key = key;
        object.expected_size_bytes = interaction.bundleSize(); object.expected_sha256 = digest;
        object.state = 1; object.created_at_ms = object.updated_at_ms = interaction.request_received_ms;
        auto& row = command.record;
        row.id = interaction.record_id; row.session_id = interaction.session_id;
        row.project_id = interaction.project_id; row.protocol_id = interaction.protocol_id;
        row.scope = static_cast<int32_t>(interaction.scope); row.protocol_type = static_cast<int32_t>(interaction.protocol_type);
        row.result = static_cast<int32_t>(interaction.result); row.state = 1;
        row.request_received_ms = interaction.request_received_ms; row.response_queued_ms = interaction.response_queued_ms;
        row.duration_ms = interaction.duration_ms; row.peer_ip = interaction.peer_ip; row.peer_port = interaction.peer_port;
        row.wire_object_id = object.id; row.request_length = interaction.request_length;
        row.response_offset = interaction.response_offset; row.response_length = interaction.response_length;
        row.bundle_size_bytes = interaction.bundleSize(); row.error_message = interaction.error_message;
        row.created_at_ms = interaction.request_received_ms;
        if(interaction.protocol_meta) { row.protocol_meta_json = interaction.protocol_meta->dump(); }
        uint64_t metadata_bytes = row.protocol_meta_json ? row.protocol_meta_json->size() : 0;
        for(const auto& ref : interaction.payload_refs)
        {
            Uuid(ref.id); std::string error;
            const uint64_t side_length = ref.side == HistorySide::kResponse ? interaction.response_length : interaction.request_length;
            Require(ref.record_id == row.id && ref.source_object_id == object.id
                && ValidatePayloadRanges(ref.ranges, side_length, ref.size_bytes, error)
                && (!ref.source_meta || ValidatePayloadSourceMeta(*ref.source_meta, error)),
                HistoryErrorCode::kInvalidArgument, "invalid history payload reference");
            auto stored = ToRow(ref);
            metadata_bytes += stored.ranges_json.size() + (stored.source_meta_json ? stored.source_meta_json->size() : 0);
            command.refs.push_back(std::move(stored));
        }
        Require(metadata_bytes <= InteractionHistoryLimits::kMaxExportJsonlLineBytes,
            HistoryErrorCode::kOverLimit, "history payload metadata exceeds record limit");
        Require(impl_->dao->BeginPending(command), HistoryErrorCode::kConflict, "history write conflicts with state or quota");
        try
        {
            const auto duration=impl_->object_write_latency.Measure();
            impl_->raw->Put({key, source, interaction.bundleSize(), digest});
        }
        catch(const std::exception&)
        {
            // 无论对象是否已经发布，failed 都保留 key，清理器最终回收；gap ID 与写入 ID 一致。
            const kit_dao::HistoryGap gap{interaction.record_id, interaction.session_id, 3,
                interaction.request_received_ms, interaction.request_received_ms, 1, static_cast<int64_t>(interaction.bundleSize())};
            if(!impl_->dao->MarkFailed(interaction.record_id, "history object write failed", gap))
            { throw Failure(HistoryErrorCode::kUnavailable, "history write requires pending recovery"); }
            throw Failure(HistoryErrorCode::kStorageFailed, "history object write failed; loss recorded");
        }
        Require(impl_->dao->MarkReady(interaction.record_id, interaction.bundleSize(), digest, Now()),
            HistoryErrorCode::kUnavailable, "published history object requires pending recovery");
    });
}
HistoryResult<std::vector<HistoryEvictionCandidate>> HistoryRepository::ListEvictionCandidates(const std::string& id, int32_t offset, int32_t limit)
{ return Call([&] { Uuid(id); std::vector<HistoryEvictionCandidate> out; for(const auto& row : impl_->dao->ListOldestForEviction(id, offset, limit)) { out.push_back({row.id, row.wire_object_id, static_cast<uint64_t>(row.bundle_size_bytes)}); } return out; }); }
HistoryResult<void> HistoryRepository::CommitEviction(const EvictionPlan& plan)
{ return Call([&] { Require(!plan.insufficient && impl_->dao->EvictRecords(plan.session_id, plan.record_ids), HistoryErrorCode::kConflict, "history eviction plan became invalid"); }); }
HistoryResult<HistoryPage> HistoryRepository::Query(const HistoryQuery& query)
{
    return Call([&] {
        Uuid(query.session_id); ListLimit(query.limit);
        if(query.cursor) { Uuid(query.cursor->record_id); }
        auto rows = impl_->dao->QueryRecords(ToRow(query), query.limit + 1);
        HistoryPage page; page.has_more = rows.size() > static_cast<size_t>(query.limit);
        if(page.has_more) { rows.resize(query.limit); }
        for(const auto& row : rows) { page.records.push_back(FromRow(row)); }
        if(page.has_more) { const auto& last = page.records.back(); page.next_cursor = HistoryCursor{last.request_received_ms, last.id}; }
        return page;
    });
}
HistoryResult<HistoryDetail> HistoryRepository::GetDetail(const std::string& id)
{ return Call([&] { return Detail(impl_->Record(id), *impl_->dao); }); }
HistoryResult<HistoryPayloadRef> HistoryRepository::GetPayloadRef(const std::string& id)
{ return Call([&] { Uuid(id); auto row = impl_->dao->GetPayloadRefById(id); Require(row.has_value(), HistoryErrorCode::kNotFound, "history payload not found"); impl_->Record(row->record_id); return FromRow(*row); }); }
HistoryResult<HistoryContent> HistoryRepository::OpenRecordContent(const std::string& id, HistorySide side)
{
    return Call([&] {
        Require(side == HistorySide::kRequest || side == HistorySide::kResponse || side == HistorySide::kNotice,
            HistoryErrorCode::kInvalidArgument, "invalid history content side");
        const auto record = impl_->Record(id); const bool response = side == HistorySide::kResponse;
        const uint64_t offset = response ? record.response_offset : record.request_offset;
        const uint64_t length = response ? record.response_length : record.request_length;
        return impl_->Open(impl_->Object(record.wire_object_id), length ? std::vector<kit_muduo::ByteRange>{{offset,length}} : std::vector<kit_muduo::ByteRange>{},
            id + (response ? "-response.bin" : "-request.bin"));
    });
}
HistoryResult<HistoryContent> HistoryRepository::OpenPayloadContent(const std::string& id)
{
    return Call([&] {
        Uuid(id); const auto stored = impl_->dao->GetPayloadRefById(id);
        Require(stored.has_value(), HistoryErrorCode::kNotFound, "history payload not found");
        const auto ref = FromRow(*stored); const auto record = impl_->Record(ref.record_id);
        const uint64_t side_length = ref.side == HistorySide::kResponse ? record.response_length : record.request_length;
        std::string error;
        Require(ref.source_object_id == record.wire_object_id && ValidatePayloadRanges(ref.ranges, side_length, ref.size_bytes, error),
            HistoryErrorCode::kStorageFailed, "stored history payload ranges are invalid");
        auto ranges = ref.ranges;
        const uint64_t base = ref.side == HistorySide::kResponse ? record.response_offset : record.request_offset;
        for(auto& range : ranges) { range.offset += base; }
        return impl_->Open(impl_->Object(record.wire_object_id), std::move(ranges), id + ".bin");
    });
}
HistoryResult<HistoryContent> HistoryRepository::OpenWireBundle(const std::string& id)
{
    return Call([&] { const auto record = impl_->Record(id); const auto object = impl_->Object(record.wire_object_id);
        return impl_->Open(object, object.expected_size_bytes ? std::vector<kit_muduo::ByteRange>{{0,static_cast<uint64_t>(object.expected_size_bytes)}} : std::vector<kit_muduo::ByteRange>{}, id + ".wire"); });
}
HistoryResult<std::vector<uint8_t>> HistoryRepository::ReadPayload(const HistoryPayloadRef& ref, uint64_t max_bytes)
{
    return Call([&] {
        Require(max_bytes <= InteractionHistoryLimits::kMaxInlineImageBytes, HistoryErrorCode::kOverLimit, "payload preview limit too large");
        auto content = OpenPayloadContent(ref.id); if(!content.ok()) { throw Failure(content.error.code, content.error.message); }
        std::vector<uint8_t> bytes(std::min(content.val.size_bytes, max_bytes));
        size_t cursor = 0;
        while(cursor < bytes.size()) { const size_t read = content.val.reader->Read(bytes.data()+cursor, bytes.size()-cursor); Require(read != 0, HistoryErrorCode::kStorageFailed, "payload preview ended early"); cursor += read; }
        return bytes;
    });
}
HistoryResult<void> HistoryRepository::ReportCorruptRecord(const std::string& id, const std::string&)
{ return Call([&] { const auto row = impl_->Record(id); Require(impl_->dao->MarkObjectFailed(row.wire_object_id, "history content integrity failed", Now()), HistoryErrorCode::kConflict, "history object already changed"); }); }
HistoryResult<std::vector<HistorySessionGap>> HistoryRepository::ListGaps(const std::string& id)
{ return Call([&] { Uuid(id); std::vector<HistorySessionGap> out; for(const auto& row : impl_->dao->ListGaps(id)) { out.push_back(FromRow(row)); } return out; }); }
HistoryResult<void> HistoryRepository::RecordDrop(const HistoryDropBatch& batch)
{ return Call([&] { Uuid(batch.id); Uuid(batch.session_id); Require(batch.to_ms >= batch.from_ms && batch.dropped_records > 0, HistoryErrorCode::kInvalidArgument, "invalid history loss batch"); impl_->dao->RecordDrop(DropRow(batch)); }); }
HistoryResult<void> HistoryRepository::ExtendGapBoundary(const std::string& id, const std::string& gap_id, int64_t at)
{ return Call([&] { Require(impl_->dao->ExtendGapBoundary(id, gap_id, at), HistoryErrorCode::kConflict, "history gap boundary no longer available"); }); }
HistoryResult<NotificationSummary> HistoryRepository::QueryNotifications(int64_t user, int64_t after, int32_t limit)
{
    return Call([&] {
        ListLimit(limit); Require(after >= 0 && user > 0, HistoryErrorCode::kInvalidArgument, "invalid notification query");
        NotificationSummary out; out.last_event_id = after;
        for(const auto& row : impl_->dao->QueryNotifications(user, after, limit)) { out.events.push_back(FromRow(row)); out.last_event_id = row.id; }
        HistorySessionListQuery query; query.owner_user_id = user; query.limit = 100;
        // 活跃状态分别分页，避免普通封存历史挤掉当前录制状态。
        for(const auto state : {HistorySessionState::kRecording, HistorySessionState::kPaused})
        {
            query.state = state; query.before_started_at_ms.reset(); query.before_id.reset();
            for(;;)
            {
                const auto rows = impl_->dao->ListSessions(ToRow(query));
                for(const auto& row : rows)
                {
                    NotificationSessionView view; view.session = FromRow(row);
                    const auto gaps = impl_->dao->ListGaps(row.id);
                    view.has_open_gap = std::any_of(gaps.begin(), gaps.end(), [](const auto& gap) { return !gap.to_ms; });
                    out.sessions.push_back(std::move(view));
                }
                if(rows.size() < 100) { break; }
                query.before_started_at_ms = rows.back().started_at_ms; query.before_id = rows.back().id;
            }
        }
        std::lock_guard<std::mutex> lock(impl_->capacity_mutex); out.capacity = impl_->capacity_cache;
        return out;
    });
}
HistoryResult<HistoryExportJob> HistoryRepository::CreateExportJob(const CreateExportRequest& request)
{
    return Call([&] {
        Uuid(request.session_id); kit_dao::ExportCreateCommand command;
        command.job.id = kit_muduo::GenerateUuidV7(); command.job.session_id = request.session_id;
        command.job.source_session_id = request.session_id; command.job.created_by = request.created_by;
        command.job.selection_mode = static_cast<int32_t>(request.mode); command.job.state = 1;
        command.job.created_at_ms = Now(); command.record_ids = request.record_ids;
        command.max_records = impl_->config.export_max_records; command.max_logical_bytes = impl_->config.export_max_bytes;
        if(request.filter)
        {
            Require(request.filter->session_id == request.session_id, HistoryErrorCode::kInvalidArgument, "export filter belongs to another session");
            auto filter = *request.filter; filter.cursor.reset();
            command.filter = ToRow(filter);
            Json json = Json::object();
            if(filter.received_from_ms) { json["received_from_ms"] = *filter.received_from_ms; }
            if(filter.received_to_ms) { json["received_to_ms"] = *filter.received_to_ms; }
            if(filter.protocol_id) { json["protocol_id"] = *filter.protocol_id; }
            if(filter.scope) { json["scope"] = *filter.scope; }
            if(filter.result) { json["result"] = *filter.result; }
            if(filter.peer_ip) { json["peer_ip"] = *filter.peer_ip; }
            command.job.filter_json = json.dump();
        }
        const auto session = impl_->dao->GetSessionById(request.session_id);
        Require(session.has_value(), HistoryErrorCode::kNotFound, "export source session not found");
        Require(session->state != 1, HistoryErrorCode::kConflict, "pause history before export");
        command.job.project_id = session->project_id;
        return FromRow(impl_->dao->InsertExportJob(command));
    });
}
HistoryResult<std::optional<HistoryExportJob>> HistoryRepository::ClaimNextExportJob(int64_t at)
{ return Call([&]() -> std::optional<HistoryExportJob> { auto row = impl_->dao->ClaimNextExportJob(at); if(row) { return FromRow(*row); } return std::nullopt; }); }
HistoryResult<std::vector<HistoryRecordId>> HistoryRepository::ListExportJobRecords(const std::string& id, int32_t offset, int32_t limit)
{ return Call([&] { Uuid(id); return impl_->dao->ListExportJobRecords(id,offset,limit); }); }
HistoryResult<std::vector<HistoryExportJob>> HistoryRepository::ListExportJobs(const HistoryExportListQuery& query)
{ return Call([&] { ListLimit(query.limit); std::vector<HistoryExportJob> out; for(const auto& row : impl_->dao->ListExportJobs({query.created_by,query.limit})) { out.push_back(FromRow(row)); } return out; }); }
HistoryResult<HistoryExportJob> HistoryRepository::GetExportJob(const std::string& id)
{ return Call([&] { Uuid(id); const auto row = impl_->dao->GetExportJobById(id); Require(row.has_value(), HistoryErrorCode::kNotFound, "history export job not found"); return FromRow(*row); }); }
HistoryResult<HistoryObjectId> HistoryRepository::BuildExportArtifact(const HistoryExportJob& job)
{ return Call([&] { const auto duration=impl_->export_latency.Measure(); return impl_->Export(job); }); }
HistoryResult<void> HistoryRepository::CompleteExportJob(const std::string& id,const std::string& artifact,int64_t expires)
{ return Call([&] { Require(impl_->dao->CompleteExportJob(id,artifact,expires), HistoryErrorCode::kConflict, "export completion requires ready artifact and running job"); }); }
HistoryResult<void> HistoryRepository::FailExportJob(const std::string& id,const std::string&)
{ return Call([&] { Require(impl_->dao->FailExportJob(id,"history export failed"), HistoryErrorCode::kConflict,"export already terminated"); }); }
HistoryResult<HistoryContent> HistoryRepository::OpenArtifact(const std::string& id)
{
    return Call([&] { Uuid(id); const auto job=impl_->dao->GetExportJobById(id);
        Require(job && job->state==3 && job->artifact_object_id && job->expires_at_ms && *job->expires_at_ms>Now(), HistoryErrorCode::kNotFound,"history export artifact unavailable or expired");
        const auto object=impl_->Object(*job->artifact_object_id);
        Require(object.export_job_id == id && object.object_kind == 2,HistoryErrorCode::kStorageFailed,"artifact object identity mismatch");
        auto content=impl_->Open(object,{{0,static_cast<uint64_t>(object.expected_size_bytes)}},"kit-history-"+id+".tar.zst");
        content.safe_content_type="application/zstd"; return content; });
}
HistoryResult<void> HistoryRepository::DeleteArtifact(const std::string& id)
{ return Call([&] { Uuid(id); Require(impl_->dao->DeleteArtifact(id),HistoryErrorCode::kConflict,"cannot delete active export artifact"); }); }
HistoryResult<std::vector<HistoryExportJob>> HistoryRepository::ListExpiredExportJobs(int64_t at,int32_t limit)
{ return Call([&] { std::vector<HistoryExportJob> out; for(const auto& row:impl_->dao->ListExpiredExportJobs(at,limit)) { out.push_back(FromRow(row)); } return out; }); }
HistoryResult<int32_t> HistoryRepository::RecoverPending(int64_t older)
{
    return Call([&] { int32_t count=0; std::string after;
        for(;;) { const auto objects=impl_->dao->ScanPendingObjects(older,after,100); if(objects.empty()) { break; }
            for(const auto& object:objects) { after=object.id;
                if(object.object_kind==2 && object.export_job_id && !impl_->Storage(object).Stat(object.object_key))
                {
                    const auto job=impl_->dao->GetExportJobById(*object.export_job_id);
                    if(job && (job->state==1 || job->state==2)) { continue; }
                }
                auto lease=AcquireReader(impl_->readers,object.id);
                try { impl_->Verify(object); }
                catch(const Failure& error) { if(error.error.code==HistoryErrorCode::kStorageFailed) { ++count; continue; } throw; }
                bool ready=false;
                if(object.object_kind==2) { ready=impl_->dao->MarkArtifactReady(object.id,object.expected_size_bytes,object.expected_sha256,Now()); }
                else { const auto record=impl_->dao->GetRecordByObjectId(object.id); if(record) { ready=impl_->dao->MarkReady(record->id,object.expected_size_bytes,object.expected_sha256,Now()); } }
                Require(ready,HistoryErrorCode::kConflict,"pending history object could not become ready"); ++count;
            }
        } return count; });
}
HistoryResult<int32_t> HistoryRepository::ReconcileReadyObjects(int32_t limit)
{
    return Call([&] { ListLimit(limit); std::lock_guard<std::mutex> lock(impl_->reconcile_mutex);
        const auto objects=impl_->dao->ScanReadyObjects(impl_->reconcile_after,limit);
        int32_t count=0;
        for(const auto& object:objects) { auto lease=AcquireReader(impl_->readers,object.id);
            try { impl_->Verify(object); } catch(const Failure& error) { if(error.error.code!=HistoryErrorCode::kStorageFailed) { throw; } }
            impl_->reconcile_after=object.id; ++count;
        }
        if(objects.size()<static_cast<size_t>(limit)) { impl_->reconcile_after.clear(); }
        const auto capacity=impl_->ProbeCapacity();
        { std::lock_guard<std::mutex> guard(impl_->capacity_mutex); impl_->capacity_cache=capacity; }
        return count;
    });
}
HistoryResult<int32_t> HistoryRepository::SweepDeletingObjects()
{
    return Call([&] { int32_t count=0; std::string after;
        for(;;) { const auto objects=impl_->dao->ScanDeletingObjects(after,100); if(objects.empty()) { break; }
            for(const auto& object:objects) { after=object.id; std::lock_guard<std::mutex> lock(impl_->readers->mutex);
                if(impl_->readers->active.count(object.id)) { continue; }
                impl_->Storage(object).Delete(object.object_key);
                if(impl_->dao->MarkObjectDeleted(object.id,Now())) { ++count; }
            }
        } return count; });
}
HistoryResult<int32_t> HistoryRepository::SweepStaleTemp(int64_t older)
{ return Call([&] { const auto count=impl_->raw->SweepStaleTemp(older)+impl_->exports->SweepStaleTemp(older); impl_->orphan_tmp_deleted+=count; return count; }); }
HistoryResult<int32_t> HistoryRepository::RecoverInterruptedExports()
{ return Call([&] { return impl_->dao->RecoverInterruptedExports(Now()); }); }
HistoryCapacity HistoryRepository::Impl::ProbeCapacity()
{
    auto capacity=FromRow(dao->GetGlobalUsage()); capacity.limit_bytes=config.global_capacity_bytes;
    capacity.total_bytes=0;
    struct statvfs volume{};
    Require(::statvfs(config.capacity_root.c_str(),&volume)==0,HistoryErrorCode::kUnavailable,"history volume capacity unavailable");
    capacity.available_bytes=static_cast<uint64_t>(volume.f_bavail)*volume.f_frsize;
    for(const auto& entry:std::filesystem::recursive_directory_iterator(config.capacity_root))
    {
        struct stat info{};
        if(::lstat(entry.path().c_str(),&info)!=0) { throw Failure(HistoryErrorCode::kUnavailable,"history capacity scan failed"); }
        if(S_ISREG(info.st_mode)) { capacity.total_bytes+=static_cast<uint64_t>(info.st_blocks)*512; }
    }
    {
        std::lock_guard<std::mutex> lock(staging->mutex);
        for(const auto& item:staging->files)
        {
            struct stat info{};
            if(::fstat(item.first,&info)!=0) { throw Failure(HistoryErrorCode::kUnavailable,"history staging capacity unavailable"); }
            capacity.temporary_bytes+=static_cast<uint64_t>(info.st_blocks)*512;
        }
    }
    capacity.total_bytes+=capacity.temporary_bytes;
    capacity.used_percent=capacity.limit_bytes ? std::min<uint64_t>(100,capacity.total_bytes*100/capacity.limit_bytes) : 100;
    capacity.degraded=capacity.total_bytes>=capacity.limit_bytes || (volume.f_flag&ST_RDONLY)
        || ::access(config.capacity_root.c_str(),W_OK|X_OK)!=0 || ::access(config.temp_root.c_str(),W_OK|X_OK)!=0;
    const auto pending=dao->ScanPendingObjects(kit_muduo::TimeStamp::NowMs()-InteractionHistoryLimits::kPendingGraceMs,"",1);
    capacity.degraded=capacity.degraded || !pending.empty();
    return capacity;
}
HistoryResult<HistoryStorageMetrics> HistoryRepository::GetMetrics()
{
    return Call([&] {
        const auto rows=impl_->dao->GetStatistics();
        HistoryStorageMetrics metrics;
        metrics.pending_records=rows.pending_records; metrics.pending_oldest_age_ms=rows.pending_oldest_age_ms;
        for(const auto& entry:rows.sessions_by_state)
        { metrics.session_count_by_state[Json(static_cast<HistorySessionState>(entry.first)).get<std::string>()]=entry.second; }
        for(const auto& entry:rows.gaps_by_reason)
        { metrics.gap_count_by_reason[Json(static_cast<HistorySessionGapReason>(entry.first)).get<std::string>()]=entry.second; }
        for(const auto& entry:rows.exports_by_state)
        { metrics.export_count_by_state[Json(static_cast<HistoryExportJobState>(entry.first)).get<std::string>()]=entry.second; }
        for(const auto& entry:rows.session_usage) { metrics.session_used_bytes[entry.session_id]=entry.used_bytes; }
        metrics.evicted_records_total=rows.evicted_records_total; metrics.evicted_bytes_total=rows.evicted_bytes_total;
        metrics.orphan_tmp_deleted_total=impl_->orphan_tmp_deleted;
        metrics.sqlite_tx_seconds=HistoryLatency(rows.sqlite_transactions);
        metrics.object_write_seconds=HistoryLatency(impl_->object_write_latency.Snapshot());
        metrics.export_seconds=HistoryLatency(impl_->export_latency.Snapshot());
        return metrics;
    });
}
HistoryResult<HistoryCapacity> HistoryRepository::GetGlobalUsage()
{ return Call([&] { std::lock_guard<std::mutex> lock(impl_->capacity_mutex); return impl_->capacity_cache; }); }
HistoryResult<HistoryCapacity> HistoryRepository::GetUserSealedUsage(int64_t user)
{ return Call([&] { return FromRow(impl_->dao->GetUserSealedUsage(user)); }); }
HistoryResult<int32_t> HistoryRepository::SealInterruptedSessions()
{ return Call([&] { return impl_->dao->SealInterruptedSessions(Now()); }); }
HistoryResult<void> HistoryRepository::Checkpoint()
{ return Call([&] { impl_->dao->Checkpoint(); }); }
HistoryResult<void> HistoryRepository::Migrate()
{ return Call([&] { impl_->dao->Migrate(); std::lock_guard<std::mutex> lock(impl_->capacity_mutex); impl_->capacity_cache=impl_->ProbeCapacity(); }); }
} // namespace kit_domain
