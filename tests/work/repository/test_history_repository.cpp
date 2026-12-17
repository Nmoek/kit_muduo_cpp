/** @brief 真实 SQLite/本地对象的 Repository、恢复与 tar.zst 内容测试。 */
#include "repository/history_repository.h"
#include "service/history_service.h"
#include "domain/user.h"
#include "net/http/http_context.h"
#include "web/web_history.h"
#include "web/history_vo.h"
#include "base/event_loop_thread.h"
#include "net/event_loop.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <condition_variable>
#include <future>
#include <thread>
#include "dao/history/sqlite_history_dao.h"
#include "dao/sqlite_orm_pool.h"
#include "dao/local_object_storage.h"
#include "domain/protocol_interaction_hub.h"
#include "base/util.h"
#include "base/time_stamp.h"
#include "base/zstd_compression.h"
#include "base/sha256.h"
#include <gtest/gtest.h>
#include <archive.h>
#include <archive_entry.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <unistd.h>
#include <sqlite3.h>

namespace {
using namespace kit_domain;
using namespace kit_muduo;
using Json=nlohmann::json;
class HistoryRepositoryTest:public ::testing::Test
{
protected:
    void SetUp() override
    {
        char path[]="/tmp/kit-history-repo-XXXXXX"; const auto* root=::mkdtemp(path); ASSERT_NE(root,nullptr); root_=root;
        for(const char* dir:{"raw","exports","tmp"}) { std::filesystem::create_directory(root_/dir); }
        kit_dao::SqliteOrmPoolConfig pool_config; pool_config.path=(root_/"history.sqlite").string();
        pool_config.sync_schema=false; pool_config.pool_capacity=4;
        pool_=std::make_shared<kit_dao::SqliteOrmPool>(pool_config);
        dao_=std::make_shared<kit_dao::SqliteOrmHistoryDao>(pool_);
        raw_=std::make_shared<kit_dao::LocalInteractionObjectStorage>(kit_dao::LocalInteractionObjectStorage::Config{
            "raw-local",(root_/"raw").string(),(root_/"tmp").string()});
        exports_=std::make_shared<kit_dao::LocalInteractionObjectStorage>(kit_dao::LocalInteractionObjectStorage::Config{
            "export-local",(root_/"exports").string(),(root_/"tmp").string()});
        config_.temp_root=(root_/"tmp").string(); config_.capacity_root=root_;
        config_.export_max_bytes=1<<20;
        RecreateRepository(); ASSERT_TRUE(repo_->Migrate().ok());
        session_.id=GenerateUuidV7(); session_.project_id=12; session_.owner_user_id=7;
        session_.quota_bytes=4096; session_.quota_records=10;
        session_.started_at_ms=session_.last_activity_ms=100;
        ASSERT_TRUE(repo_->OpenSession(session_).ok());
    }
    void TearDown() override
    {
        repo_.reset(); dao_.reset(); pool_.reset(); raw_.reset(); exports_.reset();
        std::error_code ignored; std::filesystem::remove_all(root_,ignored);
    }
    void RecreateRepository()
    { repo_=std::make_unique<HistoryRepository>(dao_,raw_,exports_,config_); }
    void Execute(const std::string& sql)
    {
        auto lease=pool_->acquire();
        if(!lease.ok() || sqlite3_exec(lease.val->nativeHandle(),sql.c_str(),nullptr,nullptr,nullptr)!=SQLITE_OK)
        { throw std::runtime_error("fault setup SQL failed"); }
    }
    HistoryInteraction MakeRecord(int64_t time=101)
    {
        ProtocolInteractionObservation observation;
        observation.project_id=12; observation.protocol_id=34; observation.scope=InteractionScope::kProtocol;
        observation.protocol_type=ProtocolType::kHttp; observation.runtime_generation=1;
        observation.request_received_ms=observation.time_ms=time;
        observation.response_queued_ms=time+1; observation.duration_ms=1;
        observation.peer_ip="::1"; observation.peer_port=1234;
        observation.request.wire_bytes=FreezeSharedBytes(std::vector<uint8_t>{'H',':','a','b','-','c','d'});
        observation.request.body_ranges={{2,2},{5,2}}; observation.request.body_size=4;
        observation.response.wire_bytes=FreezeSharedBytes(std::vector<uint8_t>{'R',':',0,1,255});
        observation.response.body_ranges={{2,3}}; observation.response.body_size=3;
        auto record=BuildHistoryInteraction(observation,{12,7,1,session_.id,false});
        if(!record.ok()) { throw std::runtime_error(record.error.message); }
        return record.val;
    }
    HistoryResult<void> Transition(HistorySessionState state)
    {
        auto next=repo_->GetSession(session_.id).val; auto previous=next.state;
        next.state=state; next.last_activity_ms=200;
        if(state==HistorySessionState::kSealed) { next.sealed_at_ms=200; }
        HistorySessionAudit audit{GenerateUuidV7(),next.id,HistorySessionAuditAction::kManualPause,7,"test transition",200};
        HistoryNotification event{0,7,"session_test",1,{{"session_id",next.id}},200};
        std::optional<HistorySessionGap> gap;
        if(state==HistorySessionState::kPaused) { gap=HistorySessionGap{GenerateUuidV7(),next.id,HistorySessionGapReason::kManualPause,200,std::nullopt,0,0}; }
        return repo_->CommitSessionTransition(next,previous,audit,gap,event);
    }
    std::vector<uint8_t> Read(HistoryContent content)
    {
        std::vector<uint8_t> result; std::array<uint8_t,3> bytes;
        for(size_t count=content.reader->Read(bytes.data(),bytes.size());count;count=content.reader->Read(bytes.data(),bytes.size()))
        { result.insert(result.end(),bytes.begin(),bytes.begin()+count); }
        EXPECT_EQ(result.size(),content.size_bytes); return result;
    }
    HistoryExportJob Job(const HistoryRecordId& id)
    {
        CreateExportRequest request; request.session_id=session_.id; request.created_by=7; request.record_ids={id};
        const auto created=repo_->CreateExportJob(request);
        if(!created.ok()) { throw std::runtime_error(created.error.message); }
        const auto claimed=repo_->ClaimNextExportJob(300);
        if(!claimed.ok() || !claimed.val) { throw std::runtime_error("claim failed"); }
        return *claimed.val;
    }
    std::map<std::string,std::vector<uint8_t>> Unpack(const std::vector<uint8_t>& compressed,std::vector<std::string>& order)
    {
        std::vector<uint8_t> tar;
        ZstdCompressionCodec codec;
        auto result=codec.decompress({compressed.data(),compressed.size()},[&](Span<const uint8_t> chunk) {
            tar.insert(tar.end(),chunk.data(),chunk.data()+chunk.size()); return CompressionCallbackResult::Ok();
        });
        if(!result.ok()) { throw std::runtime_error("zstd decompress failed"); }
        std::unique_ptr<archive,decltype(&archive_read_free)> reader(archive_read_new(),archive_read_free);
        archive_read_support_format_tar(reader.get());
        if(archive_read_open_memory(reader.get(),tar.data(),tar.size())!=ARCHIVE_OK) { throw std::runtime_error("tar open failed"); }
        archive_entry* entry=nullptr; std::map<std::string,std::vector<uint8_t>> files;
        int status;
        while((status=archive_read_next_header(reader.get(),&entry))==ARCHIVE_OK)
        {
            const std::string name=archive_entry_pathname(entry); order.push_back(name);
            EXPECT_EQ(archive_entry_filetype(entry),AE_IFREG);
            auto& bytes=files[name]; bytes.resize(archive_entry_size(entry));
            EXPECT_EQ(archive_read_data(reader.get(),bytes.data(),bytes.size()),static_cast<la_ssize_t>(bytes.size()));
        }
        EXPECT_EQ(status,ARCHIVE_EOF);
        return files;
    }
    std::filesystem::path root_;
    std::shared_ptr<kit_dao::SqliteOrmPool> pool_;
    std::shared_ptr<kit_dao::SqliteOrmHistoryDao> dao_;
    std::shared_ptr<kit_dao::InteractionObjectStorage> raw_,exports_;
    HistoryRepositoryConfig config_;
    std::shared_ptr<HistoryRepository> repo_;
    HistorySession session_;
};

// 思路：同一个 bundle 的 request/response 偏移不同；payload 按 side 基准串接 ranges。
// 示例：H:ab-cd + R:00 01 ff，request payload=abcd，response payload=00 01 ff。
TEST_F(HistoryRepositoryTest, SaveQueryAndContentPreserveSideCoordinates)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    const auto detail=repo_->GetDetail(record.record_id); ASSERT_TRUE(detail.ok());
    EXPECT_EQ(detail.val.request_length,7U); EXPECT_EQ(detail.val.response_offset,7U);
    const auto request=repo_->OpenRecordContent(record.record_id,HistorySide::kRequest); ASSERT_TRUE(request.ok());
    EXPECT_EQ(Read(request.val),(std::vector<uint8_t>{'H',':','a','b','-','c','d'}));
    const auto payload=repo_->OpenPayloadContent(record.payload_refs[0].id); ASSERT_TRUE(payload.ok());
    EXPECT_EQ(Read(payload.val),(std::vector<uint8_t>{'a','b','c','d'}));
    const auto response=repo_->OpenPayloadContent(record.payload_refs[1].id); ASSERT_TRUE(response.ok());
    EXPECT_EQ(Read(response.val),(std::vector<uint8_t>{0,1,255}));
    const auto preview=repo_->ReadPayload(record.payload_refs[0],2); ASSERT_TRUE(preview.ok());
    EXPECT_EQ(preview.val,(std::vector<uint8_t>{'a','b'}));
    EXPECT_EQ(repo_->GetSession(session_.id).val.used_bytes,12U);
    HistoryQuery query; query.session_id=session_.id;
    const auto page=repo_->Query(query); ASSERT_TRUE(page.ok()); ASSERT_EQ(page.val.records.size(),1U);
    EXPECT_EQ(page.val.records[0].id,record.record_id);
}

// 思路：相同输入重试不能再次增加配额，非法布局必须在 BeginPending 前失败。
// 示例：同一 UUID 写两次 used_records=1；response_offset=999 的新记录不入库。
TEST_F(HistoryRepositoryTest, ImmutableRetryDoesNotDoubleReserveQuota)
{
    auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    EXPECT_EQ(repo_->GetSession(session_.id).val.used_records,1);
    record=MakeRecord(); record.response_offset=999;
    EXPECT_EQ(repo_->SaveInteraction(record).error.code,HistoryErrorCode::kInvalidArgument);
    EXPECT_EQ(repo_->GetSession(session_.id).val.used_records,1);
}

// 思路：相同墙钟时间必须通过 UUID 二级排序翻页，无重复/遗漏。
// 示例：3 条 time=101，limit=2 返回 2+1，并保留复合游标。
TEST_F(HistoryRepositoryTest, CompositeCursorHandlesIdenticalTimestamps)
{
    for(int i=0;i<3;++i) { ASSERT_TRUE(repo_->SaveInteraction(MakeRecord()).ok()); }
    HistoryQuery query; query.session_id=session_.id; query.limit=2;
    auto first=repo_->Query(query); ASSERT_TRUE(first.ok()); ASSERT_TRUE(first.val.has_more); ASSERT_TRUE(first.val.next_cursor);
    query.cursor=first.val.next_cursor;
    auto second=repo_->Query(query); ASSERT_TRUE(second.ok()); EXPECT_FALSE(second.val.has_more);
    ASSERT_EQ(second.val.records.size(),1U);
    EXPECT_LT(second.val.records[0].id,first.val.records.back().id);
}

// 思路：墙钟回拨会让后到记录的时间更小，分页必须按显式时间+UUID 排序而不依赖插入顺序。
// 示例：先写 received=300，再写 100/200，limit=1 翻页仍返回 300、200、100，无丢失和重复。
TEST_F(HistoryRepositoryTest, ClockRollbackKeepsCompositePaginationStable)
{
    std::map<int64_t,std::string,std::greater<int64_t>> expected;
    for(const int64_t time:{300,100,200})
    {
        const auto record=MakeRecord(time); expected[time]=record.record_id;
        ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    }
    HistoryQuery query; query.session_id=session_.id; query.limit=1;
    std::set<std::string> seen;
    for(const auto& item:expected)
    {
        const auto page=repo_->Query(query); ASSERT_TRUE(page.ok()); ASSERT_EQ(page.val.records.size(),1U);
        EXPECT_EQ(page.val.records[0].request_received_ms,item.first);
        EXPECT_EQ(page.val.records[0].id,item.second);
        EXPECT_TRUE(seen.insert(page.val.records[0].id).second);
        query.cursor=page.val.next_cursor;
    }
    EXPECT_EQ(seen.size(),3U);
    EXPECT_FALSE(query.cursor);
}

// 思路：内容头发送前校验整个不可变对象，即便请求只读 response 也能发现 request 损坏。
// 示例：将 request 首字节由 H 改成 X、长度不变，response 打开失败并退还一次额度/保存 gap。
TEST_F(HistoryRepositoryTest, SameLengthCorruptionFailsBeforeOpeningAnySide)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    const auto object=dao_->GetObjectById(record.object_id); ASSERT_TRUE(object);
    std::fstream file(root_/"raw"/object->object_key,std::ios::binary|std::ios::in|std::ios::out);
    file.put('X'); file.close();
    const auto content=repo_->OpenRecordContent(record.record_id,HistorySide::kResponse);
    EXPECT_EQ(content.error.code,HistoryErrorCode::kStorageFailed);
    EXPECT_EQ(repo_->GetSession(session_.id).val.used_records,0);
    EXPECT_EQ(repo_->ListGaps(session_.id).val.size(),1U);
    EXPECT_FALSE(repo_->GetDetail(record.record_id).ok());
    EXPECT_TRUE(repo_->SweepDeletingObjects().ok());
    EXPECT_FALSE(raw_->Stat(object->object_key));
}

// 思路：删除元数据后仍在使用的 reader 保护物理对象，释放后下一轮 sweep 才删除。
// 示例：打开 request→封存/删除会话→sweep=0；reader 仍能读完，释放后 sweep=1。
TEST_F(HistoryRepositoryTest, ReaderLeaseProtectsObjectUntilStreamIsReleased)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    auto content=repo_->OpenRecordContent(record.record_id,HistorySide::kRequest); ASSERT_TRUE(content.ok());
    const auto object=dao_->GetObjectById(record.object_id); ASSERT_TRUE(Transition(HistorySessionState::kSealed).ok());
    ASSERT_TRUE(repo_->DeleteSession(session_.id).ok());
    EXPECT_EQ(repo_->SweepDeletingObjects().val,0);
    EXPECT_TRUE(raw_->Stat(object->object_key));
    EXPECT_EQ(Read(content.val).size(),7U);
    content.val.reader.reset();
    EXPECT_EQ(repo_->SweepDeletingObjects().val,1);
    EXPECT_FALSE(raw_->Stat(object->object_key));
}

// 思路：tar 成员顺序、原字节和 SHA 由真实 libarchive/zstd 解包核验，保留 gaps/覆盖信息。
// 示例：manifest→records.jsonl→request/response，JSONL response ranges 仍为 {2,3}。
TEST_F(HistoryRepositoryTest, ExportUsesManifestFirstAndChecksEveryMemberDigest)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    const auto artifact=repo_->BuildExportArtifact(job); ASSERT_TRUE(artifact.ok()) << artifact.error.message;
    ASSERT_TRUE(repo_->CompleteExportJob(job.id,artifact.val,TimeStamp::NowMs()+60000).ok());
    const auto content=repo_->OpenArtifact(job.id); ASSERT_TRUE(content.ok());
    std::vector<std::string> order; const auto files=Unpack(Read(content.val),order);
    ASSERT_EQ(order.size(),4U); EXPECT_EQ(order[0],"manifest.json"); EXPECT_EQ(order[1],"records.jsonl");
    const auto manifest=Json::parse(files.at("manifest.json"));
    EXPECT_EQ(manifest["format_version"],1); EXPECT_EQ(manifest["archive_format"],"tar+zstd");
    EXPECT_EQ(manifest["session"]["state"],"paused"); ASSERT_EQ(manifest["gaps"].size(),1U);
    EXPECT_EQ(manifest["gaps"][0]["reason"],"manual_pause");
    for(const auto& member:manifest["members"])
    {
        const auto& bytes=files.at(member["path"].get<std::string>());
        EXPECT_EQ(bytes.size(),member["size_bytes"].get<size_t>());
        EXPECT_EQ(Sha256Stream::HexOf(bytes.data(),bytes.size()),member["sha256"]);
    }
    const auto line=Json::parse(files.at("records.jsonl"));
    EXPECT_EQ(line["response"]["length"],5);
    ASSERT_EQ(line["payload_refs"].size(),2U);
    bool found_response=false;
    for(const auto& ref:line["payload_refs"])
    { if(ref["side"]=="response") { found_response=true; EXPECT_EQ(ref["ranges"][0]["offset"],2); } }
    EXPECT_TRUE(found_response);
    EXPECT_EQ(files.at("raw/"+record.record_id+"/response.bin"),(std::vector<uint8_t>{'R',':',0,1,255}));
}

// 思路：published artifact 在 completed 提交前中断，重启复用原对象，不重写/覆盖。
// 示例：Build→running 恢复 pending→claim→Build，返回相同 object UUID，内容完全一致。
TEST_F(HistoryRepositoryTest, RestartReusesPublishedArtifactAndReleasesSourceOnCompletion)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    const auto first=repo_->BuildExportArtifact(job); ASSERT_TRUE(first.ok());
    ASSERT_TRUE(repo_->RecoverInterruptedExports().ok());
    const auto claimed=repo_->ClaimNextExportJob(400); ASSERT_TRUE(claimed.ok()); ASSERT_TRUE(claimed.val);
    RecreateRepository(); const auto second=repo_->BuildExportArtifact(*claimed.val);
    ASSERT_TRUE(second.ok()) << second.error.message; EXPECT_EQ(first.val,second.val);
    EXPECT_FALSE(repo_->DeleteSession(session_.id).ok());
    ASSERT_TRUE(repo_->CompleteExportJob(job.id,second.val,TimeStamp::NowMs()+60000).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kSealed).ok()); ASSERT_TRUE(repo_->DeleteSession(session_.id).ok());
    EXPECT_TRUE(repo_->OpenArtifact(job.id).ok());
    EXPECT_EQ(repo_->GetExportJob(job.id).val.session_id,session_.id);
}

// 思路：删除归档只影响 artifact；当前下载持有读取租约，过期后不能新开下载。
// 示例：DeleteArtifact 后新 Open 失败、源记录仍可查询，旧 reader 可继续读完。
TEST_F(HistoryRepositoryTest, ArtifactDeletionKeepsSourceAndExistingDownload)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    const auto artifact=repo_->BuildExportArtifact(job); ASSERT_TRUE(artifact.ok());
    ASSERT_TRUE(repo_->CompleteExportJob(job.id,artifact.val,TimeStamp::NowMs()+60000).ok());
    auto content=repo_->OpenArtifact(job.id); ASSERT_TRUE(content.ok());
    ASSERT_TRUE(repo_->DeleteArtifact(job.id).ok()); EXPECT_FALSE(repo_->OpenArtifact(job.id).ok());
    EXPECT_EQ(repo_->SweepDeletingObjects().val,0); EXPECT_TRUE(repo_->GetDetail(record.record_id).ok());
    EXPECT_GT(Read(content.val).size(),0U); content.val.reader.reset();
    EXPECT_EQ(repo_->SweepDeletingObjects().val,1);
}

// 思路：导出上限包括 JSONL/manifest 和 tar padding，不能只按 wire 总量放行。
// 示例：raw 只有 12 字节，但 uncompressed 上限 1024，任务构建必须明确失败。
TEST_F(HistoryRepositoryTest, ExportBudgetIncludesMetadataAndTarOverhead)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    config_.export_max_bytes=1024; RecreateRepository();
    const auto artifact=repo_->BuildExportArtifact(job);
    EXPECT_EQ(artifact.error.code,HistoryErrorCode::kOverLimit);
    EXPECT_TRUE(repo_->GetDetail(record.record_id).ok());
    EXPECT_TRUE(std::filesystem::is_empty(root_/"tmp"));
}

// 思路：已发布 artifact 元数据 ready 后文件损坏，重启不得静默生成新包覆盖。
// 示例：同路径首字节改坏，BuildExportArtifact 返回损坏，job 失败且快照引用释放。
TEST_F(HistoryRepositoryTest, CorruptPublishedArtifactFailsInsteadOfOverwriting)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    const auto artifact=repo_->BuildExportArtifact(job); ASSERT_TRUE(artifact.ok());
    const auto object=dao_->GetObjectById(artifact.val); ASSERT_TRUE(object);
    std::fstream file(root_/"exports"/object->object_key,std::ios::binary|std::ios::in|std::ios::out); file.put('X'); file.close();
    const auto rebuilt=repo_->BuildExportArtifact(job); EXPECT_EQ(rebuilt.error.code,HistoryErrorCode::kStorageFailed);
    EXPECT_EQ(repo_->GetExportJob(job.id).val.state,HistoryExportJobState::kFailed);
    EXPECT_TRUE(repo_->ListExportJobRecords(job.id,0,10).val.empty());
}

// 思路：对象已经发布而 ready 提交未完成时，只能通过实际 SHA 补 ready，不重复扣配额。
// 示例：将两行退到 pending，RecoverPending 之后 query 再次可见且 used_records 仍为 1。
TEST_F(HistoryRepositoryTest, PendingRecoveryHashesPublishedObjectBeforeMarkingReady)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    Execute("UPDATE interaction_records SET state=1,persisted_at_ms=NULL; UPDATE interaction_objects SET state=1,size_bytes=NULL,sha256=NULL,updated_at_ms=100;");
    EXPECT_FALSE(repo_->GetDetail(record.record_id).ok());
    const auto recovered=repo_->RecoverPending(1000); ASSERT_TRUE(recovered.ok()); EXPECT_EQ(recovered.val,1);
    EXPECT_TRUE(repo_->GetDetail(record.record_id).ok()); EXPECT_EQ(repo_->GetSession(session_.id).val.used_records,1);
    EXPECT_EQ(repo_->RecoverPending(1000).val,0);
}

// 思路：pending 文件缺失是可确认失败，归还配额和记 gap 都只能发生一次。
// 示例：删除已发布的 12 字节对象并退回 pending，重复 recover 不会产生第二个 gap。
TEST_F(HistoryRepositoryTest, MissingPendingObjectRefundsQuotaAndRecordsLossExactlyOnce)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    const auto object=dao_->GetObjectById(record.object_id); raw_->Delete(object->object_key);
    Execute("UPDATE interaction_records SET state=1,persisted_at_ms=NULL; UPDATE interaction_objects SET state=1,size_bytes=NULL,sha256=NULL,updated_at_ms=100;");
    EXPECT_EQ(repo_->RecoverPending(1000).val,1); EXPECT_EQ(repo_->RecoverPending(1000).val,0);
    EXPECT_EQ(repo_->GetSession(session_.id).val.used_records,0);
    const auto gaps=repo_->ListGaps(session_.id); ASSERT_EQ(gaps.val.size(),1U);
    EXPECT_EQ(gaps.val[0].dropped_records,1); EXPECT_EQ(gaps.val[0].dropped_bytes,12U);
}

// 思路：未知 location 不能回落默认目录，即使相同 key 在默认目录存在。
// 示例：row.location=removed-backend，Open 返回 unavailable，原对象不被当成损坏删除。
TEST_F(HistoryRepositoryTest, UnknownStorageLocationNeverFallsBackToDefault)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    Execute("UPDATE interaction_objects SET storage_location_id='removed-backend'");
    const auto content=repo_->OpenRecordContent(record.record_id,HistorySide::kRequest);
    EXPECT_EQ(content.error.code,HistoryErrorCode::kUnavailable);
    EXPECT_EQ(repo_->GetSession(session_.id).val.used_records,1);
    EXPECT_TRUE(repo_->ListGaps(session_.id).val.empty());
}

// 思路：导出快照建立后允许源封存，但归档里的状态/gaps 必须仍使用建立任务时的原快照。
// 示例：paused(open pause gap)→创建 export→seal(closed gap)，manifest 仍是 paused/open gap。
TEST_F(HistoryRepositoryTest, ExportMetadataIsFrozenWithRecordSnapshot)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    ASSERT_TRUE(Transition(HistorySessionState::kSealed).ok());
    const auto artifact=repo_->BuildExportArtifact(job); ASSERT_TRUE(artifact.ok());
    ASSERT_TRUE(repo_->CompleteExportJob(job.id,artifact.val,TimeStamp::NowMs()+60000).ok());
    std::vector<std::string> order; const auto content=repo_->OpenArtifact(job.id); ASSERT_TRUE(content.ok());
    const auto files=Unpack(Read(content.val),order); const auto manifest=Json::parse(files.at("manifest.json"));
    EXPECT_EQ(manifest["session"]["state"],"paused"); EXPECT_TRUE(manifest["gaps"][0]["to_ms"].is_null());
    EXPECT_TRUE(repo_->ListGaps(session_.id).val[0].to_ms);
}

// 思路：filter 导出冻结所有匹配记录，不受列表 cursor/limit 限制；记录数由事务复核。
// 示例：3 条记录，filter.limit=1 且 cursor 位于最后一条，仍冻结全部 3 条。
TEST_F(HistoryRepositoryTest, FilterExportIgnoresListPaginationCursor)
{
    HistoryInteraction record;
    for(int i=0;i<3;++i) { record=MakeRecord(101+i); ASSERT_TRUE(repo_->SaveInteraction(record).ok()); }
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok());
    CreateExportRequest request; request.session_id=session_.id; request.created_by=7;
    request.mode=HistoryExportSelectionMode::kFilterSnapshot;
    HistoryQuery filter; filter.session_id=session_.id; filter.limit=1; filter.cursor=HistoryCursor{0,record.record_id};
    request.filter=filter;
    const auto job=repo_->CreateExportJob(request); ASSERT_TRUE(job.ok()); EXPECT_EQ(job.val.record_count,3);
    EXPECT_EQ(repo_->ListExportJobRecords(job.val.id,0,10).val.size(),3U);
}

// 思路：通知游标只推进到本页返回的最后事件，容量扫描由后台触发并缓存供 summary 读取。
// 示例：两次状态切换产生 2 事件，limit=1 连续翻页不漏；total_bytes 包含实际 DB/WAL 文件。
TEST_F(HistoryRepositoryTest, NotificationPaginationAndPhysicalCapacityUseRealState)
{
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); ASSERT_TRUE(Transition(HistorySessionState::kSealed).ok());
    const auto first=repo_->QueryNotifications(7,0,1); ASSERT_TRUE(first.ok()); ASSERT_EQ(first.val.events.size(),1U);
    const auto second=repo_->QueryNotifications(7,first.val.last_event_id,1); ASSERT_TRUE(second.ok()); ASSERT_EQ(second.val.events.size(),1U);
    EXPECT_GT(second.val.last_event_id,first.val.last_event_id);
    ASSERT_TRUE(repo_->ReconcileReadyObjects(10).ok());
    const auto usage=repo_->GetGlobalUsage(); ASSERT_TRUE(usage.ok()); EXPECT_GT(usage.val.total_bytes,0U);
    ASSERT_TRUE(usage.val.available_bytes); EXPECT_GT(*usage.val.available_bytes,0U);
}


// 思路：损坏记录可能仍被导出快照引用，后台清理必须跳过，不能触发外键错误或删穿保护。
// 示例：open 检测 source 损坏→sweep=0→导出终态释放 snapshot→sweep=1。
TEST_F(HistoryRepositoryTest, FailedSourceIsNotCleanedBeforeExportSnapshotIsReleased)
{
    const auto record=MakeRecord(); ASSERT_TRUE(repo_->SaveInteraction(record).ok());
    ASSERT_TRUE(Transition(HistorySessionState::kPaused).ok()); const auto job=Job(record.record_id);
    const auto object=dao_->GetObjectById(record.object_id);
    raw_->Delete(object->object_key);
    EXPECT_FALSE(repo_->OpenRecordContent(record.record_id,HistorySide::kRequest).ok());
    auto swept=repo_->SweepDeletingObjects(); ASSERT_TRUE(swept.ok()); EXPECT_EQ(swept.val,0);
    ASSERT_TRUE(repo_->FailExportJob(job.id,"source failed").ok());
    swept=repo_->SweepDeletingObjects(); ASSERT_TRUE(swept.ok()); EXPECT_EQ(swept.val,1);
}


class HistoryServiceTest:public HistoryRepositoryTest
{
protected:
    void SetUp() override
    {
        HistoryRepositoryTest::SetUp();
        ctx_=std::make_shared<http::HttpContext>();
        SetCurrentUserToContext(ctx_,CurrentUser{7,"owner",UserRole::kNormal,UserStatus::kActive});
    }
    void TearDown() override
    {
        if(service_) { service_->Shutdown(); }
        service_.reset(); sink_.reset(); HistoryRepositoryTest::TearDown();
    }
    void StartService(uint64_t quota=4096,int64_t records=10,
        std::function<void()> before_persist={},int64_t maintenance_ms=60000,
        uint64_t sealed_quota=InteractionHistoryLimits::kUserSealedQuotaBytes)
    {
        HistoryServiceConfig config; config.session_quota_bytes=quota; config.session_quota_records=records;
        config.maintenance_interval_ms=maintenance_ms; config.user_sealed_quota_bytes=sealed_quota; config.drain_timeout_ms=2000;
        service_=std::make_shared<HistoryService>(repo_,config,[](HttpContextPtr ctx,int64_t project,bool admin_only) {
            const auto user=CurrentUserFromContext(ctx);
            return project==12 && (!admin_only || user.IsAdmin()) && (user.IsAdmin() || user.user_id==7);
        });
        std::weak_ptr<HistoryService> weak=service_;
        sink_=std::make_shared<HistoryCaptureSink>(HistoryCaptureSinkConfig{},
            [weak,before_persist](HistoryInteraction&& record) {
                if(before_persist) { before_persist(); }
                return weak.lock()->AcceptInteraction(std::move(record));
            },[weak](const HistoryDropBatch& batch) { return weak.lock()->RecordDrop(batch); });
        service_->AttachCaptureSink(sink_);
        const auto started=service_->Start(); ASSERT_TRUE(started.ok()) << started.error.message;
        const auto opened=service_->EnsureSession(nullptr,12,7,17); ASSERT_TRUE(opened.ok()) << opened.error.message;
        session_=opened.val;
    }
    ProtocolInteractionObservation Observe(int64_t time=1000,size_t bytes=3)
    {
        ProtocolInteractionObservation observation;
        observation.project_id=12; observation.protocol_id=34; observation.scope=InteractionScope::kProtocol;
        observation.protocol_type=ProtocolType::kCustomTcp; observation.runtime_generation=17;
        observation.time_ms=observation.request_received_ms=time;
        observation.request.wire_bytes=FreezeSharedBytes(std::vector<uint8_t>(bytes,static_cast<uint8_t>(time)));
        observation.request.body_ranges={{0,bytes}}; observation.request.body_size=bytes;
        return observation;
    }
    bool WaitReady(int64_t count,const std::string& id={})
    {
        for(int i=0;i<3000;++i)
        {
            HistoryQuery query; query.session_id=id.empty() ? session_.id : id;
            auto page=repo_->Query(query);
            if(page.ok() && static_cast<int64_t>(page.val.records.size())>=count) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    std::shared_ptr<HistoryService> service_;
    std::shared_ptr<HistoryCaptureSink> sink_;
    HttpContextPtr ctx_;
};

// 思路：暂停必须等待 accepted 写入，关闸之后到达的新 observation 不再进入该会话。
// 示例：A 在 persist 前被阻塞，Pause 等待；B 在关闸后被拒绝，A 完成后 paused+1记录+open gap。
TEST_F(HistoryServiceTest, PauseWaitsForAcceptedWriteAndStopsNewAdmission)
{
    std::mutex mutex; std::condition_variable condition; bool entered=false,released=false;
    StartService(4096,10,[&] { std::unique_lock<std::mutex> lock(mutex); entered=true; condition.notify_all(); condition.wait(lock,[&] { return released; }); });
    sink_->publish(Observe());
    { std::unique_lock<std::mutex> lock(mutex);
        if(!condition.wait_for(lock,std::chrono::seconds(3),[&] { return entered; }))
        { released=true; condition.notify_all(); FAIL() << "capture worker did not enter persistence"; }
    }
    auto paused=std::async(std::launch::async,[&] { return service_->Pause(ctx_,session_.id,7); });
    for(int i=0;i<3000 && !sink_->isDraining(session_.id);++i) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    EXPECT_TRUE(sink_->isDraining(session_.id)); sink_->publish(Observe(1001));
    EXPECT_EQ(paused.wait_for(std::chrono::milliseconds(10)),std::future_status::timeout);
    { std::lock_guard<std::mutex> lock(mutex); released=true; condition.notify_all(); }
    ASSERT_EQ(paused.wait_for(std::chrono::seconds(3)),std::future_status::ready);
    const auto result=paused.get(); ASSERT_TRUE(result.ok()) << result.error.message;
    EXPECT_EQ(result.val.state,HistorySessionState::kPaused); EXPECT_EQ(result.val.used_records,1);
    const auto gaps=repo_->ListGaps(session_.id); ASSERT_EQ(gaps.val.size(),1U);
    EXPECT_EQ(gaps.val[0].reason,HistorySessionGapReason::kManualPause); EXPECT_FALSE(gaps.val[0].to_ms);
    ASSERT_TRUE(service_->Resume(ctx_,session_.id,7).ok());
    sink_->publish(Observe(1002)); ASSERT_TRUE(WaitReady(2));
    EXPECT_TRUE(repo_->ListGaps(session_.id).val[0].to_ms);
}

// 思路：手动封存后先只绑定下一 UUID，不能在没有交互时创建空 recording 会话。
// 示例：seal(A)→DB 无 active→下一条同 generation 的 B 触发 lazy 建库，旧 generation 被拒绝。
TEST_F(HistoryServiceTest, ManualSealCreatesNextSessionOnlyOnNextAcceptedInteraction)
{
    StartService(); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1)); const auto old=session_.id;
    const auto sealed=service_->Seal(ctx_,old,7); ASSERT_TRUE(sealed.ok()); EXPECT_TRUE(sealed.val.isSealed());
    EXPECT_EQ(repo_->GetActiveSessionByProject(12).error.code,HistoryErrorCode::kNotFound);
    auto late=Observe(1001); late.runtime_generation=16; sink_->publish(late);
    sink_->publish(Observe(1002));
    HistorySession next;
    for(int i=0;i<3000;++i)
    {
        const auto active=repo_->GetActiveSessionByProject(12);
        if(active.ok()) { next=active.val; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_FALSE(next.id.empty()); EXPECT_NE(next.id,old); ASSERT_TRUE(WaitReady(1,next.id));
    EXPECT_EQ(repo_->GetSession(old).val.used_records,1); EXPECT_EQ(repo_->GetSession(next.id).val.used_records,1);
}

// 思路：配额先淘汰足量最旧 ready 记录，再预占本条；各项计数依据真实变更行。
// 示例：会话限 6 字节/2 条，3 条各 3 字节，最终 ready=2/used=6/evicted=1。
TEST_F(HistoryServiceTest, RingQuotaEvictsOldestAndKeepsExactCounters)
{
    StartService(6,2);
    sink_->publish(Observe(1000)); ASSERT_TRUE(WaitReady(1));
    sink_->publish(Observe(1001)); ASSERT_TRUE(WaitReady(2));
    sink_->publish(Observe(1002));
    auto paused=service_->Pause(ctx_,session_.id,7); ASSERT_TRUE(paused.ok());
    EXPECT_EQ(paused.val.used_bytes,6U); EXPECT_EQ(paused.val.used_records,2);
    EXPECT_EQ(paused.val.evicted_records,1); EXPECT_EQ(paused.val.evicted_bytes,3U);
    HistoryQuery query; query.session_id=session_.id; const auto page=repo_->Query(query); ASSERT_TRUE(page.ok());
    ASSERT_EQ(page.val.records.size(),2U); EXPECT_EQ(page.val.records.back().request_received_ms,1001);
    const auto events=repo_->QueryNotifications(7,0,100); ASSERT_TRUE(events.ok());
    EXPECT_EQ(std::count_if(events.val.events.begin(),events.val.events.end(),[](const auto& e) { return e.kind=="session_eviction_started"; }),1);
}

// 思路：单条大于总额度时不能为了无望写入而先清空旧现场。
// 示例：已存两条共 6 字节，incoming=7，旧记录和 evicted=0 保留，并记 1条/7字节失败 gap。
TEST_F(HistoryServiceTest, OversizedIncomingRecordDoesNotEvictExistingEvidence)
{
    StartService(6,2); sink_->publish(Observe(1000)); ASSERT_TRUE(WaitReady(1));
    sink_->publish(Observe(1001)); ASSERT_TRUE(WaitReady(2)); sink_->publish(Observe(1002,7));
    const auto paused=service_->Pause(ctx_,session_.id,7); ASSERT_TRUE(paused.ok());
    EXPECT_EQ(paused.val.used_bytes,6U); EXPECT_EQ(paused.val.used_records,2); EXPECT_EQ(paused.val.evicted_records,0);
    const auto gaps=repo_->ListGaps(session_.id); ASSERT_TRUE(gaps.ok());
    const auto found=std::find_if(gaps.val.begin(),gaps.val.end(),[](const auto& gap) { return gap.reason==HistorySessionGapReason::kPersistFailed; });
    ASSERT_NE(found,gaps.val.end()); EXPECT_EQ(found->dropped_records,1); EXPECT_EQ(found->dropped_bytes,7U);
}

// 思路：pending/running export 从建立事务起保护源，恢复和删除均必须冲突。
// 示例：paused 会话创建 export 后，Resume/Delete 即使管理员也不能绕过；失败终态释放后才能恢复。
TEST_F(HistoryServiceTest, PendingExportProtectsSourceFromResumeAndDelete)
{
    StartService(); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1));
    ASSERT_TRUE(service_->Pause(ctx_,session_.id,7).ok());
    HistoryQuery query; query.session_id=session_.id; const auto id=repo_->Query(query).val.records.front().id;
    CreateExportRequest request; request.session_id=session_.id; request.created_by=999; request.record_ids={id};
    auto job=service_->CreateExport(ctx_,request); ASSERT_TRUE(job.ok()); EXPECT_EQ(job.val.created_by,7);
    EXPECT_EQ(service_->Resume(ctx_,session_.id,7).error.code,HistoryErrorCode::kConflict);
    EXPECT_EQ(service_->DeleteSession(ctx_,session_.id).error.code,HistoryErrorCode::kConflict);
    ASSERT_TRUE(repo_->FailExportJob(job.val.id,"test release").ok());
    EXPECT_TRUE(service_->Resume(ctx_,session_.id,7).ok());
}

// 思路：所有读取按实体真实项目反查权限，actor/current_user 不匹配不能执行控制操作。
// 示例：用户 8 猜中用户 7 的 session/record/payload，均 forbidden，伪造 actor=8 也拒绝。
TEST_F(HistoryServiceTest, AccessChecksResolveActualEntityAndDoNotTrustActorArguments)
{
    StartService(); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1));
    HistoryQuery query; query.session_id=session_.id; const auto id=repo_->Query(query).val.records.front().id;
    const auto detail=repo_->GetDetail(id); ASSERT_TRUE(detail.ok());
    auto stranger=std::make_shared<http::HttpContext>();
    SetCurrentUserToContext(stranger,CurrentUser{8,"stranger",UserRole::kNormal,UserStatus::kActive});
    EXPECT_EQ(service_->GetSession(stranger,session_.id).error.code,HistoryErrorCode::kForbidden);
    EXPECT_EQ(service_->GetDetail(stranger,id).error.code,HistoryErrorCode::kForbidden);
    EXPECT_EQ(service_->OpenPayloadContent(stranger,detail.val.payload_refs.front().id).error.code,HistoryErrorCode::kForbidden);
    EXPECT_EQ(service_->Pause(ctx_,session_.id,8).error.code,HistoryErrorCode::kForbidden);
    EXPECT_EQ(service_->GetCapacity(ctx_).error.code,HistoryErrorCode::kForbidden);
    EXPECT_EQ(service_->GetNotificationSummary(ctx_,8,0).error.code,HistoryErrorCode::kForbidden);
}

// 思路：监控端点按管理员鉴权，返回已排空的接纳/持久化计数，不暴露 raw 或存储路径。
// 示例：普通 owner 调用 forbidden；admin 看见 enqueued=1、persisted=1、queue_bytes=0。
TEST_F(HistoryServiceTest, MetricsRequireAdministratorAndReportSettledCapture)
{
    StartService(); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1));
    ASSERT_TRUE(service_->Pause(ctx_,session_.id,7).ok());
    EXPECT_EQ(service_->GetMetrics(ctx_).error.code,HistoryErrorCode::kForbidden);
    auto admin=std::make_shared<http::HttpContext>();
    SetCurrentUserToContext(admin,CurrentUser{9,"administrator",UserRole::kAdmin,UserStatus::kActive});
    const auto metrics=service_->GetMetrics(admin); ASSERT_TRUE(metrics.ok());
    EXPECT_EQ(metrics.val.capture.enqueued_total,1U);
    EXPECT_EQ(metrics.val.capture.persisted_total,1U);
    EXPECT_EQ(metrics.val.capture.queue_bytes,0U);
    EXPECT_EQ(metrics.val.storage.pending_records,0);
    EXPECT_EQ(metrics.val.storage.session_count_by_state.at("paused"),1);
    EXPECT_EQ(metrics.val.storage.session_used_bytes.at(session_.id),3U);
    EXPECT_EQ(metrics.val.storage.object_write_seconds.count,1U);
    EXPECT_GE(metrics.val.storage.sqlite_tx_seconds.count,3U);
    EXPECT_GE(metrics.val.storage.gap_count_by_reason.at("manual_pause"),1);
    uint64_t writes=0;
    for(const auto count:metrics.val.storage.object_write_seconds.buckets) { writes+=count; }
    EXPECT_EQ(writes,metrics.val.storage.object_write_seconds.count);
    EXPECT_TRUE(metrics.val.capture.worker_running);
    ASSERT_TRUE(service_->Shutdown().ok());
    EXPECT_FALSE(service_->GetMetrics(admin).val.worker_running);
    EXPECT_FALSE(service_->GetMetrics(admin).val.capture.worker_running);
    EXPECT_TRUE(service_->degraded());
}

// 思路：停机先停止生产、排空 accepted 写入，再封存活跃会话，系统操作 actor 必须为 NULL。
// 示例：accepted A 未等待完成就 Shutdown，返回后 A 已 ready、session sealed、无 open gap。
TEST_F(HistoryServiceTest, ShutdownDrainsBeforeSealingAndPreservesNullSystemActor)
{
    StartService(); sink_->publish(Observe());
    const auto stopped=service_->Shutdown(); ASSERT_TRUE(stopped.ok()) << stopped.error.message;
    const auto session=repo_->GetSession(session_.id); ASSERT_TRUE(session.ok());
    EXPECT_TRUE(session.val.isSealed()); EXPECT_EQ(session.val.used_records,1); EXPECT_FALSE(session.val.sealed_by_user_id);
    EXPECT_EQ(sink_->queuedRecords(),0U); EXPECT_EQ(sink_->queuedBytes(),0U);
    EXPECT_TRUE(service_->Shutdown().ok());
}

// 思路：未创建下一 lazy 会话就停止服务时只注销绑定，不制造空历史。
// 示例：手动 seal 后立即 stop(generation17)，DB 无 active，旧 generation 的 stop 不能封存新 runtime。
TEST_F(HistoryServiceTest, StopUncreatedLazyBindingAndRejectStaleRuntimeGeneration)
{
    StartService(); ASSERT_TRUE(service_->Seal(ctx_,session_.id,7).ok());
    ASSERT_TRUE(service_->SealByProject(nullptr,12,17).ok());
    EXPECT_EQ(repo_->GetActiveSessionByProject(12).error.code,HistoryErrorCode::kNotFound);
    const auto fresh=service_->EnsureSession(nullptr,12,7,18); ASSERT_TRUE(fresh.ok());
    EXPECT_TRUE(service_->SealByProject(nullptr,12,17).ok());
    EXPECT_EQ(repo_->GetSession(fresh.val.id).val.state,HistorySessionState::kRecording);
}


// 思路：后台 export worker 独立领取 pending、发布 artifact 并原子完成，通知只随终态产生。
// 示例：paused 的 3 字节记录导出后 job=completed，可读取 tar.zst；源仍 ready，快照引用已释放。
TEST_F(HistoryServiceTest, BackgroundWorkerBuildsAndCompletesExport)
{
    StartService(4096,10,{},10); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1));
    ASSERT_TRUE(service_->Pause(ctx_,session_.id,7).ok());
    HistoryQuery query; query.session_id=session_.id;
    const auto record=repo_->Query(query).val.records.front().id;
    CreateExportRequest request; request.session_id=session_.id; request.record_ids={record};
    const auto created=service_->CreateExport(ctx_,request); ASSERT_TRUE(created.ok());
    HistoryExportJob job;
    for(int i=0;i<3000;++i)
    {
        const auto state=service_->GetExportJob(ctx_,created.val.id);
        if(state.ok() && (state.val.state==HistoryExportJobState::kCompleted || state.val.state==HistoryExportJobState::kFailed))
        { job=state.val; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(job.state,HistoryExportJobState::kCompleted) << job.error_message;
    EXPECT_TRUE(service_->OpenArtifact(ctx_,job.id).ok()); EXPECT_TRUE(service_->GetDetail(ctx_,record).ok());
    EXPECT_TRUE(repo_->ListExportJobRecords(job.id,0,10).val.empty());
    const auto events=repo_->QueryNotifications(7,0,100);
    EXPECT_EQ(std::count_if(events.val.events.begin(),events.val.events.end(),[](const auto& event) { return event.kind=="export_completed"; }),1);
}

// 思路：用户封存配额按本用户最旧整会话淘汰，不影响正在录制的新会话。
// 示例：sealed quota=0，手动封存 3 字节 session A，后台删 A；lazy 的下一 binding 仍可接纳 B。
TEST_F(HistoryServiceTest, BackgroundSealedQuotaEvictsWholeSessionForItsOwner)
{
    StartService(4096,10,{},10,0); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1));
    ASSERT_TRUE(service_->Seal(ctx_,session_.id,7).ok()); const auto old=session_.id;
    bool removed=false;
    for(int i=0;i<3000;++i)
    {
        auto found=repo_->GetSession(old);
        if(found.error.code==HistoryErrorCode::kNotFound) { removed=true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(removed); sink_->publish(Observe(1002));
    std::string fresh;
    for(int i=0;i<3000;++i)
    {
        auto active=repo_->GetActiveSessionByProject(12);
        if(active.ok()) { fresh=active.val.id; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_FALSE(fresh.empty()); EXPECT_TRUE(WaitReady(1,fresh));
    const auto notifications=repo_->QueryNotifications(7,0,100);
    EXPECT_TRUE(std::any_of(notifications.val.events.begin(),notifications.val.events.end(),[&](const auto& event) {
        return event.kind=="session_evicted" && event.payload["session_id"]==old;
    }));
}

// 思路：手动删除必须保存真实 actor/action，不能混为系统 quota 淘汰或管理员强删。
// 示例：用户 7 删除自己的 paused 会话，审计 action=10/actor=7，通知为 session_deleted。
TEST_F(HistoryServiceTest, ManualDeletionRetainsActorAuditAfterSessionRemoval)
{
    StartService(); ASSERT_TRUE(service_->Pause(ctx_,session_.id,7).ok());
    ASSERT_TRUE(service_->DeleteSession(ctx_,session_.id).ok());
    auto lease=pool_->acquire(); ASSERT_TRUE(lease.ok());
    sqlite3_stmt* raw=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(lease.val->nativeHandle(),
        "SELECT action,actor_user_id FROM interaction_session_audits WHERE session_id=? AND action=10",-1,&raw,nullptr),SQLITE_OK);
    std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)> statement(raw,sqlite3_finalize);
    sqlite3_bind_text(raw,1,session_.id.c_str(),-1,SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(raw),SQLITE_ROW); EXPECT_EQ(sqlite3_column_int(raw,0),10); EXPECT_EQ(sqlite3_column_int(raw,1),7);
    const auto events=repo_->QueryNotifications(7,0,100);
    EXPECT_TRUE(std::any_of(events.val.events.begin(),events.val.events.end(),[&](const auto& event) {
        return event.kind=="session_deleted" && event.payload["operator_user_id"]==7;
    }));
}


class HistoryWebTest:public HistoryServiceTest
{
protected:
    void SetUp() override
    {
        HistoryServiceTest::SetUp(); StartService(); sink_->publish(Observe()); ASSERT_TRUE(WaitReady(1));
        HistoryQuery query; query.session_id=session_.id; record_=repo_->Query(query).val.records.front().id;
        handler_=std::make_shared<InteractionHistoryHandler>(service_);
        loop_thread_=std::make_unique<EventLoopThread>(nullptr,"history-web-test"); loop_=loop_thread_->startLoop();
        std::promise<uint16_t> started; auto ready=started.get_future();
        loop_->runInLoop([&] {
            server_=std::make_shared<http::HttpServer>(loop_,InetAddress(0,"127.0.0.1"),"history-web",false);
            server_->setThreadNum(0);
            server_->setAuthCallback([](HttpContextPtr ctx) {
                const bool stranger=ctx->request()->getHeader("X-Test-User")=="8";
                SetCurrentUserToContext(ctx,CurrentUser{stranger ? 8 : 7,"user",UserRole::kNormal,UserStatus::kActive});
                return http::HttpServer::AuthCheckResult{};
            });
            handler_->RegisterRoutes(server_); server_->start(); started.set_value(server_->getBindAddr().toPort());
        });
        ASSERT_EQ(ready.wait_for(std::chrono::seconds(3)),std::future_status::ready); port_=ready.get();
    }
    void TearDown() override
    {
        if(loop_ && server_)
        {
            auto stopped=std::make_shared<std::promise<void>>(); auto future=stopped->get_future();
            loop_->runInLoop([&,stopped] { server_->stopAsync([stopped] { stopped->set_value(); }); });
            EXPECT_EQ(future.wait_for(std::chrono::seconds(3)),std::future_status::ready);
            auto done=std::make_shared<std::promise<void>>(); auto reset=done->get_future();
            loop_->runInLoop([&,done] { server_.reset(); loop_->quit(); done->set_value(); });
            EXPECT_EQ(reset.wait_for(std::chrono::seconds(3)),std::future_status::ready);
        }
        loop_thread_.reset(); handler_.reset(); HistoryServiceTest::TearDown();
    }
    std::string Request(const std::string& method,const std::string& path,const std::string& body={},bool stranger=false)
    {
        int fd=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0); if(fd<0) { throw std::runtime_error("test socket failed"); }
        std::unique_ptr<int,std::function<void(int*)>> owner(&fd,[](int* descriptor) { ::close(*descriptor); });
        timeval timeout{3,0}; ::setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
        sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK); addr.sin_port=htons(port_);
        bool connected=false;
        for(int attempt=0;attempt<100;++attempt)
        {
            if(::connect(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0) { connected=true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if(!connected) { throw std::runtime_error("history test connection failed"); }
        const std::string request=method+" "+path+" HTTP/1.1\r\nHost: x\r\nConnection: close\r\nX-Test-User: "+
            (stranger ? "8" : "7")+"\r\nContent-Type: application/json\r\nContent-Length: "+std::to_string(body.size())+"\r\n\r\n"+body;
        size_t cursor=0;
        while(cursor<request.size()) { const auto count=::send(fd,request.data()+cursor,request.size()-cursor,MSG_NOSIGNAL); if(count<=0) { throw std::runtime_error("history test send failed"); } cursor+=count; }
        std::string response; char buffer[4096];
        for(;;) { const auto count=::recv(fd,buffer,sizeof(buffer),0); if(count<=0) { break; } response.append(buffer,count); }
        return response;
    }
    Json Body(const std::string& response)
    {
        const auto end=response.find("\r\n\r\n"); if(end==std::string::npos) { throw std::runtime_error("history test missing HTTP headers"); }
        return Json::parse(response.substr(end+4));
    }
    std::unique_ptr<EventLoopThread> loop_thread_;
    EventLoop* loop_{nullptr};
    std::shared_ptr<http::HttpServer> server_;
    std::shared_ptr<InteractionHistoryHandler> handler_;
    uint16_t port_{0};
    std::string record_;
};

// 思路：正常 JSON VO 必须隐藏 object key/location/path，详情提供受鉴权的 proxy URL。
// 示例：GET session/records/detail 返回 record UUID 与 body refs，不返回 wire_object_id。
TEST_F(HistoryWebTest, JsonRoutesExposeProxyMetadataWithoutStorageInternals)
{
    const auto sessions=Request("GET","/api/projects/12/interaction-sessions");
    ASSERT_NE(sessions.find("200 OK"),std::string::npos); EXPECT_EQ(Body(sessions)["data"]["content_delivery"],"proxy");
    const auto response=Request("GET","/api/interaction-sessions/"+session_.id+"/records/"+record_);
    ASSERT_NE(response.find("200 OK"),std::string::npos);
    const auto data=Body(response)["data"]; EXPECT_EQ(data["record_id"],record_);
    EXPECT_EQ(data["content_delivery"],"proxy"); EXPECT_FALSE(data.contains("wire_object_id"));
    EXPECT_EQ(response.find("storage_location_id"),std::string::npos); EXPECT_EQ(response.find("object_key"),std::string::npos);
    EXPECT_FALSE(data["payload_refs"].empty());
}

// 思路：猜测正确 UUID 也不能跨用户读取，且 record/session 路径关系再次复核。
// 示例：user8 请求 user7 的 detail/raw/payload 均 403；同 owner 另一个 session 路径返回 404。
TEST_F(HistoryWebTest, HttpAuthorizationChecksActualRecordAndPayloadOwnership)
{
    const auto detail=repo_->GetDetail(record_).val;
    const std::string prefix="/api/interaction-sessions/"+session_.id+"/records/"+record_;
    EXPECT_NE(Request("GET",prefix,{},true).find("403 Forbidden"),std::string::npos);
    EXPECT_NE(Request("GET","/api/interaction-history/records/"+record_+"/request",{},true).find("403 Forbidden"),std::string::npos);
    EXPECT_NE(Request("GET","/api/interaction-payloads/"+detail.payload_refs.front().id+"/content",{},true).find("403 Forbidden"),std::string::npos);
    HistorySession other=session_; other.id=GenerateUuidV7(); other.project_id=13; other.used_bytes=0; other.used_records=0;
    ASSERT_TRUE(repo_->OpenSession(other).ok());
    // user7 的其他 session 不授权时同样先 403，不暴露其真实记录归属。
    EXPECT_NE(Request("GET","/api/interaction-sessions/"+other.id+"/records/"+record_).find("403 Forbidden"),std::string::npos);
    EXPECT_NE(Request("GET","/api/admin/interaction-history/capacity").find("403 Forbidden"),std::string::npos);
}

// 思路：下载不能物化进 HttpResponse body；实际流返回完整数据与固定安全头，HEAD 不读取正文。
// 示例：3 字节 raw 下载 body 长度=3，HEAD Content-Length=3 但 header 后为空。
TEST_F(HistoryWebTest, ContentRoutesUseFiniteStreamWithSafeHeadersAndHead)
{
    const auto path="/api/interaction-history/records/"+record_+"/request";
    const auto response=Request("GET",path); ASSERT_NE(response.find("200 OK"),std::string::npos);
    EXPECT_NE(response.find("Content-Length: 3\r\n"),std::string::npos);
    EXPECT_NE(response.find("Content-Disposition: attachment;"),std::string::npos);
    EXPECT_NE(response.find("X-Content-Type-Options: nosniff"),std::string::npos);
    EXPECT_NE(response.find("Cache-Control: no-store"),std::string::npos);
    const auto end=response.find("\r\n\r\n"); ASSERT_NE(end,std::string::npos); EXPECT_EQ(response.size()-end-4,3U);
    const auto head=Request("HEAD",path); ASSERT_NE(head.find("200 OK"),std::string::npos);
    EXPECT_NE(head.find("Content-Length: 3\r\n"),std::string::npos);
    EXPECT_EQ(head.size(),head.find("\r\n\r\n")+4);
}

// 思路：路由值、复合游标和导出模式验证必须在调用后端前明确失败。
// 示例：cursor_time 没有 cursor_id→400；recording 导出→409；非法 UUID→400。
TEST_F(HistoryWebTest, InvalidQueriesAndUnstableExportReturnExplicitHttpErrors)
{
    const auto root="/api/interaction-sessions/"+session_.id;
    EXPECT_NE(Request("GET",root+"/records?cursor_time=123").find("400 Bad Request"),std::string::npos);
    EXPECT_NE(Request("GET",root+"/records?limit=101").find("400 Bad Request"),std::string::npos);
    EXPECT_NE(Request("GET","/api/interaction-sessions/not-a-uuid").find("400 Bad Request"),std::string::npos);
    const auto request=Json({{"selection",{{"mode","record_ids"},{"record_ids",Json::array({record_})}}}}).dump();
    EXPECT_NE(Request("POST",root+"/exports",request).find("409 Conflict"),std::string::npos);
    const auto invalid=Json({{"selection",{{"mode","record_ids"},{"record_ids",Json::array({record_})},{"filter",Json::object()}}}}).dump();
    EXPECT_NE(Request("POST",root+"/exports",invalid).find("400 Bad Request"),std::string::npos);
}

// 思路：暂停/恢复/通知对外契约为扁平字段，并能从返回状态确认操作结果。
// 示例：POST pause→state=paused，summary.sessions[] 有 session_id/draining 而没有内嵌 session。
TEST_F(HistoryWebTest, ControlAndSummaryRoutesReturnFlatState)
{
    EXPECT_NE(Request("GET","/api/admin/interaction-history/metrics").find("403 Forbidden"),std::string::npos);
    const auto root="/api/interaction-sessions/"+session_.id;
    auto paused=Request("POST",root+"/pause"); ASSERT_NE(paused.find("200 OK"),std::string::npos);
    EXPECT_EQ(Body(paused)["data"]["state"],"paused");
    auto summary=Request("GET","/api/notifications/summary?after_event_id=0");
    const auto data=Body(summary)["data"]; ASSERT_FALSE(data["sessions"].empty());
    EXPECT_EQ(data["sessions"][0]["session_id"],session_.id); EXPECT_FALSE(data["sessions"][0].contains("session"));
    EXPECT_TRUE(data["sessions"][0].contains("draining")); EXPECT_TRUE(data["capacity"].contains("used_bytes"));
    auto resumed=Request("POST",root+"/resume"); EXPECT_EQ(Body(resumed)["data"]["state"],"recording");
}

} // namespace
