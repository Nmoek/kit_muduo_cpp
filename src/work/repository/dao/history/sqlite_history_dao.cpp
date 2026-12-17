/**
 * @file sqlite_history_dao.cpp
 * @brief 历史元数据 SQLite 短事务；对象 I/O 在 Repository 的事务外执行
 * @author Kewin Li
 */
#include "dao/history/sqlite_history_dao.h"

#include "base/time_stamp.h"
#include "base/util.h"
#include "dao/history/history_migration.h"
#include "dao/sqlite_orm_pool.h"
#include "sqlite_history_rows.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <limits>
#include <set>

namespace kit_dao {
namespace {

using namespace history_sql;

int64_t Now() { return kit_muduo::TimeStamp::NowMs(); }

void Limit(int32_t value, int32_t maximum = 100001)
{
    if(value <= 0 || value > maximum) { throw std::invalid_argument("history query limit out of bounds"); }
}

bool HasActiveExport(sqlite3* db, const std::string& session)
{
    return Scalar(db, "SELECT EXISTS(SELECT 1 FROM interaction_export_jobs WHERE session_id=? AND state IN (1,2))", {session}) != 0;
}

void InsertNotification(sqlite3* db, const HistoryNotification& event)
{
    Execute(db, "INSERT INTO interaction_notification_events(target_user_id,kind,severity,payload_json,created_at_ms) VALUES(?,?,?,?,?)",
        {event.target_user_id, event.kind, event.severity, event.payload_json, event.created_at_ms});
}

void ExportNotification(sqlite3* db, const HistoryExportJob& job, const char* kind, int64_t severity)
{
    Execute(db, "INSERT INTO interaction_notification_events(target_user_id,kind,severity,payload_json,created_at_ms) "
        "SELECT owner_user_id,?,?,json_object('job_id',?,'session_id',?,'project_id',?,'at_ms',?),? "
        "FROM interaction_sessions WHERE id=?",
        {std::string(kind), severity, job.id, job.source_session_id, job.project_id, Now(), Now(), job.source_session_id});
    // 管理员代用户导出时，创建者也收到通知；源会话已删除时仅通知创建者。
    Execute(db, "INSERT INTO interaction_notification_events(target_user_id,kind,severity,payload_json,created_at_ms) "
        "SELECT ?,?,?,json_object('job_id',?,'session_id',?,'project_id',?,'at_ms',?),? "
        "WHERE NOT EXISTS(SELECT 1 FROM interaction_sessions WHERE id=? AND owner_user_id=?)",
        {job.created_by, std::string(kind), severity, job.id, job.source_session_id, job.project_id,
         Now(), Now(), job.source_session_id, job.created_by});
}

void InsertGap(sqlite3* db, const HistoryGap& gap)
{
    if(const auto previous = Find<HistoryGap>(db, gap.id))
    {
        if(!Equal(*previous, gap)) { throw std::runtime_error("history drop batch id conflicts with existing gap"); }
        return;
    }
    Insert(db, gap);
}

void MarkUnreferencedDeleting(sqlite3* db, const std::string& object_id, int64_t at)
{
    Execute(db, "UPDATE interaction_objects SET state=3,updated_at_ms=? WHERE id=? AND state<>4 "
        "AND NOT EXISTS(SELECT 1 FROM interaction_records WHERE wire_object_id=?) "
        "AND NOT EXISTS(SELECT 1 FROM interaction_payload_refs WHERE source_object_id=?) "
        "AND NOT EXISTS(SELECT 1 FROM interaction_export_jobs WHERE artifact_object_id=?)",
        {at, object_id, object_id, object_id, object_id});
}

bool FailRecord(sqlite3* db, const HistoryInteraction& record, const std::string& reason, const HistoryGap& gap)
{
    if(record.state == 3) { return true; }
    if(gap.session_id != record.session_id) { throw std::invalid_argument("failed record gap belongs to another session"); }
    Execute(db, "UPDATE interaction_records SET state=3,error_message=? WHERE id=? AND state IN (1,2)", {reason, record.id});
    if(sqlite3_changes(db) != 1) { return false; }
    Execute(db, "UPDATE interaction_sessions SET used_bytes=used_bytes-?,used_records=used_records-1 WHERE id=?",
        {record.bundle_size_bytes, record.session_id});
    Execute(db, "UPDATE interaction_objects SET state=5,failure_reason=?,updated_at_ms=? WHERE id=? AND state<>4",
        {reason, Now(), record.wire_object_id});
    InsertNotification(db, HistoryNotification{0,
        Scalar(db,"SELECT owner_user_id FROM interaction_sessions WHERE id=?",{record.session_id}),
        "history_degraded",3,nlohmann::json({{"session_id",record.session_id},{"project_id",record.project_id},
            {"reason","persist_failed"},{"record_id",record.id},{"at_ms",Now()}}).dump(),Now()});
    InsertGap(db, gap);
    return true;
}

std::vector<HistoryInteraction> Records(sqlite3* db, const HistoryRecordQuery& filter, int32_t limit)
{
    Limit(limit);
    if(filter.cursor_time.has_value() != filter.cursor_id.has_value())
    {
        throw std::invalid_argument("history cursor requires time and id");
    }
    std::string sql = "SELECT " + Columns<HistoryInteraction>("r") +
        " FROM interaction_records r JOIN interaction_objects o ON o.id=r.wire_object_id "
        "WHERE r.state=2 AND o.state=2 AND r.session_id=?";
    Params params{filter.session_id};
    const auto add = [&](const char* column, const char* operation, const auto& value) {
        if(value)
        {
            sql += " AND r." + std::string(column) + operation + "?";
            params.push_back(Param(*value));
        }
    };
    add("request_received_ms", ">=", filter.received_from_ms);
    add("request_received_ms", "<=", filter.received_to_ms);
    add("scope", "=", filter.scope);
    add("protocol_id", "=", filter.protocol_id);
    add("result", "=", filter.result);
    add("peer_ip", "=", filter.peer_ip);
    if(filter.cursor_time)
    {
        sql += " AND (r.request_received_ms<? OR (r.request_received_ms=? AND r.id<?))";
        params.push_back(*filter.cursor_time);
        params.push_back(*filter.cursor_time);
        params.push_back(*filter.cursor_id);
    }
    sql += " ORDER BY r.request_received_ms DESC,r.id DESC LIMIT ?";
    params.push_back(static_cast<int64_t>(limit));
    Statement query(db, sql, params);
    std::vector<HistoryInteraction> result;
    while(query.Next()) { result.push_back(ReadRow<HistoryInteraction>(query.get())); }
    return result;
}

HistoryCapacity Usage(sqlite3* db, std::optional<int64_t> user)
{
    HistoryCapacity usage;
    const std::string where = user ? " WHERE owner_user_id=? AND state=3" : "";
    const Params params = user ? Params{*user} : Params{};
    Statement rows(db, "SELECT state,coalesce(sum(used_bytes),0),count(*) FROM interaction_sessions" + where + " GROUP BY state", params);
    while(rows.Next())
    {
        const auto state = Column<int64_t>(rows.get(), 0);
        const auto bytes = Column<int64_t>(rows.get(), 1);
        if(state == 1) { usage.recording_bytes = bytes; }
        else if(state == 2) { usage.paused_bytes = bytes; }
        else { usage.sealed_bytes = bytes; }
        usage.session_count += Column<int64_t>(rows.get(), 2);
    }
    usage.total_bytes = usage.recording_bytes + usage.paused_bytes + usage.sealed_bytes;
    if(!user)
    {
        usage.pending_delete_bytes = Scalar(db, "SELECT coalesce(sum(coalesce(size_bytes,expected_size_bytes)),0) FROM interaction_objects WHERE state IN (3,5)");
        usage.artifact_bytes = Scalar(db, "SELECT coalesce(sum(coalesce(size_bytes,expected_size_bytes)),0) FROM interaction_objects WHERE object_kind=2 AND state IN (1,2)");
        usage.total_bytes += usage.pending_delete_bytes + usage.artifact_bytes;
    }
    return usage;
}

} // namespace

struct SqliteOrmHistoryDao::Impl
{
    explicit Impl(std::shared_ptr<SqliteOrmPool> value):pool(std::move(value))
    {
        if(!pool || pool->config().sync_schema)
        {
            throw std::invalid_argument("history DAO requires independent pool with sync_schema=false");
        }
    }
    SqliteOrmLeasePtr Acquire()
    {
        auto lease = pool->acquire();
        if(!lease.ok()) { throw std::runtime_error("history database pool unavailable"); }
        Execute(lease.val->nativeHandle(), "PRAGMA foreign_keys=ON");
        return std::move(lease.val);
    }
    template<class F> auto Read(F&& body)
    {
        auto lease = Acquire();
        return body(lease->nativeHandle());
    }
    template<class F> auto Write(F&& body)
    {
        const auto duration=transaction_latency.Measure();
        auto lease = Acquire();
        auto acquired = SqliteOrmWriteTransaction::Create(lease, pool->config().busy_timeout_ms);
        if(!acquired.ok()) { throw std::runtime_error("history write transaction unavailable"); }
        auto transaction = std::move(acquired.val);
        auto result = body(lease->nativeHandle());
        if constexpr(std::is_same_v<decltype(result), bool>)
        {
            if(!result) { return result; }
        }
        transaction->commit();
        return result;
    }
    std::shared_ptr<SqliteOrmPool> pool;
    kit_muduo::LatencyHistogram transaction_latency;
    std::atomic<uint64_t> evicted_records{0},evicted_bytes{0};
};

SqliteOrmHistoryDao::SqliteOrmHistoryDao(std::shared_ptr<SqliteOrmPool> pool)
    :impl_(std::make_unique<Impl>(std::move(pool))) { }
SqliteOrmHistoryDao::~SqliteOrmHistoryDao() = default;

HistoryStatistics SqliteOrmHistoryDao::GetStatistics()
{
    return impl_->Read([&](sqlite3* db) {
        HistoryStatistics result;
        result.pending_records=Scalar(db,"SELECT count(*) FROM interaction_records WHERE state=1");
        if(result.pending_records)
        { result.pending_oldest_age_ms=std::max<int64_t>(0,Now()-Scalar(db,"SELECT min(created_at_ms) FROM interaction_records WHERE state=1")); }
        auto groups=[db](const char* sql,std::map<int32_t,int64_t>& output) {
            Statement rows(db,sql,{});
            while(rows.Next()) { output[Column<int64_t>(rows.get(),0)]=Column<int64_t>(rows.get(),1); }
        };
        groups("SELECT state,count(*) FROM interaction_sessions GROUP BY state",result.sessions_by_state);
        groups("SELECT reason,count(*) FROM interaction_session_gaps GROUP BY reason",result.gaps_by_reason);
        groups("SELECT state,count(*) FROM interaction_export_jobs GROUP BY state",result.exports_by_state);
        Statement sessions(db,"SELECT id,used_bytes FROM interaction_sessions",{});
        while(sessions.Next()) { result.session_usage.push_back({Column<std::string>(sessions.get(),0),Column<int64_t>(sessions.get(),1)}); }
        result.evicted_records_total=impl_->evicted_records; result.evicted_bytes_total=impl_->evicted_bytes;
        result.sqlite_transactions=impl_->transaction_latency.Snapshot();
        return result;
    });
}

bool SqliteOrmHistoryDao::InsertSession(const HistorySession& session)
{
    return impl_->Write([&](sqlite3* db) {
        if(const auto existing = Find<HistorySession>(db, session.id)) { return Equal(*existing, session); }
        if(session.state != 1 || session.used_records != 0 || session.used_bytes != 0)
        { throw std::invalid_argument("new history session must be empty and recording"); }
        if(Scalar(db, "SELECT EXISTS(SELECT 1 FROM interaction_sessions WHERE project_id=? AND state IN (1,2))", {session.project_id})) { return false; }
        Insert(db, session);
        return true;
    });
}

std::optional<HistorySession> SqliteOrmHistoryDao::GetSessionById(const std::string& id)
{
    return impl_->Read([&](sqlite3* db) { return Find<HistorySession>(db, id); });
}

std::optional<HistorySession> SqliteOrmHistoryDao::GetActiveSessionByProject(int64_t project_id)
{
    return impl_->Read([&](sqlite3* db) -> std::optional<HistorySession> {
        auto rows = Select<HistorySession>(db, "WHERE project_id=? AND state IN (1,2)", {project_id});
        return rows.empty() ? std::nullopt : std::optional<HistorySession>{std::move(rows.front())};
    });
}

std::vector<HistorySession> SqliteOrmHistoryDao::ListSessions(const HistorySessionListQuery& query)
{
    Limit(query.limit, 100);
    if(query.before_started_at_ms.has_value() != query.before_id.has_value())
    { throw std::invalid_argument("session cursor requires time and id"); }
    return impl_->Read([&](sqlite3* db) {
        std::string where = "WHERE 1";
        Params params;
        const auto add = [&](const char* key, const auto& value) {
            if(value) { where += " AND " + std::string(key) + "=?"; params.push_back(Param(*value)); }
        };
        add("project_id", query.project_id); add("owner_user_id", query.owner_user_id); add("state", query.state);
        if(query.before_id)
        {
            where += " AND (started_at_ms<? OR (started_at_ms=? AND id<?))";
            params.insert(params.end(), {*query.before_started_at_ms, *query.before_started_at_ms, *query.before_id});
        }
        where += " ORDER BY started_at_ms DESC,id DESC LIMIT ?";
        params.push_back(static_cast<int64_t>(query.limit));
        return Select<HistorySession>(db, where, params);
    });
}

bool SqliteOrmHistoryDao::CommitSessionTransition(const SessionTransitionCommand& command)
{
    return impl_->Write([&](sqlite3* db) {
        const auto old = Find<HistorySession>(db, command.next.id);
        if(!old || old->state != command.expect_state) { return false; }
        const auto& next = command.next;
        const bool allowed = (old->state == 1 && (next.state == 2 || next.state == 3))
            || (old->state == 2 && (next.state == 1 || next.state == 3));
        if(!allowed || (next.state == 1 && HasActiveExport(db, next.id))) { return false; }
        if(Scalar(db, "SELECT EXISTS(SELECT 1 FROM interaction_records WHERE session_id=? AND state=1)", {next.id})) { return false; }
        if(next.project_id != old->project_id || next.owner_user_id != old->owner_user_id
           || command.audit.session_id != next.id || command.notification.target_user_id != old->owner_user_id)
        { throw std::invalid_argument("history transition identity mismatch"); }
        Execute(db, "UPDATE interaction_sessions SET state=?,sealed_at_ms=?,sealed_by_user_id=?,last_activity_ms=? WHERE id=? AND state=?",
            {next.state, Param(next.sealed_at_ms), Param(next.sealed_by_user_id), next.last_activity_ms, next.id, static_cast<int64_t>(command.expect_state)});
        if(next.state == 1 || next.state == 3)
        {
            Execute(db, "UPDATE interaction_session_gaps SET to_ms=max(from_ms,?) WHERE session_id=? AND to_ms IS NULL",
                {command.audit.created_at_ms, next.id});
        }
        if(command.opened_gap)
        {
            if(command.opened_gap->session_id != next.id) { throw std::invalid_argument("transition gap belongs to another session"); }
            InsertGap(db, *command.opened_gap);
        }
        Insert(db, command.audit);
        InsertNotification(db, command.notification);
        return true;
    });
}

bool SqliteOrmHistoryDao::ExtendGapBoundary(const std::string& session_id, const std::string& gap_id, int64_t actual)
{
    return impl_->Write([&](sqlite3* db) {
        Execute(db, "UPDATE interaction_session_gaps SET to_ms=max(to_ms,?) WHERE id=? AND session_id=? AND to_ms IS NOT NULL",
            {actual, gap_id, session_id});
        return sqlite3_changes(db) == 1;
    });
}

bool SqliteOrmHistoryDao::BeginPending(const PendingWriteCommand& command)
{
    return impl_->Write([&](sqlite3* db) {
        const auto& record = command.record;
        const auto& object = command.object;
        if(record.state != 1 || object.state != 1 || object.object_kind != 1
           || object.id != record.wire_object_id || object.expected_size_bytes != record.bundle_size_bytes)
        { throw std::invalid_argument("pending object and record layout mismatch"); }
        if(auto old = Find<HistoryInteraction>(db, record.id))
        {
            auto previous = Find<HistoryObject>(db, object.id);
            if(!previous || old->state == 3) { return false; }
            old->state = record.state; old->persisted_at_ms = record.persisted_at_ms;
            previous->state = object.state; previous->size_bytes = object.size_bytes;
            previous->sha256 = object.sha256; previous->updated_at_ms = object.updated_at_ms;
            if(!Equal(*old, record) || !Equal(*previous, object)) { return false; }
            auto stored = Select<HistoryPayloadRef>(db, "WHERE record_id=? ORDER BY id", {record.id});
            auto supplied = command.refs;
            std::sort(supplied.begin(), supplied.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
            if(stored.size() != supplied.size()) { return false; }
            for(size_t i = 0; i < stored.size(); ++i) { if(!Equal(stored[i], supplied[i])) { return false; } }
            return true;
        }
        const auto session = Find<HistorySession>(db, record.session_id);
        if(!session || session->state != 1 || session->project_id != record.project_id
           || record.bundle_size_bytes < 0 || record.bundle_size_bytes > session->quota_bytes - session->used_bytes
           || session->used_records >= session->quota_records || HasActiveExport(db, record.session_id)) { return false; }
        Insert(db, object);
        Insert(db, record);
        for(const auto& ref : command.refs)
        {
            if(ref.record_id != record.id || ref.source_object_id != object.id)
            { throw std::invalid_argument("payload references a different record or object"); }
            Insert(db, ref);
        }
        Execute(db, "UPDATE interaction_sessions SET used_bytes=used_bytes+?,used_records=used_records+1,last_activity_ms=max(last_activity_ms,?) WHERE id=?",
            {record.bundle_size_bytes, record.request_received_ms, record.session_id});
        return true;
    });
}

bool SqliteOrmHistoryDao::MarkReady(const std::string& id, int64_t size, const std::string& sha, int64_t at)
{
    return impl_->Write([&](sqlite3* db) {
        const auto record = Find<HistoryInteraction>(db, id);
        if(!record || record->state == 3) { return false; }
        const auto object = Find<HistoryObject>(db, record->wire_object_id);
        if(!object || object->expected_size_bytes != size || object->expected_sha256 != sha
           || (object->state != 1 && object->state != 2)) { return false; }
        if(record->state == 2) { return object->state == 2; }
        Execute(db, "UPDATE interaction_objects SET state=2,size_bytes=?,sha256=?,updated_at_ms=? WHERE id=?",
            {size, sha, at, object->id});
        Execute(db, "UPDATE interaction_records SET state=2,persisted_at_ms=? WHERE id=? AND state=1", {at, id});
        const bool changed=sqlite3_changes(db)==1;
        // 阈值通知在首次 ready 转换提交，重试 ready 不重复发送。
        const auto session=Find<HistorySession>(db,record->session_id);
        const int64_t threshold=(session->quota_bytes/5)*4 + ((session->quota_bytes%5)*4+4)/5;
        if(session->used_bytes>=threshold && session->used_bytes-record->bundle_size_bytes<threshold)
        {
            InsertNotification(db,HistoryNotification{0,session->owner_user_id,"session_quota_warning",2,
                nlohmann::json({{"session_id",session->id},{"project_id",session->project_id},{"at_ms",at}}).dump(),at});
        }
        return changed;
    });
}

bool SqliteOrmHistoryDao::MarkFailed(const std::string& id, const std::string& reason, const HistoryGap& gap)
{
    return impl_->Write([&](sqlite3* db) {
        const auto record = Find<HistoryInteraction>(db, id);
        return record && FailRecord(db, *record, reason, gap);
    });
}

std::vector<HistoryInteraction> SqliteOrmHistoryDao::ListOldestForEviction(const std::string& id, int32_t offset, int32_t limit)
{
    Limit(limit);
    if(offset < 0) { throw std::invalid_argument("negative eviction offset"); }
    return impl_->Read([&](sqlite3* db) {
        return Select<HistoryInteraction>(db, "WHERE session_id=? AND state=2 ORDER BY request_received_ms,id LIMIT ? OFFSET ?",
            {id, static_cast<int64_t>(limit), static_cast<int64_t>(offset)});
    });
}

bool SqliteOrmHistoryDao::EvictRecords(const std::string& id, const std::vector<std::string>& ids)
{
    uint64_t removed_records=0,removed_bytes=0;
    const bool committed=impl_->Write([&](sqlite3* db) {
        const auto session = Find<HistorySession>(db, id);
        if(!session || session->state != 1 || HasActiveExport(db, id)) { return false; }
        std::set<std::string> unique(ids.begin(), ids.end());
        int64_t bytes = 0;
        std::vector<HistoryInteraction> records;
        for(const auto& record_id : unique)
        {
            const auto record = Find<HistoryInteraction>(db, record_id);
            if(!record || record->session_id != id || record->state != 2) { return false; }
            if(record->bundle_size_bytes > std::numeric_limits<int64_t>::max() - bytes)
            { throw std::overflow_error("history eviction size overflow"); }
            bytes += record->bundle_size_bytes;
            records.push_back(*record);
        }
        for(const auto& record : records)
        {
            Execute(db, "DELETE FROM interaction_records WHERE id=?", {record.id});
            MarkUnreferencedDeleting(db, record.wire_object_id, Now());
        }
        Execute(db, "UPDATE interaction_sessions SET used_bytes=used_bytes-?,used_records=used_records-?,"
            "evicted_bytes=evicted_bytes+?,evicted_records=evicted_records+? WHERE id=?",
            {bytes, static_cast<int64_t>(records.size()), bytes, static_cast<int64_t>(records.size()), id});
        if(session->evicted_records == 0 && !records.empty())
        {
            Execute(db, "INSERT INTO interaction_notification_events(target_user_id,kind,severity,payload_json,created_at_ms) "
                "VALUES(?,'session_eviction_started',2,json_object('session_id',?,'project_id',?),?)",
                {session->owner_user_id, id, session->project_id, Now()});
        }
        removed_records=records.size(); removed_bytes=bytes;
        return true;
    });
    if(committed) { impl_->evicted_records+=removed_records; impl_->evicted_bytes+=removed_bytes; }
    return committed;
}

std::vector<HistoryInteraction> SqliteOrmHistoryDao::QueryRecords(const HistoryRecordQuery& query, int32_t limit)
{ return impl_->Read([&](sqlite3* db) { return Records(db, query, limit); }); }

std::optional<HistoryInteraction> SqliteOrmHistoryDao::GetRecordById(const std::string& id)
{
    return impl_->Read([&](sqlite3* db) -> std::optional<HistoryInteraction> {
        auto record = Find<HistoryInteraction>(db, id);
        if(!record || record->state != 2) { return std::nullopt; }
        const auto object = Find<HistoryObject>(db, record->wire_object_id);
        return object && object->state == 2 ? record : std::nullopt;
    });
}
std::optional<HistoryInteraction> SqliteOrmHistoryDao::GetRecordByObjectId(const std::string& id)
{
    return impl_->Read([&](sqlite3* db) -> std::optional<HistoryInteraction> {
        auto rows = Select<HistoryInteraction>(db, "WHERE wire_object_id=?", {id});
        return rows.empty() ? std::nullopt : std::optional<HistoryInteraction>{std::move(rows.front())};
    });
}
std::vector<HistoryPayloadRef> SqliteOrmHistoryDao::ListPayloadRefs(const std::string& id)
{ return impl_->Read([&](sqlite3* db) { return Select<HistoryPayloadRef>(db, "WHERE record_id=? ORDER BY side,part_index,id", {id}); }); }
std::optional<HistoryPayloadRef> SqliteOrmHistoryDao::GetPayloadRefById(const std::string& id)
{ return impl_->Read([&](sqlite3* db) { return Find<HistoryPayloadRef>(db, id); }); }
std::vector<HistoryGap> SqliteOrmHistoryDao::ListGaps(const std::string& id)
{ return impl_->Read([&](sqlite3* db) { return Select<HistoryGap>(db, "WHERE session_id=? ORDER BY from_ms,id", {id}); }); }
void SqliteOrmHistoryDao::RecordDrop(const HistoryGap& gap)
{
    if(!gap.to_ms) { throw std::invalid_argument("drop batches must be closed gaps"); }
    impl_->Write([&](sqlite3* db) {
        const bool exists=Find<HistoryGap>(db,gap.id).has_value();
        InsertGap(db,gap);
        if(!exists)
        {
            const auto session=Find<HistorySession>(db,gap.session_id);
            InsertNotification(db,HistoryNotification{0,session->owner_user_id,"history_degraded",2,
                nlohmann::json({{"session_id",gap.session_id},{"project_id",session->project_id},
                    {"dropped_records",gap.dropped_records},{"dropped_bytes",gap.dropped_bytes},{"reason",gap.reason},
                    {"at_ms",gap.to_ms.value_or(gap.from_ms)}}).dump(),gap.to_ms.value_or(gap.from_ms)});
        }
        return true;
    });
}
std::vector<HistoryNotification> SqliteOrmHistoryDao::QueryNotifications(int64_t user, int64_t after, int32_t limit)
{
    Limit(limit, 100);
    return impl_->Read([&](sqlite3* db) { return Select<HistoryNotification>(db, "WHERE target_user_id=? AND id>? ORDER BY id LIMIT ?", {user, after, static_cast<int64_t>(limit)}); });
}
HistoryCapacity SqliteOrmHistoryDao::GetGlobalUsage()
{ return impl_->Read([](sqlite3* db) { return Usage(db, std::nullopt); }); }
HistoryCapacity SqliteOrmHistoryDao::GetUserSealedUsage(int64_t user)
{ return impl_->Read([&](sqlite3* db) { return Usage(db, user); }); }

HistoryExportJob SqliteOrmHistoryDao::InsertExportJob(const ExportCreateCommand& command)
{
    return impl_->Write([&](sqlite3* db) {
        auto job = command.job;
        if(!job.session_id || job.state != 1 || command.max_logical_bytes <= 0
           || command.max_records <= 0 || command.max_records > 50000 || command.max_explicit_records <= 0
           || command.max_explicit_records > 1000)
        { throw std::invalid_argument("invalid export job configuration"); }
        const auto session = Find<HistorySession>(db, *job.session_id);
        if(!session || (session->state != 2 && session->state != 3) || job.source_session_id != session->id
           || job.project_id != session->project_id
           || Scalar(db, "SELECT EXISTS(SELECT 1 FROM interaction_records WHERE session_id=? AND state=1)", {session->id}))
        { throw std::runtime_error("export source session is not stable"); }
        if(Find<HistoryExportJob>(db, job.id)) { throw std::invalid_argument("export job id already exists"); }
        std::vector<HistoryInteraction> records;
        if(job.selection_mode == 1)
        {
            if(command.filter) { throw std::invalid_argument("export selection modes are exclusive"); }
            std::set<std::string> unique(command.record_ids.begin(), command.record_ids.end());
            if(unique.size() > static_cast<size_t>(command.max_explicit_records)) { throw std::invalid_argument("too many explicit export records"); }
            for(const auto& id : unique)
            {
                auto record = Find<HistoryInteraction>(db, id);
                if(!record || record->state != 2 || record->session_id != session->id)
                { throw std::invalid_argument("export record does not belong to ready source session"); }
                const auto object = Find<HistoryObject>(db, record->wire_object_id);
                if(!object || object->state != 2) { throw std::runtime_error("export source object is not ready"); }
                records.push_back(std::move(*record));
            }
        }
        else if(job.selection_mode == 2)
        {
            if(!command.filter || !command.record_ids.empty()) { throw std::invalid_argument("export selection modes are exclusive"); }
            auto filter = *command.filter;
            filter.session_id = session->id;
            filter.cursor_id.reset(); filter.cursor_time.reset();
            records = Records(db, filter, command.max_records + 1);
        }
        else { throw std::invalid_argument("unknown export selection mode"); }
        if(records.empty() || records.size() > static_cast<size_t>(command.max_records))
        { throw std::invalid_argument("export record count is empty or exceeds limit"); }
        std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
            return std::tie(a.request_received_ms, a.id) > std::tie(b.request_received_ms, b.id);
        });
        job.logical_size_bytes = 0;
        job.record_count = static_cast<int64_t>(records.size());
        for(const auto& record : records)
        {
            if(record.bundle_size_bytes > command.max_logical_bytes - job.logical_size_bytes)
            { throw std::invalid_argument("export logical byte limit exceeded"); }
            job.logical_size_bytes += record.bundle_size_bytes;
        }
        // 状态/gap 与 record IDs 在同一快照事务冻结，后续 seal 不改变恢复重建的内容。
        nlohmann::json snapshot = {{"session",{{"session_id",session->id},{"project_id",session->project_id},
            {"state",session->state==2 ? "paused" : "sealed"},{"started_at_ms",session->started_at_ms},
            {"sealed_at_ms",session->sealed_at_ms ? nlohmann::json(*session->sealed_at_ms) : nlohmann::json(nullptr)},
            {"evicted_records",session->evicted_records},{"evicted_bytes",session->evicted_bytes}}},
            {"gaps",nlohmann::json::array()}};
        for(const auto& gap:Select<HistoryGap>(db,"WHERE session_id=? ORDER BY from_ms,id",{session->id}))
        {
            const char* reason=gap.reason==1 ? "manual_pause" : gap.reason==2 ? "queue_full" :
                gap.reason==3 ? "persist_failed" : gap.reason==4 ? "capacity_auto_pause" : "shutdown_drop";
            snapshot["gaps"].push_back({{"reason",reason},{"from_ms",gap.from_ms},
                {"to_ms",gap.to_ms ? nlohmann::json(*gap.to_ms) : nlohmann::json(nullptr)},
                {"dropped_records",gap.dropped_records},{"dropped_bytes",gap.dropped_bytes}});
        }
        job.archive_snapshot_json=snapshot.dump();
        Insert(db, job);
        for(size_t index = 0; index < records.size(); ++index)
        { Insert(db, HistoryExportJobRecord{job.id, records[index].id, static_cast<int64_t>(index)}); }
        return job;
    });
}

std::optional<HistoryExportJob> SqliteOrmHistoryDao::ClaimNextExportJob(int64_t at)
{
    return impl_->Write([&](sqlite3* db) -> std::optional<HistoryExportJob> {
        auto rows = Select<HistoryExportJob>(db, "WHERE state=1 ORDER BY created_at_ms,id LIMIT 1");
        if(rows.empty()) { return std::nullopt; }
        auto job = std::move(rows.front());
        Execute(db, "UPDATE interaction_export_jobs SET state=2,started_at_ms=? WHERE id=? AND state=1", {at, job.id});
        job.state = 2; job.started_at_ms = at;
        return job;
    });
}
std::vector<std::string> SqliteOrmHistoryDao::ListExportJobRecords(const std::string& id, int32_t offset, int32_t limit)
{
    Limit(limit);
    if(offset < 0) { throw std::invalid_argument("negative export snapshot offset"); }
    return impl_->Read([&](sqlite3* db) {
        const auto rows = Select<HistoryExportJobRecord>(db, "WHERE job_id=? ORDER BY ordinal LIMIT ? OFFSET ?", {id, static_cast<int64_t>(limit), static_cast<int64_t>(offset)});
        std::vector<std::string> ids;
        for(const auto& row : rows) { ids.push_back(row.record_id); }
        return ids;
    });
}
std::vector<HistoryExportJob> SqliteOrmHistoryDao::ListExportJobs(const HistoryExportListQuery& query)
{
    Limit(query.limit, 100);
    return impl_->Read([&](sqlite3* db) {
        return Select<HistoryExportJob>(db, query.created_by ? "WHERE created_by=? ORDER BY created_at_ms DESC,id DESC LIMIT ?" : "ORDER BY created_at_ms DESC,id DESC LIMIT ?",
            query.created_by ? Params{*query.created_by, static_cast<int64_t>(query.limit)} : Params{static_cast<int64_t>(query.limit)});
    });
}
std::optional<HistoryExportJob> SqliteOrmHistoryDao::GetExportJobById(const std::string& id)
{ return impl_->Read([&](sqlite3* db) { return Find<HistoryExportJob>(db, id); }); }
std::optional<HistoryObject> SqliteOrmHistoryDao::GetObjectById(const std::string& id)
{ return impl_->Read([&](sqlite3* db) { return Find<HistoryObject>(db, id); }); }

std::optional<HistoryObject> SqliteOrmHistoryDao::GetArtifactByJob(const std::string& id)
{
    return impl_->Read([&](sqlite3* db) -> std::optional<HistoryObject> {
        auto rows = Select<HistoryObject>(db, "WHERE export_job_id=? ORDER BY created_at_ms DESC,id DESC LIMIT 1", {id});
        return rows.empty() ? std::nullopt : std::optional<HistoryObject>{rows.front()};
    });
}

bool SqliteOrmHistoryDao::InsertArtifactPending(const HistoryObject& object)
{
    return impl_->Write([&](sqlite3* db) {
        if(object.state != 1 || object.object_kind != 2 || !object.export_job_id)
        { throw std::invalid_argument("invalid pending export artifact"); }
        const auto job = Find<HistoryExportJob>(db, *object.export_job_id);
        if(!job || job->state != 2) { return false; }
        if(auto old = Find<HistoryObject>(db, object.id))
        {
            if(old->state != 1 && old->state != 2) { return false; }
            old->state = object.state; old->size_bytes = object.size_bytes; old->sha256 = object.sha256;
            old->updated_at_ms = object.updated_at_ms;
            return Equal(*old, object);
        }
        Insert(db, object);
        return true;
    });
}

bool SqliteOrmHistoryDao::MarkArtifactReady(const std::string& id, int64_t size, const std::string& sha, int64_t at)
{
    return impl_->Write([&](sqlite3* db) {
        const auto object = Find<HistoryObject>(db, id);
        if(!object || object->object_kind != 2 || object->expected_size_bytes != size
           || object->expected_sha256 != sha || (object->state != 1 && object->state != 2)) { return false; }
        Execute(db, "UPDATE interaction_objects SET state=2,size_bytes=?,sha256=?,updated_at_ms=? WHERE id=?", {size, sha, at, id});
        return true;
    });
}

bool SqliteOrmHistoryDao::CompleteExportJob(const std::string& id, const std::string& artifact_id, int64_t expires)
{
    return impl_->Write([&](sqlite3* db) {
        const auto job = Find<HistoryExportJob>(db, id);
        const auto object = Find<HistoryObject>(db, artifact_id);
        if(!job || !object || object->object_kind != 2 || object->state != 2 || object->export_job_id != id) { return false; }
        if(job->state == 3) { return job->artifact_object_id == artifact_id; }
        if(job->state != 2) { return false; }
        Execute(db, "UPDATE interaction_export_jobs SET state=3,artifact_object_id=?,completed_at_ms=?,expires_at_ms=?,error_message='' WHERE id=?",
            {artifact_id, Now(), expires, id});
        Execute(db, "DELETE FROM interaction_export_job_records WHERE job_id=?", {id});
        ExportNotification(db, *job, "export_completed", 1);
        return true;
    });
}

bool SqliteOrmHistoryDao::FailExportJob(const std::string& id, const std::string& reason)
{
    return impl_->Write([&](sqlite3* db) {
        const auto job = Find<HistoryExportJob>(db, id);
        if(!job) { return false; }
        if(job->state == 4) { return true; }
        if(job->state != 1 && job->state != 2) { return false; }
        Execute(db, "UPDATE interaction_export_jobs SET state=4,error_message=?,completed_at_ms=? WHERE id=?", {reason, Now(), id});
        Execute(db, "DELETE FROM interaction_export_job_records WHERE job_id=?", {id});
        Execute(db, "UPDATE interaction_objects SET state=3,updated_at_ms=? WHERE export_job_id=? AND state<>4", {Now(), id});
        ExportNotification(db, *job, "export_failed", 3);
        return true;
    });
}

bool SqliteOrmHistoryDao::DeleteArtifact(const std::string& id)
{
    return impl_->Write([&](sqlite3* db) {
        const auto job = Find<HistoryExportJob>(db, id);
        if(!job) { return false; }
        if(job->state == 5) { return true; }
        if(job->state != 3) { return false; }
        Execute(db, "UPDATE interaction_export_jobs SET state=5,artifact_object_id=NULL WHERE id=?", {id});
        if(job->artifact_object_id) { MarkUnreferencedDeleting(db, *job->artifact_object_id, Now()); }
        return true;
    });
}

std::vector<HistoryExportJob> SqliteOrmHistoryDao::ListExpiredExportJobs(int64_t now, int32_t limit)
{
    Limit(limit);
    return impl_->Read([&](sqlite3* db) { return Select<HistoryExportJob>(db, "WHERE state=3 AND expires_at_ms<=? ORDER BY expires_at_ms,id LIMIT ?", {now, static_cast<int64_t>(limit)}); });
}

bool SqliteOrmHistoryDao::DeleteSession(const std::string& id, const std::optional<HistorySessionAudit>& audit)
{
    return impl_->Write([&](sqlite3* db) {
        const auto session = Find<HistorySession>(db, id);
        if(!session) { return true; }
        if(session->state == 1 || HasActiveExport(db, id)
           || Scalar(db, "SELECT EXISTS(SELECT 1 FROM interaction_records WHERE session_id=? AND state=1)", {id})) { return false; }
        const auto records = Select<HistoryInteraction>(db, "WHERE session_id=?", {id});
        Execute(db, "DELETE FROM interaction_export_job_records WHERE job_id IN (SELECT id FROM interaction_export_jobs WHERE session_id=? AND state NOT IN (1,2))", {id});
        Execute(db, "DELETE FROM interaction_records WHERE session_id=?", {id});
        for(const auto& record : records) { MarkUnreferencedDeleting(db, record.wire_object_id, Now()); }
        const auto deletion=audit.value_or(HistorySessionAudit{kit_muduo::GenerateUuidV7(),id,11,std::nullopt,"sealed quota eviction",Now()});
        if(deletion.session_id!=id) { throw std::invalid_argument("deletion audit session mismatch"); }
        auto payload=nlohmann::json({{"session_id",id},{"project_id",session->project_id},{"at_ms",deletion.created_at_ms}});
        payload["operator_user_id"]=deletion.actor_user_id ? nlohmann::json(*deletion.actor_user_id) : nlohmann::json(nullptr);
        InsertNotification(db,HistoryNotification{0,session->owner_user_id,
            deletion.action==11 ? "session_evicted" : "session_deleted",2,payload.dump(),deletion.created_at_ms});
        Insert(db,deletion);
        Execute(db, "DELETE FROM interaction_sessions WHERE id=?", {id});
        return true;
    });
}

std::vector<HistoryObject> SqliteOrmHistoryDao::ScanPendingObjects(int64_t before, const std::string& after, int32_t limit)
{
    Limit(limit);
    return impl_->Read([&](sqlite3* db) { return Select<HistoryObject>(db, "WHERE state=1 AND updated_at_ms<? AND id>? ORDER BY id LIMIT ?", {before, after, static_cast<int64_t>(limit)}); });
}
std::vector<HistoryObject> SqliteOrmHistoryDao::ScanReadyObjects(const std::string& after, int32_t limit)
{
    Limit(limit);
    return impl_->Read([&](sqlite3* db) { return Select<HistoryObject>(db, "WHERE state=2 AND id>? ORDER BY id LIMIT ?", {after, static_cast<int64_t>(limit)}); });
}
std::vector<HistoryObject> SqliteOrmHistoryDao::ScanDeletingObjects(const std::string& after, int32_t limit)
{
    Limit(limit);
    return impl_->Write([&](sqlite3* db) {
        // failed 诊断行由 gap 留证，不无限堆积；每次只回收本批对象对应的行。
        const auto failed = Select<HistoryObject>(db, "WHERE state=5 AND id>? AND NOT EXISTS(SELECT 1 FROM interaction_records r "
            "JOIN interaction_export_job_records j ON j.record_id=r.id WHERE r.wire_object_id=interaction_objects.id) "
            "ORDER BY id LIMIT ?", {after, static_cast<int64_t>(limit)});
        for(const auto& object : failed)
        {
            Execute(db, "DELETE FROM interaction_records WHERE wire_object_id=? AND state=3", {object.id});
            MarkUnreferencedDeleting(db, object.id, Now());
        }
        return Select<HistoryObject>(db, "WHERE state=3 AND id>? ORDER BY id LIMIT ?", {after, static_cast<int64_t>(limit)});
    });
}

bool SqliteOrmHistoryDao::MarkObjectDeleted(const std::string& id, int64_t at)
{
    return impl_->Write([&](sqlite3* db) {
        const auto object = Find<HistoryObject>(db, id);
        if(!object) { return false; }
        if(object->state == 4) { return true; }
        if(object->state != 3) { return false; }
        Execute(db, "UPDATE interaction_objects SET state=4,updated_at_ms=? WHERE id=? AND state=3", {at, id});
        return sqlite3_changes(db) == 1;
    });
}

bool SqliteOrmHistoryDao::MarkObjectFailed(const std::string& id, const std::string& reason, int64_t at)
{
    return impl_->Write([&](sqlite3* db) {
        const auto object = Find<HistoryObject>(db, id);
        if(!object) { return false; }
        if(object->state == 5) { return true; }
        if(object->state != 1 && object->state != 2) { return false; }
        const auto records = Select<HistoryInteraction>(db, "WHERE wire_object_id=? AND state IN (1,2)", {id});
        for(const auto& record : records)
        {
            FailRecord(db, record, reason, HistoryGap{record.id, record.session_id, 3,
                record.request_received_ms, std::max(at, record.request_received_ms), 1, record.bundle_size_bytes});
        }
        if(object->export_job_id)
        {
            const auto job = Find<HistoryExportJob>(db, *object->export_job_id);
            if(job && job->state != 4 && job->state != 5)
            {
                Execute(db, "UPDATE interaction_export_jobs SET state=4,artifact_object_id=NULL,error_message=?,completed_at_ms=? WHERE id=?", {reason, at, job->id});
                Execute(db, "DELETE FROM interaction_export_job_records WHERE job_id=?", {job->id});
                ExportNotification(db, *job, "export_failed", 3);
            }
        }
        Execute(db, "UPDATE interaction_objects SET state=5,failure_reason=?,updated_at_ms=? WHERE id=?", {reason, at, id});
        return true;
    });
}

int32_t SqliteOrmHistoryDao::RecoverInterruptedExports(int64_t)
{
    return impl_->Write([&](sqlite3* db) {
        Execute(db, "UPDATE interaction_export_jobs SET state=1,started_at_ms=NULL,retry_count=retry_count+1 WHERE state=2");
        return sqlite3_changes(db);
    });
}

int32_t SqliteOrmHistoryDao::SealInterruptedSessions(int64_t at)
{
    return impl_->Write([&](sqlite3* db) {
        const auto sessions = Select<HistorySession>(db, "WHERE state IN (1,2)");
        for(const auto& session : sessions)
        {
            if(Scalar(db, "SELECT EXISTS(SELECT 1 FROM interaction_records WHERE session_id=? AND state=1)", {session.id}))
            { throw std::runtime_error("cannot seal interrupted session before pending recovery"); }
            Execute(db, "UPDATE interaction_sessions SET state=3,sealed_at_ms=?,sealed_by_user_id=NULL WHERE id=?", {at, session.id});
            Execute(db, "UPDATE interaction_session_gaps SET to_ms=max(from_ms,?) WHERE session_id=? AND to_ms IS NULL", {at, session.id});
            Insert(db, HistorySessionAudit{kit_muduo::GenerateUuidV7(), session.id, 9, std::nullopt, "recovered after interrupted process; crash window count unknown", at});
            Execute(db, "INSERT INTO interaction_notification_events(target_user_id,kind,severity,payload_json,created_at_ms) "
                "VALUES(?,'history_degraded',2,json_object('session_id',?,'project_id',?,'reason','crash_window','dropped_records',NULL),?)",
                {session.owner_user_id, session.id, session.project_id, at});
        }
        return static_cast<int32_t>(sessions.size());
    });
}

void SqliteOrmHistoryDao::Checkpoint()
{
    auto lease=impl_->Acquire();
    const int result=sqlite3_wal_checkpoint_v2(lease->nativeHandle(),nullptr,SQLITE_CHECKPOINT_TRUNCATE,nullptr,nullptr);
    if(result!=SQLITE_OK) { throw history_sql::Error(lease->nativeHandle()); }
}

void SqliteOrmHistoryDao::Migrate()
{
    std::string error;
    if(!ApplyHistoryMigrations(impl_->pool->config().path, error)) { throw std::runtime_error(error); }
}

} // namespace kit_dao
