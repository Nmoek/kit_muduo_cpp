/** @brief 两遍读取、JSONL staging、libarchive ustar 和流式 zstd 归档。 */
#include "history_repository_internal.h"
#include "base/tar_writer.h"
#include "base/zstd_compression.h"
#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <sys/statvfs.h>
#include <unistd.h>

namespace kit_domain {
using namespace history_repo;
namespace {
using kit_muduo::Span;
uint64_t TarBytes(uint64_t size) { return 512 + ((size + 511) / 512) * 512; }
class StagingFile final: public kit_dao::ObjectInputStream
{
public:
    StagingFile(const std::string& root, const std::string& job, std::shared_ptr<StagingUsage> usage)
        :usage_(std::move(usage))
    {
        std::string path = root + "/export-" + job + "-XXXXXX";
        const int fd = ::mkstemp(path.data());
        if(fd < 0) { throw Failure(HistoryErrorCode::kStorageFailed, "cannot create export staging file"); }
        file_ = ::fdopen(fd, "w+b");
        // 匿名 staging 由 fd 持有；崩溃自动释放，绝不被超时 tmp 清理删除。
        const int removed = ::unlink(path.c_str());
        if(!file_ || removed != 0)
        {
            if(file_) { std::fclose(file_); } else { ::close(fd); }
            file_ = nullptr;
            throw Failure(HistoryErrorCode::kStorageFailed, "cannot initialize export staging file");
        }
        std::lock_guard<std::mutex> lock(usage_->mutex);
        usage_->files.emplace(fd,true);
    }
    ~StagingFile() override
    {
        if(file_)
        {
            std::lock_guard<std::mutex> lock(usage_->mutex);
            usage_->files.erase(::fileno(file_)); std::fclose(file_);
        }
    }
    void Write(const uint8_t* data, size_t length)
    {
        Require(!sealed_ && std::fwrite(data, 1, length, file_) == length,
            HistoryErrorCode::kStorageFailed, "export staging write failed");
        size_ += length; hash_.Update(data, length);
    }
    void Seal()
    {
        Require(std::fflush(file_) == 0, HistoryErrorCode::kStorageFailed, "export staging flush failed");
        digest_ = hash_.HexDigest();
        // 结束写入端并检查 close 错误，然后由独立读描述符重放到统一 Put。
        std::lock_guard<std::mutex> lock(usage_->mutex);
        const int old_fd = ::fileno(file_);
        const int read_fd = ::dup(old_fd);
        Require(read_fd >= 0, HistoryErrorCode::kStorageFailed, "cannot retain export staging reader");
        const int closed = std::fclose(file_); file_ = nullptr;
        usage_->files.erase(old_fd);
        if(closed != 0) { ::close(read_fd); throw Failure(HistoryErrorCode::kStorageFailed,"export staging close failed"); }
        file_ = ::fdopen(read_fd,"rb");
        if(!file_) { ::close(read_fd); throw Failure(HistoryErrorCode::kStorageFailed,"cannot open export staging reader"); }
        usage_->files.emplace(read_fd,true);
        sealed_ = true; Rewind();
    }
    size_t Read(uint8_t* dst, size_t len) override
    {
        Require(sealed_, HistoryErrorCode::kInternalError, "export staging is not sealed");
        const size_t count = std::fread(dst, 1, len, file_);
        Require(!std::ferror(file_), HistoryErrorCode::kStorageFailed, "export staging read failed");
        return count;
    }
    void Rewind() override
    {
        Require(::fseeko(file_, 0, SEEK_SET) == 0, HistoryErrorCode::kStorageFailed, "export staging rewind failed");
        std::clearerr(file_);
    }
    uint64_t TotalSize() const override { return size_; }
    const std::string& Digest() const { return digest_; }
private:
    std::shared_ptr<StagingUsage> usage_;
    FILE* file_{nullptr};
    uint64_t size_{0};
    kit_muduo::Sha256Stream hash_;
    std::string digest_;
    bool sealed_{false};
};
Json PayloadJson(const kit_dao::HistoryPayloadRef& stored)
{
    const auto ref = FromRow(stored);
    const char* side = ref.side == HistorySide::kResponse ? "response" : "request";
    Json json = {{"payload_ref_id",ref.id},{"side",side},
        {"ref_kind",ref.ref_kind == HistoryPayloadRefKind::kWholeBody ? "whole_body" : "multipart_part"},
        {"ranges",ref.ranges},{"size_bytes",ref.size_bytes},{"content_kind",ref.content_kind},
        {"parse_state",ref.parse_state == HistoryPayloadParseState::kOk ? "ok" :
            ref.parse_state == HistoryPayloadParseState::kFailed ? "failed" :
            ref.parse_state == HistoryPayloadParseState::kTruncated ? "truncated" : "not_parsed"},
        {"parse_error",ref.parse_error}};
    json["part_index"] = ref.part_index ? Json(*ref.part_index) : Json(nullptr);
    json["source_meta"] = ref.source_meta ? Json(*ref.source_meta) : Json(nullptr);
    return json;
}
Json RecordJson(const kit_dao::HistoryInteraction& row, const std::vector<kit_dao::HistoryPayloadRef>& refs)
{
    Json json = {{"record_id",row.id},{"session_id",row.session_id},{"project_id",row.project_id},
        {"protocol_id",row.protocol_id},{"scope",static_cast<InteractionScope>(row.scope)},
        {"protocol_type",static_cast<ProtocolType>(row.protocol_type)}, {"result",static_cast<InteractionResult>(row.result)},
        {"request_received_ms",row.request_received_ms},{"peer_ip",row.peer_ip},{"error_message",row.error_message}};
    json["response_queued_ms"] = row.response_queued_ms ? Json(*row.response_queued_ms) : Json(nullptr);
    json["duration_ms"] = row.duration_ms ? Json(*row.duration_ms) : Json(nullptr);
    json["peer_port"] = row.peer_port ? Json(*row.peer_port) : Json(nullptr);
    for(const bool response : {false,true})
    {
        const int64_t length = response ? row.response_length : row.request_length;
        const char* name = response ? "response" : "request";
        json[name] = {{"path",length ? Json("raw/"+row.id+'/'+name+".bin") : Json(nullptr)}, {"length",length}};
    }
    json["payload_refs"] = Json::array();
    for(const auto& ref : refs) { json["payload_refs"].push_back(PayloadJson(ref)); }
    if(row.protocol_meta_json) { json["protocol_meta"] = Json::parse(*row.protocol_meta_json); }
    return json;
}
struct Member
{
    std::string record_id;
    std::string path;
    uint64_t size{0};
    std::string sha256;
};
void ReadExact(HistoryContentReader& reader, uint64_t size,
    const std::function<void(const uint8_t*,size_t)>& consume)
{
    std::vector<uint8_t> block(1 << 20);
    uint64_t received = 0;
    while(received < size)
    {
        const size_t count = reader.Read(block.data(), std::min<uint64_t>(block.size(), size - received));
        Require(count > 0 && count <= size - received, HistoryErrorCode::kStorageFailed, "history export source ended early");
        consume(block.data(),count); received += count;
    }
}
}
HistoryObjectId HistoryRepository::Impl::Export(const HistoryExportJob& requested)
{
    Uuid(requested.id);
    const auto job = dao->GetExportJobById(requested.id);
    Require(job && job->state == 2, HistoryErrorCode::kConflict, "export job must be running");
    // 重启后先复用已发布 artifact，不能覆盖同 key 或先生成第二个对象。
    if(const auto previous = dao->GetArtifactByJob(job->id))
    {
        if(previous->state == 1 || previous->state == 2)
        {
            const auto stat = Storage(*previous).Stat(previous->object_key);
            if(stat)
            {
                auto lease = AcquireReader(readers, previous->id); Verify(*previous);
                Require(dao->MarkArtifactReady(previous->id,previous->expected_size_bytes,previous->expected_sha256,
                    kit_muduo::TimeStamp::NowMs()),HistoryErrorCode::kConflict,"recovered artifact could not become ready");
                return previous->id;
            }
        }
        // 有 pending 元数据但尚未发布时允许重建；摘要/长度必须与原预期一致。
        Require(previous->state == 1 && !Storage(*previous).Stat(previous->object_key),
            HistoryErrorCode::kStorageFailed,"existing export artifact is unusable");
    }
    const auto session = dao->GetSessionById(job->source_session_id);
    Require(session && session->state != 1, HistoryErrorCode::kConflict,"export source session is not stable");
    const auto open_bundle = [&](const kit_dao::HistoryInteraction& record, const kit_dao::HistoryObject& object) {
        const auto stat = Storage(object).Stat(object.object_key);
        if(!stat || stat->size_bytes != static_cast<uint64_t>(object.expected_size_bytes))
        {
            dao->MarkObjectFailed(object.id,"export source missing or wrong size",kit_muduo::TimeStamp::NowMs());
            throw Failure(HistoryErrorCode::kStorageFailed,"history export source unavailable");
        }
        return Open(object,record.bundle_size_bytes ? std::vector<kit_muduo::ByteRange>{{0,static_cast<uint64_t>(record.bundle_size_bytes)}}
            : std::vector<kit_muduo::ByteRange>{},record.id+".wire",false);
    };
    Require(job->record_count > 0 && job->record_count <= config.export_max_records
        && job->logical_size_bytes <= static_cast<int64_t>(config.export_max_bytes),
        HistoryErrorCode::kOverLimit,"history export exceeds configured limits");
    // JSONL、压缩文件、Put 临时副本同时存在的保守空间界。
    struct statvfs disk{};
    Require(::statvfs(config.temp_root.c_str(),&disk)==0,HistoryErrorCode::kUnavailable,"cannot inspect export staging capacity");
    const uint64_t available=static_cast<uint64_t>(disk.f_bavail)*disk.f_frsize;
    const uint64_t reserve=std::max<uint64_t>(1ULL<<30,static_cast<uint64_t>(disk.f_blocks)*disk.f_frsize/5);
    const uint64_t peak=config.export_max_bytes*3 + (64ULL<<20);
    Require(available >= reserve && peak <= available-reserve,HistoryErrorCode::kQuotaExceeded,"insufficient temporary space for history export");
    auto jsonl=std::make_shared<StagingFile>(config.temp_root,job->id,staging);
    std::vector<Member> members;
    uint64_t tar_bytes=1024;
    uint64_t logical=0;
    int32_t ordinal=0;
    for(;;)
    {
        const auto ids=dao->ListExportJobRecords(job->id,ordinal,100);
        if(ids.empty()) { break; }
        for(const auto& id:ids)
        {
            const auto record=Record(id);
            Require(record.session_id==job->source_session_id,HistoryErrorCode::kStorageFailed,"export snapshot session mismatch");
            const auto object=Object(record.wire_object_id);
            Require(object.expected_size_bytes==record.bundle_size_bytes,HistoryErrorCode::kStorageFailed,"export source layout mismatch");
            auto content=open_bundle(record,object);
            kit_muduo::Sha256Stream full_hash,request_hash,response_hash;
            ReadExact(*content.reader,record.request_length,[&](const uint8_t* data,size_t size) { full_hash.Update(data,size); request_hash.Update(data,size); });
            ReadExact(*content.reader,record.response_length,[&](const uint8_t* data,size_t size) { full_hash.Update(data,size); response_hash.Update(data,size); });
            if(full_hash.HexDigest()!=object.expected_sha256)
            {
                dao->MarkObjectFailed(object.id,"export source integrity failed",kit_muduo::TimeStamp::NowMs());
                throw Failure(HistoryErrorCode::kStorageFailed,"history export source is corrupt");
            }
            const auto add_member=[&](const char* name,uint64_t size,const std::string& sha) {
                if(!size) { return; }
                members.push_back({id,"raw/"+id+'/'+name+".bin",size,sha}); tar_bytes+=TarBytes(size);
            };
            add_member("request",record.request_length,request_hash.HexDigest());
            add_member("response",record.response_length,response_hash.HexDigest());
            auto line=RecordJson(record,dao->ListPayloadRefs(id)).dump();
            Require(line.size()+1<=InteractionHistoryLimits::kMaxExportJsonlLineBytes,HistoryErrorCode::kOverLimit,"export record metadata exceeds JSONL limit");
            line+='\n';
            Require(jsonl->TotalSize()+line.size()<=config.export_max_bytes,HistoryErrorCode::kOverLimit,"export JSONL exceeds archive limit");
            jsonl->Write(reinterpret_cast<const uint8_t*>(line.data()),line.size());
            logical+=record.bundle_size_bytes; ++ordinal;
        }
    }
    Require(ordinal==job->record_count && logical==static_cast<uint64_t>(job->logical_size_bytes),HistoryErrorCode::kStorageFailed,"history export snapshot size mismatch");
    jsonl->Seal();
    const int64_t exported_at=job->created_at_ms; // 恢复重建使用稳定时间，保证相同 key/摘要可幂等发布。
    Require(job->archive_snapshot_json.has_value(),HistoryErrorCode::kStorageFailed,"archive metadata snapshot is missing");
    const auto snapshot=Json::parse(*job->archive_snapshot_json);
    Json manifest={{"format_version",1},{"archive_format","tar+zstd"},{"generator","kit-protocol-test-platform"},
        {"exported_at_ms",exported_at},{"session",snapshot.at("session")},
        {"selection",{{"mode",job->selection_mode==1 ? "record_ids" : "filter"},{"record_count",ordinal},{"logical_size_bytes",logical}}},
        {"gaps",snapshot.at("gaps")},{"members",Json::array()}};
    manifest["members"].push_back({{"path","records.jsonl"},{"size_bytes",jsonl->TotalSize()},{"sha256",jsonl->Digest()}});
    for(const auto& member:members) { manifest["members"].push_back({{"path",member.path},{"size_bytes",member.size},{"sha256",member.sha256}}); }
    const auto manifest_text=manifest.dump();
    Require(manifest_text.size()<=(32ULL<<20),HistoryErrorCode::kOverLimit,"history export manifest exceeds limit");
    tar_bytes+=TarBytes(jsonl->TotalSize())+TarBytes(manifest_text.size());
    Require(tar_bytes<=config.export_max_bytes,HistoryErrorCode::kOverLimit,"history archive headers and metadata exceed uncompressed limit");
    auto compressed=std::make_shared<StagingFile>(config.temp_root,job->id,staging);
    kit_muduo::ZstdCodecOptions options; options.compression_level=config.export_zstd_level; options.compression_checksum=true;
    kit_muduo::ZstdCompressionCodec codec(options); auto compressor=codec.createCompressor();
    const kit_muduo::CompressionCallback output=[&](Span<const uint8_t> bytes) {
        compressed->Write(bytes.data(),bytes.size()); return kit_muduo::CompressionCallbackResult::Ok();
    };
    kit_muduo::TarWriter tar([&](Span<const uint8_t> bytes) { return compressor->write(bytes,output).ok(); });
    const auto begin=[&](const std::string& path,uint64_t size) {
        Require(tar.BeginEntry(path,size,exported_at/1000),HistoryErrorCode::kStorageFailed,"history tar member start failed");
    };
    const auto data=[&](const uint8_t* bytes,size_t size) {
        Require(tar.WriteData({bytes,size}),HistoryErrorCode::kStorageFailed,"history tar write failed");
    };
    const auto end=[&] { Require(tar.EndEntry(),HistoryErrorCode::kStorageFailed,"history tar member close failed"); };
    begin("manifest.json",manifest_text.size()); data(reinterpret_cast<const uint8_t*>(manifest_text.data()),manifest_text.size()); end();
    begin("records.jsonl",jsonl->TotalSize());
    std::vector<uint8_t> block(1<<20);
    for(size_t n=jsonl->Read(block.data(),block.size());n;n=jsonl->Read(block.data(),block.size())) { data(block.data(),n); }
    end();
    // 正式归档一条 bundle 只打开一次，依次写 request/response 并复核 side SHA。
    size_t member_index=0;
    for(int32_t offset=0;offset<ordinal;)
    {
        const auto ids=dao->ListExportJobRecords(job->id,offset,100);
        Require(!ids.empty(),HistoryErrorCode::kStorageFailed,"history export snapshot disappeared");
        for(const auto& id:ids)
        {
            const auto record=Record(id); const auto object=Object(record.wire_object_id);
            auto content=open_bundle(record,object);
            for(const uint64_t length:{static_cast<uint64_t>(record.request_length),static_cast<uint64_t>(record.response_length)})
            {
                if(!length) { continue; }
                Require(member_index<members.size(),HistoryErrorCode::kInternalError,"export member index mismatch");
                const auto& member=members[member_index++];
                Require(member.record_id==id && member.size==length,HistoryErrorCode::kStorageFailed,"export member identity mismatch");
                begin(member.path,length); kit_muduo::Sha256Stream hash;
                ReadExact(*content.reader,length,[&](const uint8_t* bytes,size_t size) { hash.Update(bytes,size); data(bytes,size); });
                if(hash.HexDigest()!=member.sha256)
                {
                    dao->MarkObjectFailed(object.id,"export source changed during archive",kit_muduo::TimeStamp::NowMs());
                    throw Failure(HistoryErrorCode::kStorageFailed,"history export source changed");
                }
                end();
            }
            ++offset;
        }
    }
    Require(tar.Finish(),HistoryErrorCode::kStorageFailed,"history tar finalization failed");
    Require(compressor->finish(output).ok(),HistoryErrorCode::kStorageFailed,"history zstd finalization failed");
    compressed->Seal();
    kit_dao::HistoryObject artifact;
    if(const auto previous=dao->GetArtifactByJob(job->id)) { artifact=*previous; }
    else
    {
        artifact.id=kit_muduo::GenerateUuidV7(); artifact.object_kind=2; artifact.state=1;
        artifact.storage_location_id=exports->StorageLocationId();
        artifact.object_key="exports/"+std::to_string(job->created_by)+'/'+job->id+".tar.zst";
        artifact.export_job_id=job->id; artifact.created_at_ms=artifact.updated_at_ms=job->created_at_ms;
        artifact.expected_size_bytes=compressed->TotalSize(); artifact.expected_sha256=compressed->Digest();
    }
    Require(artifact.expected_size_bytes==static_cast<int64_t>(compressed->TotalSize()) && artifact.expected_sha256==compressed->Digest(),
        HistoryErrorCode::kStorageFailed,"rebuilt history artifact differs from immutable pending object");
    Require(dao->InsertArtifactPending(artifact),HistoryErrorCode::kConflict,"export artifact pending publication rejected");
    { const auto duration=object_write_latency.Measure();
      exports->Put({artifact.object_key,compressed,compressed->TotalSize(),compressed->Digest()}); }
    Require(dao->MarkArtifactReady(artifact.id,artifact.expected_size_bytes,artifact.expected_sha256,kit_muduo::TimeStamp::NowMs()),
        HistoryErrorCode::kUnavailable,"published export artifact requires recovery");
    return artifact.id;
}
} // namespace kit_domain
