/**
 * @file shared_bytes.h
 * @brief 共享只读字节及其区间
 * @author Kewin Li
 * @version 1.0
 * @date 2026-12-07
 * @copyright Copyright (c) 2026 Kewin Li
 */
#ifndef __KIT_SHARED_BYTES_H__
#define __KIT_SHARED_BYTES_H__

#include "base/noncopyable.h"
#include "nlohmann/json.hpp"

#include <cstdint>
#include <iterator>
#include <functional>
#include <memory>
#include <vector>

namespace kit_muduo {

/**
 * @brief 字节区间
 *
 * offset 的基准由使用方约定：
 *  - 描述 payload 时，基准是该 side 的起点（见 §A.8）
 *  - 描述 bundle 布局时，基准是 bundle 起点
 */
struct ByteRange
{
    uint64_t offset{0};
    uint64_t length{0};

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(ByteRange, offset, length)
};

/**
 * @brief 共享只读字节
 *
 * 内容构造后不可变，引用计数原子，可跨线程共享读取。
 * 只能由 FreezeSharedBytes() 创建，保证"创建即冻结"。
 */
class SharedBytes: Noncopyable
{
public:
    using Ptr = std::shared_ptr<const SharedBytes>;

    const uint8_t* data() const noexcept { return bytes_.data(); }
    size_t size() const noexcept { return bytes_.size(); }
    size_t retainedBytes() const noexcept { return bytes_.capacity(); }
    bool empty() const noexcept { return bytes_.empty(); }

    /// @brief 便于和既有以 char 为单位的接口对接
    const char* charData() const noexcept
    {
        return reinterpret_cast<const char*>(bytes_.data());
    }

    /// @brief 全局共享的空实例，避免为"无 body"场景反复分配
    static Ptr Empty();

private:
    friend std::shared_ptr<const SharedBytes> FreezeSharedBytes(std::vector<uint8_t>&& bytes);
    explicit SharedBytes(std::vector<uint8_t>&& bytes) noexcept
        :bytes_(std::move(bytes)) { }

    const std::vector<uint8_t> bytes_;
};

/**
 * @brief 把可写缓冲一次性冻结为共享只读
 *
 * 唯一构造入口，传入的 vector 被移动接管，不拷贝。
 * 调用后源 vector 不再用于访问原内容；调用方不保留可写指针或引用。需要复用源缓冲时显式 clear()。
 */
std::shared_ptr<const SharedBytes> FreezeSharedBytes(std::vector<uint8_t>&& bytes);

/**
 * @brief 共享字节上的只读区间
 *
 * 持有 owner，即使调用方只拿到视图，底层字节也不会被释放。
 */
struct SharedBytesView
{
    SharedBytes::Ptr owner;
    uint64_t offset{0};
    uint64_t length{0};

    bool valid() const noexcept
    {
        if(!owner) { return 0 == offset && 0 == length; }
        const uint64_t total = static_cast<uint64_t>(owner->size());
        return offset <= total && length <= total - offset;
    }

    const uint8_t* data() const noexcept
    {
        return (owner && !owner->empty() && valid()) ? owner->data() + offset : nullptr;
    }

    bool empty() const noexcept { return 0 == length; }
};

/** @brief 同一个不可变 owner 上的有序区间视图，不拼接完整 body。 */
class SharedByteRanges
{
public:
    using Ptr = std::shared_ptr<const SharedByteRanges>;
    SharedByteRanges(SharedBytes::Ptr owner, std::vector<ByteRange> ranges);
    static Ptr Whole(SharedBytes::Ptr owner);
    static Ptr FromBytes(std::vector<uint8_t> bytes);
    uint64_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    const SharedBytes::Ptr& owner() const noexcept { return owner_; }
    const std::vector<ByteRange>& ranges() const noexcept { return ranges_; }
    uint64_t retainedBytes() const noexcept;
    size_t Read(uint64_t offset, void* dst, size_t length) const;
    std::vector<uint8_t> Prefix(size_t limit) const;
    Ptr Slice(uint64_t offset, uint64_t length) const;
    void ForEach(const std::function<void(const uint8_t*, size_t)>& visitor) const;

    // multipart 的边界扫描共用现有解析器；迭代时跨 range 前进，不读取 framing。
    class Iterator
    {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = uint8_t;
        using difference_type = std::ptrdiff_t;
        using pointer = const uint8_t*;
        using reference = const uint8_t&;
        Iterator() = default;
        Iterator(const SharedByteRanges* view, uint64_t position);
        reference operator*() const;
        reference operator[](difference_type n) const { return *(*this + n); }
        Iterator& operator++();
        Iterator operator++(int) { auto old = *this; ++*this; return old; }
        Iterator& operator--() { return *this += -1; }
        Iterator operator--(int) { auto old = *this; --*this; return old; }
        Iterator& operator+=(difference_type n);
        Iterator& operator-=(difference_type n) { return *this += -n; }
        Iterator operator+(difference_type n) const { auto i = *this; i += n; return i; }
        Iterator operator-(difference_type n) const { auto i = *this; i -= n; return i; }
        difference_type operator-(const Iterator& other) const { return static_cast<difference_type>(position_) - static_cast<difference_type>(other.position_); }
        bool operator==(const Iterator& other) const { return view_ == other.view_ && position_ == other.position_; }
        bool operator!=(const Iterator& other) const { return !(*this == other); }
        bool operator<(const Iterator& other) const { return position_ < other.position_; }
        bool operator>(const Iterator& other) const { return other < *this; }
        bool operator<=(const Iterator& other) const { return !(other < *this); }
        bool operator>=(const Iterator& other) const { return !(*this < other); }
    private:
        const SharedByteRanges* view_{nullptr};
        uint64_t position_{0};
        size_t range_{0};
    };
    Iterator begin() const { return Iterator(this, 0); }
    Iterator end() const { return Iterator(this, size_); }
private:
    SharedBytes::Ptr owner_;
    std::vector<ByteRange> ranges_;
    std::vector<uint64_t> starts_;
    uint64_t size_{0};
};

} // namespace kit_muduo
#endif // __KIT_SHARED_BYTES_H__
