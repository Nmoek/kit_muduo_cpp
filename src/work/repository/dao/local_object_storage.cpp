/**
 * @file local_object_storage.cpp
 * @brief 目录 fd 约束、禁止覆盖发布及内容幂等校验
 * @author Kewin Li
 */
#include "dao/local_object_storage.h"

#include "base/sha256.h"
#include "base/util.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <linux/fs.h>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>

namespace kit_dao {
namespace {

[[noreturn]] void SystemError(const std::string& operation)
{
    throw std::system_error(errno, std::generic_category(), operation);
}

class FileDescriptor
{
public:
    explicit FileDescriptor(int value = -1):value_(value) { }
    ~FileDescriptor() { if(value_ >= 0) { ::close(value_); } }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept:value_(other.release()) { }
    FileDescriptor& operator=(FileDescriptor&& other) noexcept
    {
        if(this != &other)
        {
            if(value_ >= 0) { ::close(value_); }
            value_ = other.release();
        }
        return *this;
    }
    int get() const noexcept { return value_; }
    int release() noexcept { const int value = value_; value_ = -1; return value; }
private:
    int value_;
};

FileDescriptor OpenRoot(const std::string& path)
{
    const std::filesystem::path absolute(path);
    if(!absolute.is_absolute()) { throw std::invalid_argument("object roots must be absolute"); }
    FileDescriptor current(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if(current.get() < 0) { SystemError("open filesystem root"); }
    for(const auto& component : absolute.relative_path())
    {
        const std::string name = component.string();
        if(name == ".") { continue; }
        if(name.empty() || name == "..") { throw std::invalid_argument("unsafe object root"); }
        if(::mkdirat(current.get(), name.c_str(), 0700) != 0 && errno != EEXIST)
        {
            SystemError("create object root directory");
        }
        FileDescriptor next(::openat(current.get(), name.c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if(next.get() < 0) { SystemError("open object root directory"); }
        const int previous = current.release();
        ::close(previous);
        current = FileDescriptor(next.release());
    }
    struct stat statbuf{};
    if(::fstat(current.get(), &statbuf) != 0) { SystemError("stat object root"); }
    if(statbuf.st_uid != ::geteuid() || (statbuf.st_mode & (S_IWGRP | S_IWOTH)))
    {
        throw std::invalid_argument("object root must be owned by current user and not writable by others");
    }
    return current;
}

std::vector<std::string> KeyParts(const std::string& key)
{
    std::vector<std::string> parts;
    size_t begin = 0;
    while(begin <= key.size())
    {
        const auto end = key.find('/', begin);
        parts.push_back(key.substr(begin, end == std::string::npos ? end : end - begin));
        if(end == std::string::npos) { break; }
        begin = end + 1;
    }
    if(parts.size() != 3) { throw std::invalid_argument("invalid object key structure"); }
    const auto is_uuid_file = [](const std::string& name, const std::string& suffix) {
        return name.size() == 36 + suffix.size()
            && name.compare(36, suffix.size(), suffix) == 0
            && kit_muduo::IsCanonicalUuid(name.substr(0, 36));
    };
    if(parts[0] == "sessions" && kit_muduo::IsCanonicalUuid(parts[1])
       && is_uuid_file(parts[2], ".wire")) { return parts; }
    int64_t user_id = 0;
    const auto parsed = std::from_chars(parts[1].data(), parts[1].data() + parts[1].size(), user_id);
    if(parts[0] == "exports" && parsed.ec == std::errc{}
       && parsed.ptr == parts[1].data() + parts[1].size() && user_id > 0
       && std::to_string(user_id) == parts[1] && is_uuid_file(parts[2], ".tar.zst"))
    {
        return parts;
    }
    throw std::invalid_argument("object key is outside the generated key grammar");
}

FileDescriptor OpenParent(int root, const std::vector<std::string>& parts, bool create)
{
    FileDescriptor current(::fcntl(root, F_DUPFD_CLOEXEC, 0));
    if(current.get() < 0) { SystemError("duplicate object root descriptor"); }
    for(size_t index = 0; index + 1 < parts.size(); ++index)
    {
        if(create && ::mkdirat(current.get(), parts[index].c_str(), 0700) != 0 && errno != EEXIST)
        {
            SystemError("create object parent");
        }
        FileDescriptor next(::openat(current.get(), parts[index].c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if(next.get() < 0)
        {
            if(!create && errno == ENOENT) { return FileDescriptor(); }
            SystemError("open object parent");
        }
        const int previous = current.release();
        ::close(previous);
        current = FileDescriptor(next.release());
    }
    return current;
}

struct stat RegularFileStat(int fd)
{
    struct stat value{};
    if(::fstat(fd, &value) != 0) { SystemError("stat object file"); }
    if(!S_ISREG(value.st_mode) || value.st_size < 0)
    {
        throw std::invalid_argument("object must be a regular file");
    }
    return value;
}

class LocalReadStream final: public ObjectReadStream
{
public:
    LocalReadStream(FileDescriptor file, ObjectReadRange range)
        :file_(std::move(file)), offset_(range.offset)
    {
        const auto size = static_cast<uint64_t>(RegularFileStat(file_.get()).st_size);
        if(offset_ > size || (range.length && *range.length > size - offset_))
        {
            throw std::invalid_argument("object range exceeds file size");
        }
        size_ = range.length.value_or(size - offset_);
    }
    size_t Read(uint8_t* dst, size_t len) override
    {
        if(len == 0) { return 0; }
        if(!dst) { throw std::invalid_argument("null object read buffer"); }
        if(cursor_ == size_) { return 0; }
        const size_t count = static_cast<size_t>(std::min<uint64_t>(size_ - cursor_, len));
        ssize_t got;
        do { got = ::pread(file_.get(), dst, count, static_cast<off_t>(offset_ + cursor_)); }
        while(got < 0 && errno == EINTR);
        if(got < 0) { SystemError("read object"); }
        if(got == 0) { throw std::runtime_error("object ended before declared range"); }
        cursor_ += static_cast<uint64_t>(got);
        return static_cast<size_t>(got);
    }
    uint64_t RangeSize() const override { return size_; }
private:
    FileDescriptor file_;
    uint64_t offset_{0};
    uint64_t size_{0};
    uint64_t cursor_{0};
};

using TempIdentity = std::pair<dev_t, ino_t>;
std::mutex active_temp_mutex;
std::set<TempIdentity> active_temps;

class TemporaryFile
{
public:
    TemporaryFile(int directory, std::string name):directory_(directory), name_(std::move(name))
    {
        std::lock_guard<std::mutex> lock(active_temp_mutex);
        fd_ = ::openat(directory_, name_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0640);
        if(fd_ < 0) { SystemError("create object temporary file"); }
        struct stat statbuf{};
        if(::fstat(fd_, &statbuf) != 0)
        {
            const int error = errno;
            ::close(fd_); ::unlinkat(directory_, name_.c_str(), 0); errno = error;
            SystemError("stat object temporary file");
        }
        identity_ = {statbuf.st_dev, statbuf.st_ino};
        try { active_temps.insert(identity_); }
        catch(...)
        {
            ::close(fd_);
            ::unlinkat(directory_, name_.c_str(), 0);
            throw;
        }
    }
    ~TemporaryFile()
    {
        if(fd_ >= 0) { ::close(fd_); }
        std::lock_guard<std::mutex> lock(active_temp_mutex);
        if(!name_.empty()) { ::unlinkat(directory_, name_.c_str(), 0); }
        active_temps.erase(identity_);
    }
    int get() const { return fd_; }
    const std::string& name() const { return name_; }
    void Close()
    {
        const int fd = fd_; fd_ = -1;
        if(::close(fd) != 0) { SystemError("close object temporary file"); }
    }
    void Published() { name_.clear(); }
private:
    int directory_;
    std::string name_;
    int fd_{-1};
    TempIdentity identity_{};
};

} // namespace

struct LocalInteractionObjectStorage::Impl
{
    explicit Impl(Config value):config(std::move(value)), root(OpenRoot(config.object_root)),
        temp(OpenRoot(config.temp_root))
    {
        if(config.storage_location_id.empty() || config.chunk_bytes == 0)
        {
            throw std::invalid_argument("object storage location and chunk size are required");
        }
        struct stat root_stat{}, temp_stat{};
        if(::fstat(root.get(), &root_stat) != 0 || ::fstat(temp.get(), &temp_stat) != 0)
        {
            SystemError("stat object filesystems");
        }
        if(root_stat.st_dev != temp_stat.st_dev)
        {
            throw std::invalid_argument("object and temporary roots must share a filesystem");
        }
        TemporaryFile probe(temp.get(), kit_muduo::GenerateUuidV7() + ".tmp");
        errno = 0;
        if(::syscall(SYS_renameat2, temp.get(), probe.name().c_str(), temp.get(),
            probe.name().c_str(), RENAME_NOREPLACE) != -1 || errno != EEXIST)
        {
            throw std::runtime_error("filesystem does not support atomic no-replace publication");
        }
    }
    Config config;
    FileDescriptor root;
    FileDescriptor temp;
};

LocalInteractionObjectStorage::LocalInteractionObjectStorage(Config config)
    :impl_(std::make_unique<Impl>(std::move(config))) { }

LocalInteractionObjectStorage::~LocalInteractionObjectStorage() = default;

ObjectPutResult LocalInteractionObjectStorage::Put(const ObjectPutRequest& request)
{
    const auto parts = KeyParts(request.object_key);
    const bool valid_hash = request.expected_sha256.size() == 64
        && std::all_of(request.expected_sha256.begin(), request.expected_sha256.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    if(!request.source || request.source->TotalSize() != request.expected_size || !valid_hash)
    {
        throw std::invalid_argument("object source size and expected SHA-256 are required");
    }
    auto parent = OpenParent(impl_->root.get(), parts, true);
    TemporaryFile output(impl_->temp.get(), kit_muduo::GenerateUuidV7() + ".tmp");
    std::vector<uint8_t> chunk(impl_->config.chunk_bytes);
    kit_muduo::Sha256Stream digest;
    uint64_t size = 0;
    request.source->Rewind();
    for(;;)
    {
        const size_t got = request.source->Read(chunk.data(), chunk.size());
        if(got == 0) { break; }
        if(got > chunk.size() || got > request.expected_size - size)
        {
            throw std::runtime_error("object source exceeds expected size");
        }
        size_t offset = 0;
        while(offset < got)
        {
            const auto written = ::write(output.get(), chunk.data() + offset, got - offset);
            if(written < 0)
            {
                if(errno == EINTR) { continue; }
                SystemError("write object temporary file");
            }
            if(written == 0) { throw std::runtime_error("object write made no progress"); }
            offset += static_cast<size_t>(written);
        }
        digest.Update(chunk.data(), got);
        size += got;
    }
    const auto hash = digest.HexDigest();
    if(size != request.expected_size || hash != request.expected_sha256)
    {
        throw std::runtime_error("object size or SHA-256 does not match expected content");
    }
    output.Close();
    if(::syscall(SYS_renameat2, impl_->temp.get(), output.name().c_str(), parent.get(),
        parts.back().c_str(), RENAME_NOREPLACE) == 0)
    {
        output.Published();
        return {request.object_key, size, hash};
    }
    if(errno != EEXIST) { SystemError("publish immutable object"); }
    auto existing = OpenRead(request.object_key, {});
    if(existing->RangeSize() != size)
    {
        throw std::runtime_error("immutable object key conflicts with existing size");
    }
    kit_muduo::Sha256Stream existing_digest;
    for(;;)
    {
        const auto got = existing->Read(chunk.data(), chunk.size());
        if(got == 0) { break; }
        existing_digest.Update(chunk.data(), got);
    }
    if(existing_digest.HexDigest() != hash)
    {
        throw std::runtime_error("immutable object key conflicts with existing content");
    }
    return {request.object_key, size, hash};
}

std::unique_ptr<ObjectReadStream> LocalInteractionObjectStorage::OpenRead(
    const std::string& key, ObjectReadRange range)
{
    const auto parts = KeyParts(key);
    auto parent = OpenParent(impl_->root.get(), parts, false);
    if(parent.get() < 0) { errno = ENOENT; SystemError("open object parent"); }
    FileDescriptor file(::openat(parent.get(), parts.back().c_str(),
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if(file.get() < 0) { SystemError("open object"); }
    return std::make_unique<LocalReadStream>(std::move(file), range);
}

std::optional<ObjectStat> LocalInteractionObjectStorage::Stat(const std::string& key)
{
    const auto parts = KeyParts(key);
    auto parent = OpenParent(impl_->root.get(), parts, false);
    if(parent.get() < 0) { return std::nullopt; }
    FileDescriptor file(::openat(parent.get(), parts.back().c_str(),
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if(file.get() < 0)
    {
        if(errno == ENOENT) { return std::nullopt; }
        SystemError("stat object");
    }
    return ObjectStat{static_cast<uint64_t>(RegularFileStat(file.get()).st_size), std::nullopt};
}

void LocalInteractionObjectStorage::Delete(const std::string& key)
{
    const auto parts = KeyParts(key);
    auto parent = OpenParent(impl_->root.get(), parts, false);
    if(parent.get() < 0) { return; }
    struct stat statbuf{};
    if(::fstatat(parent.get(), parts.back().c_str(), &statbuf, AT_SYMLINK_NOFOLLOW) != 0)
    {
        if(errno == ENOENT) { return; }
        SystemError("stat object before delete");
    }
    if(!S_ISREG(statbuf.st_mode)) { throw std::invalid_argument("refuse to delete non-regular object"); }
    if(::unlinkat(parent.get(), parts.back().c_str(), 0) != 0 && errno != ENOENT)
    {
        SystemError("delete object");
    }
}

const std::string& LocalInteractionObjectStorage::StorageLocationId() const
{
    return impl_->config.storage_location_id;
}

int32_t LocalInteractionObjectStorage::SweepStaleTemp(int64_t older_than_ms)
{
    FileDescriptor duplicate(::fcntl(impl_->temp.get(), F_DUPFD_CLOEXEC, 0));
    if(duplicate.get() < 0) { SystemError("duplicate temporary directory"); }
    DIR* directory = ::fdopendir(duplicate.get());
    if(!directory) { SystemError("open temporary directory listing"); }
    duplicate.release();
    std::unique_ptr<DIR, int(*)(DIR*)> owner(directory, ::closedir);
    ::rewinddir(directory);
    int32_t removed = 0;
    for(;;)
    {
        errno = 0;
        auto* entry = ::readdir(directory);
        if(!entry)
        {
            if(errno) { SystemError("read temporary directory"); }
            break;
        }
        const std::string name(entry->d_name);
        if(name.size() != 40 || name.substr(36) != ".tmp"
           || !kit_muduo::IsCanonicalUuid(name.substr(0, 36))) { continue; }
        std::lock_guard<std::mutex> lock(active_temp_mutex);
        struct stat statbuf{};
        if(::fstatat(impl_->temp.get(), name.c_str(), &statbuf, AT_SYMLINK_NOFOLLOW) != 0)
        {
            if(errno == ENOENT) { continue; }
            SystemError("stat temporary object");
        }
        const int64_t modified = statbuf.st_mtim.tv_sec * 1000LL + statbuf.st_mtim.tv_nsec / 1000000;
        if(!S_ISREG(statbuf.st_mode) || modified >= older_than_ms
           || active_temps.count({statbuf.st_dev, statbuf.st_ino})) { continue; }
        if(::unlinkat(impl_->temp.get(), name.c_str(), 0) == 0) { ++removed; }
        else if(errno != ENOENT) { SystemError("delete stale temporary object"); }
    }
    return removed;
}

} // namespace kit_dao
