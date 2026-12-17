/**
 * @file tar_writer.h
 * @brief libarchive 的有限长度 ustar 写入封装
 * @author Kewin Li
 */
#ifndef __KIT_TAR_WRITER_H__
#define __KIT_TAR_WRITER_H__

#include "base/noncopyable.h"
#include "base/span.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace kit_muduo {

class TarWriter: Noncopyable
{
public:
    using Sink = std::function<bool(Span<const uint8_t>)>;
    explicit TarWriter(Sink sink);
    ~TarWriter();

    bool BeginEntry(const std::string& path, uint64_t size, int64_t mtime_sec);
    bool WriteData(Span<const uint8_t> data);
    bool EndEntry();
    bool Finish();
    bool failed() const noexcept;
    const std::string& error() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kit_muduo
#endif // __KIT_TAR_WRITER_H__
