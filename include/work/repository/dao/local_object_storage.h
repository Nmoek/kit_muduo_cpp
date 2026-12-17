/**
 * @file local_object_storage.h
 * @brief 不可变本地历史对象存储
 * @author Kewin Li
 */
#ifndef __KIT_LOCAL_OBJECT_STORAGE_H__
#define __KIT_LOCAL_OBJECT_STORAGE_H__

#include "base/noncopyable.h"
#include "dao/object_storage.h"

namespace kit_dao {

class LocalInteractionObjectStorage final: kit_muduo::Noncopyable,
                                           public InteractionObjectStorage
{
public:
    struct Config
    {
        std::string storage_location_id;
        std::string object_root;
        std::string temp_root;
        size_t chunk_bytes{1 << 20};
    };

    explicit LocalInteractionObjectStorage(Config config);
    ~LocalInteractionObjectStorage() override;
    ObjectPutResult Put(const ObjectPutRequest& request) override;
    std::unique_ptr<ObjectReadStream> OpenRead(
        const std::string& key, ObjectReadRange range) override;
    std::optional<ObjectStat> Stat(const std::string& key) override;
    void Delete(const std::string& key) override;
    const std::string& StorageLocationId() const override;
    int32_t SweepStaleTemp(int64_t older_than_ms) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kit_dao
#endif // __KIT_LOCAL_OBJECT_STORAGE_H__
