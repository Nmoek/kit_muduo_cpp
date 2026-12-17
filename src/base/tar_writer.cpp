/**
 * @file tar_writer.cpp
 * @brief tar 格式编码委托 libarchive，封装仅管理资源、状态与输入约束
 * @author Kewin Li
 */
#include "base/tar_writer.h"

#include <archive.h>
#include <archive_entry.h>

#include <cerrno>
#include <limits>
#include <stdexcept>

namespace kit_muduo {
namespace {

bool IsSafeMemberPath(const std::string& path)
{
    if(path.empty() || path.size() > 99 || path.front() == '/' || path.back() == '/')
    {
        return false;
    }
    size_t start = 0;
    for(size_t index = 0; index <= path.size(); ++index)
    {
        if(index == path.size() || path[index] == '/')
        {
            const auto length = index - start;
            if(length == 0 || path.compare(start, length, ".") == 0
               || path.compare(start, length, "..") == 0) { return false; }
            start = index + 1;
            continue;
        }
        const char c = path[index];
        if(!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')
           || (c >= 'A' && c <= 'Z') || c == '_' || c == '-' || c == '.'))
        {
            return false;
        }
    }
    return true;
}

struct ArchiveDeleter
{
    void operator()(struct archive* handle) const noexcept { archive_write_free(handle); }
};

struct EntryDeleter
{
    void operator()(struct archive_entry* entry) const noexcept { archive_entry_free(entry); }
};

} // namespace

struct TarWriter::Impl
{
    explicit Impl(Sink output):sink(std::move(output)), handle(archive_write_new())
    {
        if(!sink) { throw std::invalid_argument("tar output sink is required"); }
        if(!handle) { throw std::runtime_error("cannot allocate archive writer"); }
        if(!Check(archive_write_set_format_ustar(handle.get()))
           || !Check(archive_write_add_filter_none(handle.get()))
           || !Check(archive_write_set_bytes_per_block(handle.get(), 64 * 1024))
           || !Check(archive_write_set_bytes_in_last_block(handle.get(), 1))
           || !Check(archive_write_open(handle.get(), this, nullptr, &WriteCallback, nullptr)))
        {
            throw std::runtime_error(message);
        }
    }

    static la_ssize_t WriteCallback(struct archive* writer, void* opaque,
                                    const void* bytes, size_t size) noexcept
    {
        auto* self = static_cast<Impl*>(opaque);
        if(self->failed) { return -1; }
        try
        {
            if(size <= static_cast<size_t>(std::numeric_limits<la_ssize_t>::max())
               && self->sink(Span<const uint8_t>(static_cast<const uint8_t*>(bytes), size)))
            {
                return static_cast<la_ssize_t>(size);
            }
        }
        catch(...)
        {
            // 回调不能向 C 库传播异常；错误在外层 C++ 调用返回后提取。
        }
        self->failed = true;
        archive_set_error(writer, EIO, "%s", "tar output callback failed");
        return -1;
    }

    bool Fail(std::string reason)
    {
        failed = true;
        if(message.empty()) { message = std::move(reason); }
        return false;
    }

    bool Check(int result)
    {
        if(result == ARCHIVE_OK && !failed) { return true; }
        const char* detail = archive_error_string(handle.get());
        return Fail(detail ? detail : "libarchive write failed");
    }

    Sink sink;
    std::unique_ptr<struct archive, ArchiveDeleter> handle;
    std::unique_ptr<struct archive_entry, EntryDeleter> entry;
    uint64_t expected{0};
    uint64_t written{0};
    bool failed{false};
    bool finished{false};
    std::string message;
};

TarWriter::TarWriter(Sink sink):impl_(std::make_unique<Impl>(std::move(sink))) { }
TarWriter::~TarWriter() = default;

bool TarWriter::BeginEntry(const std::string& path, uint64_t size, int64_t mtime_sec)
{
    if(impl_->failed) { return false; }
    if(impl_->finished || impl_->entry) { return impl_->Fail("tar is finished or a member is still open"); }
    if(!IsSafeMemberPath(path)) { return impl_->Fail("unsafe tar member path"); }
    if(mtime_sec < 0 || size > static_cast<uint64_t>(std::numeric_limits<la_int64_t>::max()))
    {
        return impl_->Fail("tar size or modification time cannot be represented");
    }
    impl_->entry.reset(archive_entry_new());
    if(!impl_->entry) { return impl_->Fail("cannot allocate tar entry"); }
    auto* entry = impl_->entry.get();
    archive_entry_set_pathname(entry, path.c_str());
    archive_entry_set_size(entry, static_cast<la_int64_t>(size));
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    archive_entry_set_uid(entry, 0);
    archive_entry_set_gid(entry, 0);
    archive_entry_set_uname(entry, "");
    archive_entry_set_gname(entry, "");
    archive_entry_set_mtime(entry, static_cast<time_t>(mtime_sec), 0);
    if(!impl_->Check(archive_write_header(impl_->handle.get(), entry))) { return false; }
    impl_->expected = size;
    impl_->written = 0;
    return true;
}

bool TarWriter::WriteData(Span<const uint8_t> data)
{
    if(impl_->failed) { return false; }
    if(impl_->finished || !impl_->entry) { return impl_->Fail("tar member is not open"); }
    if(data.size() > impl_->expected - impl_->written || (data.size() && !data.data()))
    {
        return impl_->Fail("tar data exceeds declared member size or has null storage");
    }
    size_t offset = 0;
    while(offset < data.size())
    {
        const auto count = archive_write_data(impl_->handle.get(), data.data() + offset, data.size() - offset);
        if(count < 0)
        {
            impl_->Check(ARCHIVE_FATAL);
            return false;
        }
        if(count == 0) { return impl_->Fail("tar write made no progress"); }
        offset += static_cast<size_t>(count);
        impl_->written += static_cast<uint64_t>(count);
        if(impl_->failed) { impl_->Check(ARCHIVE_FATAL); return false; }
    }
    return true;
}

bool TarWriter::EndEntry()
{
    if(impl_->failed) { return false; }
    if(impl_->finished || !impl_->entry) { return impl_->Fail("tar member is not open"); }
    if(impl_->written != impl_->expected)
    {
        return impl_->Fail("tar member ended before its declared size");
    }
    if(!impl_->Check(archive_write_finish_entry(impl_->handle.get()))) { return false; }
    impl_->entry.reset();
    return true;
}

bool TarWriter::Finish()
{
    if(impl_->failed) { return false; }
    if(impl_->finished || impl_->entry) { return impl_->Fail("tar is finished or a member is still open"); }
    impl_->finished = true;
    return impl_->Check(archive_write_close(impl_->handle.get()));
}

bool TarWriter::failed() const noexcept { return impl_->failed; }
const std::string& TarWriter::error() const noexcept { return impl_->message; }

} // namespace kit_muduo
