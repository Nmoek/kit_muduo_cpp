#ifndef __KIT_HISTORY_OBJECT_STORAGE_H__
#define __KIT_HISTORY_OBJECT_STORAGE_H__

#include "domain/history/history.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace kit_dao {

class ObjectInputStream
{
public:
    virtual ~ObjectInputStream() = default;
    virtual size_t Read(uint8_t* dst, size_t len) = 0;
    virtual uint64_t TotalSize() const = 0;
    virtual void Rewind() = 0;
};

/// @brief length 为空表示读到对象末尾；length=0 表示明确的空区间。
struct ObjectReadRange
{
    uint64_t offset{0};
    std::optional<uint64_t> length;
};

class ObjectReadStream
{
public:
    virtual ~ObjectReadStream() = default;
    virtual size_t Read(uint8_t* dst, size_t len) = 0;
    virtual uint64_t RangeSize() const = 0;
};

struct ObjectStat
{
    uint64_t size_bytes{0};
    /// @brief 可选 metadata 摘要，不代替对实际字节的校验。
    std::optional<std::string> sha256;
};

struct ObjectPutRequest
{
    std::string object_key;
    std::shared_ptr<ObjectInputStream> source;
    uint64_t expected_size{0};
    /// @brief 必填，上传前通过可重放源计算，64 字符小写 hex。
    std::string expected_sha256;
};

struct ObjectPutResult
{
    std::string object_key;
    uint64_t size_bytes{0};
    std::string sha256;
};

class InteractionObjectStorage
{
public:
    virtual ~InteractionObjectStorage() = default;
    virtual ObjectPutResult Put(const ObjectPutRequest& request) = 0;
    virtual std::unique_ptr<ObjectReadStream> OpenRead(
        const std::string& object_key, ObjectReadRange range) = 0;
    /// @brief 仅不存在返回 nullopt；权限/网络/I/O 故障均报错。
    virtual std::optional<ObjectStat> Stat(const std::string& object_key) = 0;
    /// @brief 不存在视为成功；其他删除失败抛异常。
    virtual void Delete(const std::string& object_key) = 0;
    virtual const std::string& StorageLocationId() const = 0;
    /// @brief 本地清孤儿 tmp；S3 清由本实现创建且已过期的未完成上传。
    virtual int32_t SweepStaleTemp(int64_t older_than_ms) = 0;
};

class WireCaptureInputStream final: public ObjectInputStream
{
public:
    explicit WireCaptureInputStream(kit_domain::InteractionWireCapture capture)
        :capture_(std::move(capture)) { }

    size_t Read(uint8_t* dst, size_t len) override;
    uint64_t TotalSize() const override { return capture_.bundleSize(); }
    void Rewind() override { cursor_ = 0; }

private:
    kit_domain::InteractionWireCapture capture_;
    uint64_t cursor_{0};
};

} // namespace kit_dao
#endif // __KIT_HISTORY_OBJECT_STORAGE_H__
