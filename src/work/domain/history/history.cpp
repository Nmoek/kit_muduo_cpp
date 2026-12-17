/**
 * @file history.cpp
 * @brief 历史领域校验与会话状态规则
 * @author Kewin Li
 */
#include "domain/history/history.h"

#include "base/util.h"

#include <limits>

namespace kit_domain {

bool ValidatePayloadRanges(const std::vector<PayloadByteRange>& ranges,
                           uint64_t wire_size, uint64_t logical_size,
                           std::string& error)
{
    error.clear();
    if(ranges.empty())
    {
        if(logical_size == 0) { return true; }
        error = "payload ranges are empty";
        return false;
    }
    uint64_t end = 0;
    uint64_t total = 0;
    for(const auto& range : ranges)
    {
        if(range.length == 0 || range.offset > wire_size
           || range.length > wire_size - range.offset)
        {
            error = "payload range exceeds side bounds";
            return false;
        }
        if(range.offset < end || range.length > std::numeric_limits<uint64_t>::max() - total)
        {
            error = "payload ranges overlap, are unordered, or overflow";
            return false;
        }
        end = range.offset + range.length;
        total += range.length;
    }
    if(total != logical_size)
    {
        error = "payload range lengths do not match logical size";
        return false;
    }
    return true;
}

bool ValidatePayloadSourceMeta(const HistoryPayloadSourceMeta& meta, std::string& error)
{
    error.clear();
    if(meta.media_type.size() > 128 || meta.charset.size() > 64
       || meta.field_name.size() > 256 || meta.filename.size() > 256)
    {
        error = "payload metadata exceeds field limits";
        return false;
    }
    for(const auto* value : {&meta.media_type, &meta.charset, &meta.field_name, &meta.filename})
    {
        if(!kit_muduo::IsUtf8Safe(value->data(), value->size(), error))
        {
            return false;
        }
    }
    return true;
}

bool HistorySession::pause(int64_t, std::string& error)
{
    error.clear();
    if(!isRecording())
    {
        error = "only recording sessions can be paused";
        return false;
    }
    state = HistorySessionState::kPaused;
    return true;
}

bool HistorySession::resume(int64_t, std::string& error)
{
    error.clear();
    if(state != HistorySessionState::kPaused)
    {
        error = "only paused sessions can be resumed";
        return false;
    }
    state = HistorySessionState::kRecording;
    return true;
}

bool HistorySession::seal(int64_t at_ms, std::optional<int64_t> actor_user_id,
                          std::string& error)
{
    error.clear();
    if(isSealed())
    {
        error = "sealed sessions are terminal";
        return false;
    }
    state = HistorySessionState::kSealed;
    sealed_at_ms = at_ms;
    sealed_by_user_id = actor_user_id;
    return true;
}

} // namespace kit_domain
