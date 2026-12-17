/**
 * @file shared_bytes.cpp
 * @brief 共享只读字节及其区间
 * @author Kewin Li
 * @version 1.0
 * @date 2026-12-07
 * @copyright Copyright (c) 2026 Kewin Li
 */
#include "base/shared_bytes.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace kit_muduo {

std::shared_ptr<const SharedBytes> FreezeSharedBytes(std::vector<uint8_t>&& bytes)
{
    return std::shared_ptr<const SharedBytes>(new SharedBytes(std::move(bytes)));
}

SharedBytes::Ptr SharedBytes::Empty()
{
    static const Ptr s_empty(new SharedBytes(std::vector<uint8_t>{}));
    return s_empty;
}

SharedByteRanges::SharedByteRanges(SharedBytes::Ptr owner, std::vector<ByteRange> ranges)
    :owner_(std::move(owner))
{
    uint64_t previous_end = 0;
    for(const auto& range : ranges)
    {
        if(!owner_ || range.offset < previous_end || range.offset > owner_->size()
           || range.length > owner_->size() - range.offset)
        { throw std::invalid_argument("invalid shared byte ranges"); }
        if(range.length == 0) { continue; }
        starts_.push_back(size_);
        ranges_.push_back(range);
        size_ += range.length;
        previous_end = range.offset + range.length;
    }
}
SharedByteRanges::Ptr SharedByteRanges::Whole(SharedBytes::Ptr owner)
{
    const uint64_t size = owner ? owner->size() : 0;
    return std::make_shared<const SharedByteRanges>(std::move(owner),
        size ? std::vector<ByteRange>{{0, size}} : std::vector<ByteRange>{});
}
SharedByteRanges::Ptr SharedByteRanges::FromBytes(std::vector<uint8_t> bytes)
{ return Whole(FreezeSharedBytes(std::move(bytes))); }
uint64_t SharedByteRanges::retainedBytes() const noexcept
{
    return (owner_ ? owner_->retainedBytes() : 0)
        + ranges_.capacity() * sizeof(ByteRange) + starts_.capacity() * sizeof(uint64_t);
}
size_t SharedByteRanges::Read(uint64_t offset, void* dst, size_t length) const
{
    if(offset > size_) { throw std::out_of_range("shared range read offset"); }
    const size_t count = std::min<uint64_t>(length, size_ - offset);
    if(count && !dst) { throw std::invalid_argument("null shared range buffer"); }
    size_t copied = 0;
    for(size_t i = 0; i < ranges_.size() && copied < count; ++i)
    {
        if(offset >= starts_[i] + ranges_[i].length) { continue; }
        const uint64_t within = offset > starts_[i] ? offset - starts_[i] : 0;
        const size_t take = std::min<uint64_t>(count - copied, ranges_[i].length - within);
        std::memcpy(static_cast<uint8_t*>(dst) + copied, owner_->data() + ranges_[i].offset + within, take);
        copied += take; offset += take;
    }
    return copied;
}
std::vector<uint8_t> SharedByteRanges::Prefix(size_t limit) const
{
    std::vector<uint8_t> result(std::min<uint64_t>(limit, size_));
    Read(0, result.data(), result.size());
    return result;
}
SharedByteRanges::Ptr SharedByteRanges::Slice(uint64_t offset, uint64_t length) const
{
    if(offset > size_ || length > size_ - offset) { throw std::out_of_range("shared range slice"); }
    std::vector<ByteRange> ranges;
    for(size_t i = 0; i < ranges_.size() && length > 0; ++i)
    {
        if(offset >= starts_[i] + ranges_[i].length) { continue; }
        const uint64_t within = offset > starts_[i] ? offset - starts_[i] : 0;
        const uint64_t take = std::min(length, ranges_[i].length - within);
        ranges.push_back({ranges_[i].offset + within, take});
        offset += take; length -= take;
    }
    return std::make_shared<const SharedByteRanges>(owner_, std::move(ranges));
}
void SharedByteRanges::ForEach(const std::function<void(const uint8_t*, size_t)>& visitor) const
{
    for(const auto& range : ranges_) { visitor(owner_->data() + range.offset, range.length); }
}
SharedByteRanges::Iterator::Iterator(const SharedByteRanges* view, uint64_t position)
    :view_(view), position_(position)
{
    if(view_ && position_ < view_->size_)
    { range_ = std::upper_bound(view_->starts_.begin(), view_->starts_.end(), position_) - view_->starts_.begin() - 1; }
    else if(view_) { range_ = view_->ranges_.size(); }
}
SharedByteRanges::Iterator::reference SharedByteRanges::Iterator::operator*() const
{ return view_->owner_->data()[view_->ranges_[range_].offset + position_ - view_->starts_[range_]]; }
SharedByteRanges::Iterator& SharedByteRanges::Iterator::operator++()
{
    ++position_;
    if(range_ < view_->ranges_.size() && position_ == view_->starts_[range_] + view_->ranges_[range_].length)
    { ++range_; }
    return *this;
}
SharedByteRanges::Iterator& SharedByteRanges::Iterator::operator+=(difference_type n)
{ *this = Iterator(view_, static_cast<uint64_t>(static_cast<difference_type>(position_) + n)); return *this; }

} // namespace kit_muduo
