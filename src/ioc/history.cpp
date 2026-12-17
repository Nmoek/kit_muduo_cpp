/** @brief SQLite/local 历史后端装配与环境参数校验。 */
#include "ioc/history.h"
#include "repository/history_repository.h"
#include "dao/history/sqlite_history_dao.h"
#include "dao/sqlite_orm_pool.h"
#include "dao/local_object_storage.h"
#include "service/svc_project.h"
#include "web/web_common.h"
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
namespace kit_app {
namespace {
std::string Env(const char* name,std::string fallback)
{ const auto* value=std::getenv(name); return value && *value ? std::string(value) : std::move(fallback); }
int64_t Number(const char* name,int64_t fallback,int64_t maximum=INT64_MAX)
{
    const auto value=Env(name,std::to_string(fallback)); int64_t parsed=0;
    const auto result=std::from_chars(value.data(),value.data()+value.size(),parsed);
    if(result.ec!=std::errc{} || result.ptr!=value.data()+value.size() || parsed<=0 || parsed>maximum)
    { throw std::invalid_argument(std::string("invalid history setting: ")+name); }
    return parsed;
}
void Directory(const std::filesystem::path& path)
{
    if(!path.is_absolute()) { throw std::invalid_argument("history paths must be absolute"); }
    std::filesystem::path cursor="/";
    for(const auto& item:path.relative_path())
    {
        if(item=="..") { throw std::invalid_argument("history paths cannot contain parent traversal"); }
        if(item==".") { continue; }
        cursor/=item;
        if(::mkdir(cursor.c_str(),0700)!=0 && errno!=EEXIST) { throw std::runtime_error("cannot create history directory"); }
        struct stat info{};
        if(::lstat(cursor.c_str(),&info)!=0 || !S_ISDIR(info.st_mode)) { throw std::invalid_argument("history path contains non-directory or symlink"); }
    }
    struct stat info{};
    if(::lstat(path.c_str(),&info)!=0 || info.st_uid!=::geteuid() || (info.st_mode&(S_IWGRP|S_IWOTH)))
    { throw std::invalid_argument("history root owner/permissions invalid"); }
}
}
HistoryComponents InitHistory(std::shared_ptr<kit_domain::ProjectSvcInterface> projects)
{
    using namespace kit_domain;
    if(Env("KIT_HISTORY_BACKEND","sqlite_local")!="sqlite_local"
       || Env("KIT_HISTORY_CONTENT_DELIVERY","proxy")!="proxy")
    { throw std::invalid_argument("this build supports sqlite_local history and proxy delivery"); }
    const auto base=std::filesystem::absolute("history");
    const std::filesystem::path db_path=Env("KIT_HISTORY_DB_PATH",(base/"history.sqlite").string());
    const std::filesystem::path root=db_path.parent_path();
    if(!db_path.is_absolute()) { throw std::invalid_argument("history database path must be absolute"); }
    Directory(root);
    struct stat existing{};
    if(::lstat(db_path.c_str(),&existing)==0 && (!S_ISREG(existing.st_mode) || existing.st_uid!=::geteuid()))
    { throw std::invalid_argument("history database must be an owned regular file"); }
    const auto config_db=std::filesystem::absolute(Env("KIT_CONFIG_DB_PATH","kit.sqlite"));
    if(std::filesystem::weakly_canonical(config_db)==std::filesystem::weakly_canonical(db_path))
    { throw std::invalid_argument("history and configuration databases must be separate"); }
    kit_dao::SqliteOrmPoolConfig pool_config; pool_config.path=db_path; pool_config.pool_capacity=4;
    pool_config.sync_schema=false; pool_config.busy_timeout_ms=3000; pool_config.synchronous=1;
    auto pool=std::make_shared<kit_dao::SqliteOrmPool>(pool_config);
    auto dao=std::make_shared<kit_dao::SqliteOrmHistoryDao>(pool);
    const auto raw_root=Env("KIT_HISTORY_OBJECT_ROOT",(root/"objects").string());
    const auto export_root=Env("KIT_HISTORY_EXPORT_ROOT",(root/"exports").string());
    const auto temp_root=Env("KIT_HISTORY_TEMP_ROOT",(root/"tmp").string());
    Directory(raw_root); Directory(export_root); Directory(temp_root);
    // 容量探针覆盖 DB/WAL、对象与归档；统一在 history 根目录的同一 volume 内。
    for(const auto& directory:{raw_root,export_root,temp_root})
    {
        const auto relative=std::filesystem::path(directory).lexically_relative(root);
        if(relative.empty() || *relative.begin()=="..") { throw std::invalid_argument("history data directories must be inside history database root"); }
        struct stat root_stat{},child_stat{};
        if(::stat(root.c_str(),&root_stat)!=0 || ::stat(directory.c_str(),&child_stat)!=0 || root_stat.st_dev!=child_stat.st_dev)
        { throw std::invalid_argument("history directories must share a filesystem"); }
    }
    auto raw=std::make_shared<kit_dao::LocalInteractionObjectStorage>(kit_dao::LocalInteractionObjectStorage::Config{
        "local-history-raw",raw_root,temp_root});
    auto exports=std::make_shared<kit_dao::LocalInteractionObjectStorage>(kit_dao::LocalInteractionObjectStorage::Config{
        "local-history-export",export_root,temp_root});
    HistoryRepositoryConfig repository_config; repository_config.temp_root=temp_root; repository_config.capacity_root=root;
    repository_config.global_capacity_bytes=Number("KIT_HISTORY_GLOBAL_CAPACITY_BYTES",InteractionHistoryLimits::kGlobalCapacityBytes);
    repository_config.export_max_bytes=Number("KIT_HISTORY_EXPORT_MAX_BYTES",InteractionHistoryLimits::kMaxExportUncompressedBytes,InteractionHistoryLimits::kMaxExportUncompressedBytes);
    repository_config.export_max_records=Number("KIT_HISTORY_EXPORT_MAX_RECORDS",InteractionHistoryLimits::kMaxExportSnapshotRecords,InteractionHistoryLimits::kMaxExportSnapshotRecords);
    repository_config.export_zstd_level=Number("KIT_HISTORY_EXPORT_ZSTD_LEVEL",3,22);
    if(Number("KIT_HISTORY_EXPORT_CONCURRENCY",1)!=1) { throw std::invalid_argument("sqlite_local currently executes one export at a time"); }
    auto repo=std::make_shared<HistoryRepository>(dao,raw,exports,repository_config);
    HistoryServiceConfig service_config;
    service_config.session_quota_bytes=Number("KIT_HISTORY_SESSION_QUOTA_BYTES",InteractionHistoryLimits::kSessionQuotaBytes);
    service_config.session_quota_records=Number("KIT_HISTORY_SESSION_QUOTA_RECORDS",InteractionHistoryLimits::kSessionQuotaRecords);
    service_config.user_sealed_quota_bytes=Number("KIT_HISTORY_USER_SEALED_QUOTA_BYTES",InteractionHistoryLimits::kUserSealedQuotaBytes);
    service_config.export_ttl_seconds=Number("KIT_HISTORY_EXPORT_TTL_SECONDS",3600,INT32_MAX/1000);
    HistoryComponents components;
    components.service=std::make_shared<HistoryService>(repo,service_config,[projects](auto ctx,int64_t project,bool admin) {
        return CheckProjectAccess(ctx,projects.get(),project,false,admin);
    });
    components.service->setProjectNameResolver([projects](auto ctx,int64_t id) { return projects->GetById(ctx,id).m_name; });
    std::weak_ptr<HistoryService> weak=components.service;
    HistoryCaptureSinkConfig capture_config;
    capture_config.queue_max_records=Number("KIT_HISTORY_QUEUE_MAX_RECORDS",512,65536);
    capture_config.queue_max_bytes=Number("KIT_HISTORY_QUEUE_MAX_BYTES",512ULL<<20);
    components.capture=std::make_shared<HistoryCaptureSink>(capture_config,[weak](HistoryInteraction&& record) {
        if(auto service=weak.lock()) { return service->AcceptInteraction(std::move(record)); }
        return HistoryWriteResult{{HistoryErrorCode::kUnavailable,"history service unavailable"},std::nullopt};
    },[weak](const HistoryDropBatch& batch) {
        if(auto service=weak.lock()) { return service->RecordDrop(batch); }
        return HistoryResult<void>{{HistoryErrorCode::kUnavailable,"history service unavailable"}};
    });
    components.service->AttachCaptureSink(components.capture);
    const auto started=components.service->Start();
    if(!started.ok()) { std::cerr << "history backend degraded: code=" << static_cast<int>(started.error.code) << '\n'; }
    return components;
}
} // namespace kit_app
