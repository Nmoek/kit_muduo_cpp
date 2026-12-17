#ifndef __KIT_HISTORY_REPOSITORY_INTERNAL_H__
#define __KIT_HISTORY_REPOSITORY_INTERNAL_H__
#include "repository/history_repository.h"
#include "history_conversion.h"
#include "base/sha256.h"
#include "base/time_stamp.h"
#include <map>
#include <mutex>
#include <stdexcept>
#include <type_traits>

namespace kit_domain::history_repo {
class Failure: public std::runtime_error
{
public:
    Failure(HistoryErrorCode code, std::string message):std::runtime_error(message), error{code, std::move(message)} { }
    HistoryError error;
};
inline void Require(bool condition, HistoryErrorCode code, const char* message)
{ if(!condition) { throw Failure(code, message); } }
inline void Uuid(const std::string& id)
{ Require(kit_muduo::IsCanonicalUuid(id), HistoryErrorCode::kInvalidArgument, "invalid canonical history UUID"); }
inline void ListLimit(int32_t limit)
{ Require(limit > 0 && limit <= InteractionHistoryLimits::kListMaxLimit, HistoryErrorCode::kInvalidArgument, "invalid history page limit"); }
template<class Fn> auto Call(Fn fn) -> HistoryResult<std::invoke_result_t<Fn>>
{
    using T = std::invoke_result_t<Fn>;
    HistoryResult<T> result;
    try
    {
        if constexpr(std::is_void_v<T>) { fn(); }
        else { result.val = fn(); }
    }
    catch(const Failure& error) { result.error = error.error; }
    catch(const std::invalid_argument&) { result.error = {HistoryErrorCode::kInvalidArgument, "invalid history operation"}; }
    catch(const std::exception&) { result.error = {HistoryErrorCode::kBackendError, "history backend operation failed"}; }
    return result;
}
struct StagingUsage
{
    std::mutex mutex;
    std::map<int, bool> files;
};
struct Readers
{
    std::mutex mutex;
    std::map<std::string, size_t> active;
};
inline std::shared_ptr<void> AcquireReader(const std::shared_ptr<Readers>& readers, const std::string& id)
{
    std::lock_guard<std::mutex> lock(readers->mutex);
    ++readers->active[id];
    return std::shared_ptr<void>(nullptr, [readers, id](void*) {
        std::lock_guard<std::mutex> lock(readers->mutex);
        auto it = readers->active.find(id);
        if(--it->second == 0) { readers->active.erase(it); }
    });
}
} // namespace kit_domain::history_repo

namespace kit_domain {
struct HistoryRepository::Impl
{
    std::shared_ptr<kit_dao::HistoryDaoInterface> dao;
    std::shared_ptr<kit_dao::InteractionObjectStorage> raw;
    std::shared_ptr<kit_dao::InteractionObjectStorage> exports;
    HistoryRepositoryConfig config;
    std::shared_ptr<history_repo::Readers> readers = std::make_shared<history_repo::Readers>();
    std::mutex reconcile_mutex;
    std::string reconcile_after;
    std::mutex capacity_mutex;
    HistoryCapacity capacity_cache;
    kit_muduo::LatencyHistogram object_write_latency,export_latency;
    std::atomic<uint64_t> orphan_tmp_deleted{0};
    std::shared_ptr<history_repo::StagingUsage> staging = std::make_shared<history_repo::StagingUsage>();

    kit_dao::InteractionObjectStorage& Storage(const kit_dao::HistoryObject& object);
    kit_dao::HistoryObject Object(const std::string& id, bool require_ready = true);
    kit_dao::HistoryInteraction Record(const std::string& id);
    void Verify(const kit_dao::HistoryObject& object);
    HistoryContent Open(const kit_dao::HistoryObject& object, std::vector<kit_muduo::ByteRange> ranges,
        std::string download_name, bool verify = true);
    HistoryCapacity ProbeCapacity();
    HistoryObjectId Export(const HistoryExportJob& job);
};
} // namespace kit_domain
#endif
