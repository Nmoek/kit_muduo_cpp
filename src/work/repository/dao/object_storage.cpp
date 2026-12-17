/**
 * @file object_storage.cpp
 * @brief 交互历史对象存储抽象
 * @author Kewin Li
 * @version 1.0
 * @date 2026-12-07 15:44:16
 * @copyright Copyright (c) 2026 Kewin Li
 */

#include "dao/object_storage.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

using namespace kit_domain;

namespace kit_dao {


size_t WireCaptureInputStream::Read(uint8_t* dst, size_t len)
{
    if(0 == len) { return 0; }
    if(nullptr == dst) { throw std::invalid_argument("null object read buffer"); }

    const uint64_t total = capture_.bundleSize();
    if(cursor_  >= total)
    {
        return 0;
    }

    const uint64_t req_len = capture_.requestLength();
    size_t written = 0;

    // request 段
    if(cursor_ < req_len && written < len)
    {
        const uint64_t avail = req_len - cursor_;
        const size_t take = static_cast<size_t>( std::min<uint64_t>(avail, static_cast<uint64_t>(len - written)));
        
        memcpy(dst + written, capture_.request->data() + cursor_, take);
        written += take;
        cursor_ += take;
    }

    // response 段
    if(cursor_ >= req_len && written < len)
    {
        const uint64_t resp_cursor = cursor_ - req_len ;
        const uint64_t resp_len = capture_.responseLength();

        if(resp_cursor < resp_len)
        {
            const uint64_t avail = resp_len - resp_cursor;
            const size_t take = static_cast<size_t>(
                std::min<uint64_t>(avail, static_cast<uint64_t>(len - written)));
            std::memcpy(dst + written, capture_.response->data() + resp_cursor, take);
            cursor_ += take;
            written += take;
        }
    }

    return written;
}


} // namespace kit_domain
