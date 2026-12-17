/**
 * @file test_history_dao.cpp
 * @brief 历史数据库迁移与独立连接契约测试
 * @author Kewin Li
 */
#include "base/sha256.h"
#include "base/util.h"
#include "dao/history/history_migration.h"
#include "dao/history/sqlite_history_dao.h"
#include "dao/sqlite_orm_pool.h"

#include "gtest/gtest.h"

#include <sqlite3.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <unistd.h>

namespace {

class HistoryDao: public ::testing::Test
{
protected:
    void SetUp() override
    {
        char pattern[] = "/tmp/kit-history-dao-XXXXXX";
        const auto* created = ::mkdtemp(pattern);
        ASSERT_NE(created, nullptr);
        root_ = created;
        path_ = (root_ / "history.sqlite").string();
    }
    void TearDown() override
    {
        std::error_code ignored;
        if(!root_.empty()) { std::filesystem::remove_all(root_, ignored); }
    }
    std::unique_ptr<sqlite3, int(*)(sqlite3*)> Open()
    {
        sqlite3* db = nullptr;
        const auto result = sqlite3_open(path_.c_str(), &db);
        std::unique_ptr<sqlite3, int(*)(sqlite3*)> owner(db, sqlite3_close);
        if(result != SQLITE_OK) { throw std::runtime_error("cannot open test history database"); }
        return owner;
    }
    void Execute(const char* sql)
    {
        auto db = Open();
        if(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            throw std::runtime_error(sqlite3_errmsg(db.get()));
        }
    }
    std::string Scalar(const char* sql)
    {
        auto db = Open();
        std::string out;
        const int result = sqlite3_exec(db.get(), sql, [](void* context, int count, char** values, char**) {
            if(count > 0 && values[0]) { *static_cast<std::string*>(context) = values[0]; }
            return 0;
        }, &out, nullptr);
        if(result != SQLITE_OK) { throw std::runtime_error(sqlite3_errmsg(db.get())); }
        return out;
    }
    std::string FileDigest()
    {
        std::ifstream input(path_, std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        return kit_muduo::Sha256Stream::HexOf(bytes.data(), bytes.size());
    }
    std::filesystem::path root_;
    std::string path_;
};

class HistoryTransactions: public HistoryDao
{
protected:
    void SetUp() override
    {
        HistoryDao::SetUp();
        std::string error;
        ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
        kit_dao::SqliteOrmPoolConfig config;
        config.path = path_;
        config.pool_capacity = 4;
        config.sync_schema = false;
        pool_ = std::make_shared<kit_dao::SqliteOrmPool>(config);
        dao_ = std::make_unique<kit_dao::SqliteOrmHistoryDao>(pool_);
        session_.id = kit_muduo::GenerateUuidV7();
        session_.project_id = 12;
        session_.owner_user_id = 7;
        session_.state = 1;
        session_.quota_bytes = 100;
        session_.quota_records = 10;
        session_.started_at_ms = session_.last_activity_ms = 100;
        ASSERT_TRUE(dao_->InsertSession(session_));
    }
    void TearDown() override
    {
        dao_.reset(); pool_.reset();
        HistoryDao::TearDown();
    }
    kit_dao::PendingWriteCommand Pending(int64_t bytes = 10, int64_t time = 100)
    {
        kit_dao::PendingWriteCommand command;
        auto& object = command.object;
        object.id = kit_muduo::GenerateUuidV7();
        object.object_kind = 1;
        object.storage_location_id = "local_raw_v1";
        object.object_key = "sessions/" + session_.id + "/" + object.id + ".wire";
        object.expected_size_bytes = bytes;
        object.expected_sha256 = std::string(64, 'a');
        object.state = 1;
        object.created_at_ms = object.updated_at_ms = 100;
        auto& record = command.record;
        record.id = kit_muduo::GenerateUuidV7();
        record.session_id = session_.id;
        record.project_id = session_.project_id;
        record.protocol_id = 34;
        record.scope = 1;
        record.protocol_type = 1;
        record.state = 1;
        record.request_received_ms = time;
        record.wire_object_id = object.id;
        record.request_length = record.response_offset = record.bundle_size_bytes = bytes;
        record.created_at_ms = 100;
        kit_dao::HistoryPayloadRef ref;
        ref.id = kit_muduo::GenerateUuidV7();
        ref.record_id = record.id;
        ref.source_object_id = object.id;
        ref.side = 1; ref.ref_kind = 1; ref.parse_state = 2;
        ref.ranges_json = "[{\"offset\":0,\"length\":" + std::to_string(bytes) + "}]";
        ref.size_bytes = bytes;
        command.refs.push_back(std::move(ref));
        return command;
    }
    kit_dao::PendingWriteCommand Ready(int64_t bytes = 10, int64_t time = 100)
    {
        auto command = Pending(bytes, time);
        if(!dao_->BeginPending(command) || !dao_->MarkReady(command.record.id, bytes, command.object.expected_sha256, 110))
        { throw std::runtime_error("cannot prepare ready history record"); }
        return command;
    }
    kit_dao::SessionTransitionCommand Transition(int64_t next)
    {
        kit_dao::SessionTransitionCommand command;
        command.next = *dao_->GetSessionById(session_.id);
        command.expect_state = static_cast<int32_t>(command.next.state);
        command.next.state = next;
        command.next.last_activity_ms = 200;
        if(next == 3) { command.next.sealed_at_ms = 200; }
        command.audit = {kit_muduo::GenerateUuidV7(), session_.id, next == 1 ? 2 : next == 2 ? 1 : 3,
            int64_t{7}, "test transition", 200};
        command.notification = {0, 7, "session_state", 1, "{}", 200};
        if(next == 2)
        { command.opened_gap = kit_dao::HistoryGap{kit_muduo::GenerateUuidV7(), session_.id, 1, 200, std::nullopt, 0, 0}; }
        return command;
    }
    kit_dao::ExportCreateCommand Export(std::vector<std::string> ids)
    {
        kit_dao::ExportCreateCommand command;
        auto& job = command.job;
        job.id = kit_muduo::GenerateUuidV7();
        job.session_id = job.source_session_id = session_.id;
        job.project_id = 12; job.created_by = 7;
        job.state = job.selection_mode = 1;
        job.created_at_ms = 210;
        command.record_ids = std::move(ids);
        return command;
    }
    kit_dao::HistoryObject Artifact(const std::string& job_id)
    {
        kit_dao::HistoryObject object;
        object.id = kit_muduo::GenerateUuidV7();
        object.object_kind = 2;
        object.storage_location_id = "local_export_v1";
        object.object_key = "exports/7/" + job_id + ".tar.zst";
        object.expected_size_bytes = 50;
        object.expected_sha256 = std::string(64, 'b');
        object.export_job_id = job_id;
        object.state = 1; object.created_at_ms = object.updated_at_ms = 220;
        return object;
    }
    std::shared_ptr<kit_dao::SqliteOrmPool> pool_;
    std::unique_ptr<kit_dao::SqliteOrmHistoryDao> dao_;
    kit_dao::HistorySession session_;
};

/**
 * 测试思路：在全新独立文件执行真实 schema，版本指纹由实际 SQL 原文计算。
 * 示例：生成 9 张 interaction 表及 1 张迁移表，版本 1 的 checksum 与 SHA-256 相等。
 */
TEST_F(HistoryDao, InitialMigrationCreatesReviewedSchemaAndFingerprint)
{
    std::string error;
    ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
    EXPECT_EQ(Scalar("SELECT count(*) FROM sqlite_master WHERE type='table' AND name LIKE 'interaction_%'"), "9");
    EXPECT_EQ(Scalar("SELECT count(*) FROM history_schema_migrations"), std::to_string(kit_dao::HistoryMigrations().size()));
    const auto& initial = kit_dao::HistoryMigrations().front();
    EXPECT_EQ(Scalar("SELECT checksum FROM history_schema_migrations WHERE version=1"),
        kit_muduo::Sha256Stream::HexOf(initial.sql, std::strlen(initial.sql)));
    EXPECT_EQ(Scalar("PRAGMA integrity_check"), "ok");
}

/**
 * 测试思路：重复启动只验证已有版本，不重复执行建表或插入迁移记录。
 * 示例：迁移两次，registry 仍只有当前版本数的行，interaction_sessions 仍为空。
 */
TEST_F(HistoryDao, RepeatedMigrationsAreIdempotent)
{
    std::string error;
    ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
    ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(Scalar("SELECT count(*) FROM history_schema_migrations"), std::to_string(kit_dao::HistoryMigrations().size()));
    EXPECT_EQ(Scalar("SELECT count(*) FROM interaction_sessions"), "0");
}

/**
 * 测试思路：已发布迁移的指纹不匹配时拒绝启动，不能自动把坏值覆盖成新值。
 * 示例：checksum 人工改为 bad，再启动返回失败，数据库仍保存 bad 供诊断。
 */
TEST_F(HistoryDao, ChangedAppliedChecksumIsRejectedWithoutRepairingEvidence)
{
    std::string error;
    ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
    Execute("UPDATE history_schema_migrations SET checksum='bad' WHERE version=1");
    EXPECT_FALSE(kit_dao::ApplyHistoryMigrations(path_, error));
    EXPECT_NE(error.find("checksum"), std::string::npos);
    EXPECT_EQ(Scalar("SELECT checksum FROM history_schema_migrations WHERE version=1"), "bad");
}

/**
 * 测试思路：旧应用不能接管版本更高的库，避免在未知 schema 上继续写。
 * 示例：追加 version=999 后迁移失败，已有当前版本和 999 均保留。
 */
TEST_F(HistoryDao, NewerSchemaVersionIsRejected)
{
    std::string error;
    ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
    Execute("INSERT INTO history_schema_migrations VALUES(999,'future','unknown',1)");
    EXPECT_FALSE(kit_dao::ApplyHistoryMigrations(path_, error));
    EXPECT_NE(error.find("version"), std::string::npos);
    EXPECT_EQ(Scalar("SELECT count(*) FROM history_schema_migrations"), std::to_string(kit_dao::HistoryMigrations().size()+1));
}

/**
 * 测试思路：迁移 SQL 后半段失败时，前面已创建的表和 registry 也要回滚。
 * 示例：先 CREATE interaction_probe，随后非法 INSERT，失败后两张表都不存在。
 */
TEST_F(HistoryDao, FailedMigrationRollsBackItsEntireSchemaChange)
{
    const std::vector<kit_dao::HistoryMigration> migrations{
        {1, "failing", "CREATE TABLE interaction_probe(id INTEGER); INSERT INTO missing_table VALUES(1);"}};
    std::string error;
    EXPECT_FALSE(kit_dao::ApplyHistoryMigrations(path_, error, migrations));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(Scalar("SELECT count(*) FROM sqlite_master WHERE name IN ('interaction_probe','history_schema_migrations')"), "0");
}

/**
 * 测试思路：历史数据库路径误指向配置库时，在改 journal/schema 前拒绝操作。
 * 示例：只有 projects 表的文件执行历史迁移失败，文件摘要与表内容保持不变。
 */
TEST_F(HistoryDao, ConfigurationDatabaseIsRefusedWithoutModification)
{
    Execute("CREATE TABLE projects(id INTEGER PRIMARY KEY); INSERT INTO projects VALUES(12)");
    const auto before = FileDigest();
    std::string error;
    EXPECT_FALSE(kit_dao::ApplyHistoryMigrations(path_, error));
    EXPECT_NE(error.find("non-history"), std::string::npos);
    EXPECT_EQ(FileDigest(), before);
    EXPECT_EQ(Scalar("SELECT id FROM projects"), "12");
    EXPECT_EQ(Scalar("SELECT count(*) FROM sqlite_master WHERE name='history_schema_migrations'"), "0");
}

/**
 * 测试思路：版本列表在打开数据库前验证，乱序/重复版本不能留下半初始化文件。
 * 示例：版本 2、1 的列表返回错误，路径尚不存在。
 */
TEST_F(HistoryDao, InvalidMigrationOrderingIsRejectedBeforeOpeningDatabase)
{
    const std::vector<kit_dao::HistoryMigration> migrations{
        {2, "second", "SELECT 1"}, {1, "first", "SELECT 1"}};
    std::string error;
    EXPECT_FALSE(kit_dao::ApplyHistoryMigrations(path_, error, migrations));
    EXPECT_FALSE(std::filesystem::exists(path_));
}

/**
 * 测试思路：复用池但独立数据库，原生句柄跟随租约且不同槽位具有不同连接。
 * 示例：两租约 native 指针不同，读取同一历史迁移行；sync_schema=false 不建 projects 表。
 */
TEST_F(HistoryDao, IndependentPoolExposesLeasedNativeConnectionsWithoutConfigSchema)
{
    std::string error;
    ASSERT_TRUE(kit_dao::ApplyHistoryMigrations(path_, error)) << error;
    kit_dao::SqliteOrmPoolConfig config;
    config.path = path_;
    config.pool_capacity = 2;
    config.sync_schema = false;
    kit_dao::SqliteOrmPool pool(config);
    auto first = pool.acquire();
    auto second = pool.acquire();
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(second.ok());
    ASSERT_NE(first.val->nativeHandle(), nullptr);
    ASSERT_NE(second.val->nativeHandle(), nullptr);
    EXPECT_NE(first.val->nativeHandle(), second.val->nativeHandle());
    EXPECT_EQ(sqlite3_exec(first.val->nativeHandle(), "SELECT version FROM history_schema_migrations",
        nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(second.val->nativeHandle(), "SELECT version FROM history_schema_migrations",
        nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(Scalar("SELECT count(*) FROM sqlite_master WHERE name='projects'"), "0");
}

/**
 * 测试思路：pending 预占一次，ready 只更新状态；重复同内容不应再加额度。
 * 示例：10 字节记录 BeginPending 两次、MarkReady 两次，used 始终为 10/1，pending 不可查询。
 */
TEST_F(HistoryTransactions, PendingAndReadyRetriesDoNotDoubleChargeQuota)
{
    const auto command = Pending();
    ASSERT_TRUE(dao_->BeginPending(command));
    EXPECT_FALSE(dao_->GetRecordById(command.record.id));
    ASSERT_TRUE(dao_->BeginPending(command));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_bytes, 10);
    EXPECT_FALSE(dao_->MarkReady(command.record.id, 10, std::string(64, 'c'), 110));
    ASSERT_TRUE(dao_->MarkReady(command.record.id, 10, command.object.expected_sha256, 110));
    ASSERT_TRUE(dao_->MarkReady(command.record.id, 10, command.object.expected_sha256, 111));
    EXPECT_TRUE(dao_->GetRecordById(command.record.id));
    EXPECT_TRUE(dao_->BeginPending(command));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_records, 1);
    const auto stored = dao_->GetObjectById(command.object.id);
    EXPECT_EQ(stored->expected_sha256, command.object.expected_sha256);
    EXPECT_EQ(stored->sha256, command.object.expected_sha256);
}

/**
 * 测试思路：明确失败必须在同事务退额和记 gap，重试不能负数或重复累加。
 * 示例：10 字节 pending→failed 两次，used=0/0，仅一个 10 字节 drop gap，普通列表为空。
 */
TEST_F(HistoryTransactions, FailureRefundsQuotaAndPersistsExactlyOneGap)
{
    const auto command = Pending();
    ASSERT_TRUE(dao_->BeginPending(command));
    const kit_dao::HistoryGap gap{command.record.id, session_.id, 3, 100, int64_t{120}, 1, 10};
    EXPECT_TRUE(dao_->MarkFailed(command.record.id, "write failed", gap));
    EXPECT_TRUE(dao_->MarkFailed(command.record.id, "write failed", gap));
    const auto session = dao_->GetSessionById(session_.id);
    EXPECT_EQ(session->used_bytes, 0);
    EXPECT_EQ(session->used_records, 0);
    EXPECT_FALSE(dao_->GetRecordById(command.record.id));
    const auto gaps = dao_->ListGaps(session_.id);
    ASSERT_EQ(gaps.size(), 1U);
    EXPECT_EQ(gaps.front().dropped_bytes, 10);
    const auto deleting = dao_->ScanDeletingObjects("", 10);
    ASSERT_EQ(deleting.size(), 1U);
    EXPECT_EQ(deleting.front().id, command.object.id);
    EXPECT_TRUE(dao_->MarkObjectDeleted(command.object.id, 130));
    EXPECT_TRUE(dao_->MarkObjectDeleted(command.object.id, 131));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_records, 0);
}

/**
 * 测试思路：refs 后插入失败不能遗留 pending object 或部分额度，验证实际回滚。
 * 示例：ref 指向错误 record，BeginPending 抛错，所有对象/记录/used 数量仍为零。
 */
TEST_F(HistoryTransactions, InvalidReferencesRollBackAllPendingRowsAndQuota)
{
    auto command = Pending();
    command.refs.front().record_id = "wrong-record";
    EXPECT_THROW(dao_->BeginPending(command), std::invalid_argument);
    EXPECT_FALSE(dao_->GetObjectById(command.object.id));
    EXPECT_EQ(Scalar("SELECT count(*) FROM interaction_records"), "0");
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_records, 0);
}

/**
 * 测试思路：检查额度在事务里完成，不能让多个 pending 超过条数或字节上限。
 * 示例：写入 90 字节后，再写 20 字节拒绝；同 ID 修改内容拒绝但原 pending 保留。
 */
TEST_F(HistoryTransactions, QuotaAndIdentityAreRecheckedInsidePendingTransaction)
{
    auto first = Pending(90);
    ASSERT_TRUE(dao_->BeginPending(first));
    EXPECT_FALSE(dao_->BeginPending(Pending(20)));
    auto conflict = first;
    conflict.object.expected_sha256.assign(64, 'c');
    EXPECT_FALSE(dao_->BeginPending(conflict));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_bytes, 90);
    EXPECT_EQ(Scalar("SELECT count(*) FROM interaction_objects"), "1");
}

/**
 * 测试思路：暂停前 DAO 还要拒绝 pending；状态/gap/audit/event 共享同一事务。
 * 示例：pending 存在时 Pause 失败；ready 后注入非法 JSON event，暂停也完整回滚。
 */
TEST_F(HistoryTransactions, PauseRequiresDrainedRowsAndAuditsRollBackAtomically)
{
    const auto command = Pending();
    ASSERT_TRUE(dao_->BeginPending(command));
    EXPECT_FALSE(dao_->CommitSessionTransition(Transition(2)));
    ASSERT_TRUE(dao_->MarkReady(command.record.id, 10, command.object.expected_sha256, 110));
    auto transition = Transition(2);
    transition.notification.payload_json = "not-json";
    EXPECT_THROW(dao_->CommitSessionTransition(transition), std::runtime_error);
    EXPECT_EQ(dao_->GetSessionById(session_.id)->state, 1);
    EXPECT_TRUE(dao_->ListGaps(session_.id).empty());
    EXPECT_EQ(Scalar("SELECT count(*) FROM interaction_session_audits"), "0");
    EXPECT_TRUE(dao_->CommitSessionTransition(Transition(2)));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->state, 2);
    EXPECT_FALSE(dao_->BeginPending(Pending()));
    EXPECT_TRUE(dao_->CommitSessionTransition(Transition(1)));
    ASSERT_EQ(dao_->ListGaps(session_.id).size(), 1U);
    EXPECT_EQ(dao_->ListGaps(session_.id).front().to_ms, 200);
    EXPECT_TRUE(dao_->ExtendGapBoundary(session_.id, dao_->ListGaps(session_.id).front().id, 205));
    EXPECT_EQ(dao_->ListGaps(session_.id).front().to_ms, 205);
}

/**
 * 测试思路：游标必须同时带时间和 ID，查询值通过绑定抵御 SQL 片段。
 * 示例：同毫秒三条分两页无重复；peer="' OR 1=1--" 不能返回其他 peer 的记录。
 */
TEST_F(HistoryTransactions, CompositeCursorAndParameterizedFiltersPreserveSelection)
{
    const auto a = Ready(), b = Ready(), c = Ready();
    kit_dao::HistoryRecordQuery query;
    query.session_id = session_.id;
    const auto first = dao_->QueryRecords(query, 2);
    ASSERT_EQ(first.size(), 2U);
    query.cursor_time = first.back().request_received_ms;
    query.cursor_id = first.back().id;
    const auto second = dao_->QueryRecords(query, 2);
    ASSERT_EQ(second.size(), 1U);
    EXPECT_NE(second.front().id, first.front().id);
    EXPECT_NE(second.front().id, first.back().id);
    query.cursor_id.reset();
    EXPECT_THROW(dao_->QueryRecords(query, 2), std::invalid_argument);
    query.cursor_time.reset(); query.peer_ip = "' OR 1=1--";
    EXPECT_TRUE(dao_->QueryRecords(query, 10).empty());
}

/**
 * 测试思路：淘汰提交使用真实行大小，失效计划必须回滚，不按调用方估算扣额。
 * 示例：20/30 字节两条，先含不存在 ID 的计划失败，再删 20 后 used=30/1、evicted=20/1。
 */
TEST_F(HistoryTransactions, EvictionRevalidatesRowsAndKeepsPhysicalDeletionMetadata)
{
    const auto old = Ready(20, 90), recent = Ready(30, 100);
    EXPECT_FALSE(dao_->EvictRecords(session_.id, {old.record.id, "missing"}));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_bytes, 50);
    EXPECT_TRUE(dao_->EvictRecords(session_.id, {old.record.id, old.record.id}));
    const auto state = dao_->GetSessionById(session_.id);
    EXPECT_EQ(state->used_bytes, 30); EXPECT_EQ(state->used_records, 1);
    EXPECT_EQ(state->evicted_bytes, 20); EXPECT_EQ(state->evicted_records, 1);
    const auto object = dao_->GetObjectById(old.object.id);
    EXPECT_EQ(object->state, 3); EXPECT_EQ(object->object_key, old.object.object_key);
    EXPECT_TRUE(dao_->GetRecordById(recent.record.id));
    EXPECT_FALSE(dao_->EvictRecords(session_.id, {old.record.id}));
    EXPECT_EQ(dao_->QueryNotifications(7, 0, 50).size(), 1U);
}

/**
 * 测试思路：pending 阶段即保护源，终态失败释放引用后恢复与覆盖重新可用。
 * 示例：paused 建 job，Resume/Delete 均拒绝，FailJob 两次后快照为空，恢复后能淘汰源记录。
 */
TEST_F(HistoryTransactions, PendingExportProtectsSourceAndFailureReleasesReferences)
{
    const auto record = Ready();
    EXPECT_THROW(dao_->InsertExportJob(Export({record.record.id})), std::runtime_error);
    ASSERT_TRUE(dao_->CommitSessionTransition(Transition(2)));
    auto job = dao_->InsertExportJob(Export({record.record.id, record.record.id}));
    EXPECT_EQ(job.record_count, 1);
    EXPECT_FALSE(dao_->CommitSessionTransition(Transition(1)));
    EXPECT_FALSE(dao_->DeleteSession(session_.id));
    EXPECT_FALSE(dao_->EvictRecords(session_.id, {record.record.id}));
    EXPECT_EQ(dao_->ListExportJobRecords(job.id, 0, 10).size(), 1U);
    EXPECT_TRUE(dao_->FailExportJob(job.id, "test failure"));
    EXPECT_TRUE(dao_->FailExportJob(job.id, "test failure"));
    EXPECT_TRUE(dao_->ListExportJobRecords(job.id, 0, 10).empty());
    EXPECT_TRUE(dao_->CommitSessionTransition(Transition(1)));
    EXPECT_TRUE(dao_->EvictRecords(session_.id, {record.record.id}));
}

/**
 * 测试思路：completed artifact 与源会话解耦，源删后 job 的快照 ID 仍保留。
 * 示例：完成导出并删会话，session FK=NULL，source_session_id 不变，artifact ready；TTL 单独转 deleting。
 */
TEST_F(HistoryTransactions, CompletedArtifactSurvivesSourceDeletionUntilItsOwnTtl)
{
    const auto record = Ready();
    ASSERT_TRUE(dao_->CommitSessionTransition(Transition(2)));
    const auto job = dao_->InsertExportJob(Export({record.record.id}));
    ASSERT_TRUE(dao_->ClaimNextExportJob(220));
    const auto artifact = Artifact(job.id);
    ASSERT_TRUE(dao_->InsertArtifactPending(artifact));
    ASSERT_TRUE(dao_->MarkArtifactReady(artifact.id, 50, artifact.expected_sha256, 230));
    EXPECT_TRUE(dao_->CompleteExportJob(job.id, artifact.id, 400));
    EXPECT_TRUE(dao_->CompleteExportJob(job.id, artifact.id, 400));
    EXPECT_TRUE(dao_->ListExportJobRecords(job.id, 0, 10).empty());
    EXPECT_TRUE(dao_->DeleteSession(session_.id));
    const auto stored = dao_->GetExportJobById(job.id);
    ASSERT_TRUE(stored);
    EXPECT_FALSE(stored->session_id);
    EXPECT_EQ(stored->source_session_id, session_.id);
    EXPECT_EQ(dao_->GetObjectById(artifact.id)->state, 2);
    EXPECT_EQ(dao_->ListExpiredExportJobs(399, 10).size(), 0U);
    EXPECT_EQ(dao_->ListExpiredExportJobs(400, 10).size(), 1U);
    EXPECT_TRUE(dao_->DeleteArtifact(job.id));
    EXPECT_TRUE(dao_->DeleteArtifact(job.id));
    EXPECT_EQ(dao_->GetObjectById(artifact.id)->state, 3);
    EXPECT_FALSE(dao_->GetExportJobById(job.id)->artifact_object_id);
}

/**
 * 测试思路：筛选快照不受列表分页游标影响，也不因 created_at 比记录时间早漏记录。
 * 示例：三条 future 时间记录，传入 cursor 只会影响普通列表；filter export 仍冻结三条。
 */
TEST_F(HistoryTransactions, FilterSnapshotIgnoresPageCursorAndWallClockCutoff)
{
    Ready(10, 1000); Ready(10, 1000); Ready(10, 1000);
    ASSERT_TRUE(dao_->CommitSessionTransition(Transition(2)));
    auto command = Export({});
    command.job.selection_mode = 2;
    command.filter = kit_dao::HistoryRecordQuery{};
    command.filter->cursor_time = 1;
    command.filter->cursor_id = "none";
    const auto job = dao_->InsertExportJob(command);
    EXPECT_EQ(job.record_count, 3);
    EXPECT_EQ(job.logical_size_bytes, 30);
    command.job.id = kit_muduo::GenerateUuidV7();
    command.max_records = 2;
    EXPECT_THROW(dao_->InsertExportJob(command), std::invalid_argument);
    EXPECT_EQ(Scalar("SELECT count(*) FROM interaction_export_jobs"), "1");
}

/**
 * 测试思路：恢复任务不丢冻结引用；对活动会话只在 pending 已恢复后封存。
 * 示例：running→pending 后 snapshot 保留，空 recording 会话系统封存并报告未知 crash 窗口。
 */
TEST_F(HistoryTransactions, RestartRecoveryKeepsSnapshotsAndSealsOldSessions)
{
    const auto record = Ready();
    ASSERT_TRUE(dao_->CommitSessionTransition(Transition(2)));
    const auto job = dao_->InsertExportJob(Export({record.record.id}));
    EXPECT_TRUE(dao_->ClaimNextExportJob(220));
    EXPECT_FALSE(dao_->ClaimNextExportJob(220));
    EXPECT_EQ(dao_->RecoverInterruptedExports(230), 1);
    EXPECT_EQ(dao_->GetExportJobById(job.id)->state, 1);
    EXPECT_EQ(dao_->ListExportJobRecords(job.id, 0, 10).size(), 1U);
    EXPECT_EQ(dao_->SealInterruptedSessions(240), 1);
    const auto session = dao_->GetSessionById(session_.id);
    EXPECT_EQ(session->state, 3);
    EXPECT_EQ(session->sealed_at_ms, 240);
    EXPECT_FALSE(session->sealed_by_user_id);
    EXPECT_FALSE(dao_->CommitSessionTransition(Transition(1)));
}

/**
 * 测试思路：同一批 drop 重试幂等，不同内容复用 ID 必须报冲突且旧证据不变。
 * 示例：gap ID 相同计数 3 重试两次仍一行，改为 4 后失败，内容仍 3。
 */
TEST_F(HistoryTransactions, DropBatchIdentityMakesRetriesIdempotent)
{
    auto gap = kit_dao::HistoryGap{kit_muduo::GenerateUuidV7(), session_.id, 2, 100, int64_t{110}, 3, 30};
    EXPECT_NO_THROW(dao_->RecordDrop(gap));
    EXPECT_NO_THROW(dao_->RecordDrop(gap));
    gap.dropped_records = 4;
    EXPECT_THROW(dao_->RecordDrop(gap), std::runtime_error);
    ASSERT_EQ(dao_->ListGaps(session_.id).size(), 1U);
    EXPECT_EQ(dao_->ListGaps(session_.id).front().dropped_records, 3);
}

/**
 * 测试思路：对象失踪可在 ready 后退额一次，元数据仍留路径供物理清理重试。
 * 示例：ready 10 字节对象 MarkObjectFailed 两次，used=0，记录不可见，gap=1。
 */
TEST_F(HistoryTransactions, ReadyObjectCorruptionRefundsOnceAndBecomesUnqueryable)
{
    const auto command = Ready();
    EXPECT_TRUE(dao_->MarkObjectFailed(command.object.id, "missing", 200));
    EXPECT_TRUE(dao_->MarkObjectFailed(command.object.id, "missing", 201));
    EXPECT_EQ(dao_->GetSessionById(session_.id)->used_records, 0);
    EXPECT_FALSE(dao_->GetRecordById(command.record.id));
    EXPECT_EQ(dao_->ListGaps(session_.id).size(), 1U);
    EXPECT_EQ(dao_->GetObjectById(command.object.id)->object_key, command.object.object_key);
}

} // namespace
