/**
 * @file test_history_storage.cpp
 * @brief 本地历史对象存储契约与系统调用失败测试
 * @author Kewin Li
 */
#include "base/sha256.h"
#include "base/util.h"
#include "dao/local_object_storage.h"

#include "gtest/gtest.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace history_storage_test {

enum class Fault { kNone, kShortInterrupted, kZeroWrite, kWriteError, kCloseError };
struct FaultState
{
    Fault fault{Fault::kNone};
    size_t writes{0};
    bool close_failed{false};
};
thread_local FaultState* active_fault = nullptr;

bool WritableRegularFile(int fd)
{
    struct stat info{};
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && (flags & O_ACCMODE) == O_WRONLY
        && ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
}

class FaultScope
{
public:
    explicit FaultScope(FaultState& state) { active_fault = &state; }
    ~FaultScope() { active_fault = nullptr; }
};

} // namespace history_storage_test

// 只在本测试程序当前线程、显式 FaultScope 内拦截可写普通文件。
// 无需向生产存储 API 增加专门为了测试而存在的 I/O 参数。
extern "C" ssize_t write(int fd, const void* data, size_t count)
{
    using namespace history_storage_test;
    using Write = ssize_t(*)(int, const void*, size_t);
    static const auto actual = reinterpret_cast<Write>(::dlsym(RTLD_NEXT, "write"));
    if(active_fault && WritableRegularFile(fd))
    {
        const auto call = active_fault->writes++;
        if(active_fault->fault == Fault::kZeroWrite) { return 0; }
        if(active_fault->fault == Fault::kWriteError) { errno = ENOSPC; return -1; }
        if(active_fault->fault == Fault::kShortInterrupted)
        {
            if(call == 0) { errno = EINTR; return -1; }
            count = std::min<size_t>(count, 2);
        }
    }
    return actual(fd, data, count);
}

extern "C" int close(int fd)
{
    using namespace history_storage_test;
    using Close = int(*)(int);
    static const auto actual = reinterpret_cast<Close>(::dlsym(RTLD_NEXT, "close"));
    const bool fail = active_fault && active_fault->fault == Fault::kCloseError
        && !active_fault->close_failed && WritableRegularFile(fd);
    const int result = actual(fd);
    if(fail)
    {
        active_fault->close_failed = true;
        errno = EIO;
        return -1;
    }
    return result;
}

namespace {

using kit_dao::LocalInteractionObjectStorage;
using kit_dao::ObjectInputStream;
using kit_dao::ObjectPutRequest;
using kit_dao::WireCaptureInputStream;
using namespace kit_muduo;

template<class Stream>
std::vector<uint8_t> ReadAll(Stream& stream)
{
    std::vector<uint8_t> out;
    uint8_t buffer[2];
    for(;;)
    {
        const auto count = stream.Read(buffer, sizeof(buffer));
        if(count == 0) { return out; }
        out.insert(out.end(), buffer, buffer + count);
    }
}

class HistoryStorage: public ::testing::Test
{
protected:
    void SetUp() override
    {
        char pattern[] = "/tmp/kit-history-storage-XXXXXX";
        auto* created = ::mkdtemp(pattern);
        ASSERT_NE(created, nullptr);
        root_ = created;
        store_ = std::make_unique<LocalInteractionObjectStorage>(
            LocalInteractionObjectStorage::Config{
                "local_test", (root_ / "objects").string(), (root_ / "tmp").string(), 3});
        key_ = "sessions/" + GenerateUuidV7() + "/" + GenerateUuidV7() + ".wire";
    }
    void TearDown() override
    {
        store_.reset();
        std::error_code ignored;
        if(!root_.empty()) { std::filesystem::remove_all(root_, ignored); }
    }
    ObjectPutRequest Request(const std::vector<uint8_t>& bytes)
    {
        auto source = std::make_shared<WireCaptureInputStream>(
            kit_domain::InteractionWireCapture{FreezeSharedBytes(std::vector<uint8_t>(bytes)), nullptr});
        return {key_, source, bytes.size(), Sha256Stream::HexOf(bytes.data(), bytes.size())};
    }
    size_t TempCount() const
    {
        return static_cast<size_t>(std::distance(std::filesystem::directory_iterator(root_ / "tmp"),
            std::filesystem::directory_iterator()));
    }
    std::filesystem::path root_;
    std::string key_;
    std::unique_ptr<LocalInteractionObjectStorage> store_;
};

/**
 * 测试思路：真实写文件并读取二进制内容，验证完整对象、尾部、明确空区间不同。
 * 示例：{0,1,2,255,4}，offset=2 输出 {2,255,4}，length=0 输出空而非整对象。
 */
TEST_F(HistoryStorage, PutAndReadPreserveBytesAndRangeSemantics)
{
    const std::vector<uint8_t> bytes{0, 1, 2, 255, 4};
    const auto request = Request(bytes);
    const auto result = store_->Put(request);
    EXPECT_EQ(result.size_bytes, bytes.size());
    EXPECT_EQ(result.sha256, request.expected_sha256);
    auto all = store_->OpenRead(key_, {});
    EXPECT_EQ(ReadAll(*all), bytes);
    auto tail = store_->OpenRead(key_, {2, std::nullopt});
    EXPECT_EQ(ReadAll(*tail), (std::vector<uint8_t>{2, 255, 4}));
    auto empty = store_->OpenRead(key_, {2, uint64_t{0}});
    EXPECT_TRUE(ReadAll(*empty).empty());
    EXPECT_THROW(store_->OpenRead(key_, {4, uint64_t{2}}), std::invalid_argument);
    EXPECT_EQ(TempCount(), 0U);
}

/**
 * 测试思路：同 key 同内容可重试，摘要必须来自实测内容，冲突不能覆盖旧值。
 * 示例：原 {1,2,3}，重复成功；另写同大小 {4,5,6} 失败后仍读到 {1,2,3}。
 */
TEST_F(HistoryStorage, IdempotentRetryChecksActualHashAndDoesNotOverwrite)
{
    const auto request = Request({1, 2, 3});
    store_->Put(request);
    EXPECT_EQ(store_->Put(request).sha256, request.expected_sha256);
    EXPECT_THROW(store_->Put(Request({4, 5, 6})), std::runtime_error);
    auto reader = store_->OpenRead(key_, {});
    EXPECT_EQ(ReadAll(*reader), (std::vector<uint8_t>{1, 2, 3}));
    EXPECT_EQ(TempCount(), 0U);
}

/**
 * 测试思路：已有损坏文件不能因为大小相同而返回幂等成功。
 * 示例：落盘 {1,2,3} 被替成 {9,9,9}，重试原输入必须冲突，不覆盖损坏证据。
 */
TEST_F(HistoryStorage, SameSizeCorruptionIsDetectedOnRetry)
{
    const auto request = Request({1, 2, 3});
    store_->Put(request);
    { std::ofstream out(root_ / "objects" / key_, std::ios::binary); out << "xyz"; }
    EXPECT_THROW(store_->Put(request), std::runtime_error);
    EXPECT_EQ(TempCount(), 0U);
}

/**
 * 测试思路：预期长度/摘要不符的候选不能发布，出错路径也要回收自己的 tmp。
 * 示例：3 字节输入声明 4，或 SHA 改成 64 个 0，最终 key 均不存在。
 */
TEST_F(HistoryStorage, InvalidExpectedContentNeverPublishes)
{
    auto request = Request({1, 2, 3});
    request.expected_size = 4;
    EXPECT_THROW(store_->Put(request), std::invalid_argument);
    request.expected_size = 3;
    request.expected_sha256.assign(64, '0');
    EXPECT_THROW(store_->Put(request), std::runtime_error);
    EXPECT_FALSE(store_->Stat(key_).has_value());
    EXPECT_EQ(TempCount(), 0U);
}

/**
 * 测试思路：空对象与不存在对象是两个状态，重复删除缺失对象应成功。
 * 示例：空 wire 有 empty SHA 和 size=0；Delete 两次后 Stat 为 nullopt。
 */
TEST_F(HistoryStorage, EmptyObjectsAndIdempotentDeleteAreDistinctFromMissing)
{
    EXPECT_FALSE(store_->Stat(key_).has_value());
    store_->Put(Request({}));
    const auto stat = store_->Stat(key_);
    ASSERT_TRUE(stat.has_value());
    EXPECT_EQ(stat->size_bytes, 0U);
    EXPECT_FALSE(stat->sha256.has_value());
    store_->Delete(key_);
    EXPECT_NO_THROW(store_->Delete(key_));
    EXPECT_FALSE(store_->Stat(key_).has_value());
}

/**
 * 测试思路：所有公开对象操作使用相同 key 语法，不能只保护 Put。
 * 示例：../、绝对路径、反斜杠、空段、NUL、伪 UUID 被 Put/Stat/OpenRead/Delete 拒绝。
 */
TEST_F(HistoryStorage, GeneratedKeyGrammarRejectsTraversalAndMalformedNames)
{
    const std::vector<std::string> invalid{"../outside", "/" + key_, "sessions//x.wire",
        "sessions/../x.wire", "sessions\\x\\y.wire", key_ + std::string("\0x", 2)};
    for(const auto& key : invalid)
    {
        auto request = Request({1}); request.object_key = key;
        EXPECT_THROW(store_->Put(request), std::invalid_argument) << key;
        EXPECT_THROW(store_->Stat(key), std::invalid_argument) << key;
        EXPECT_THROW(store_->OpenRead(key, {}), std::invalid_argument) << key;
        EXPECT_THROW(store_->Delete(key), std::invalid_argument) << key;
    }
}

/**
 * 测试思路：合法 key 也不能通过落点中的符号链接逃到根目录外。
 * 示例：sessions/<session> 链接到 outside，Put 失败且 outside 中不产生 wire。
 */
TEST_F(HistoryStorage, SymlinkParentCannotEscapeStorageRoot)
{
    const auto parent = std::filesystem::path(key_).parent_path();
    std::filesystem::create_directories(root_ / "objects" / "sessions");
    std::filesystem::create_directories(root_ / "outside");
    std::filesystem::create_directory_symlink(root_ / "outside", root_ / "objects" / parent);
    EXPECT_ANY_THROW(store_->Put(Request({1, 2, 3})));
    EXPECT_ANY_THROW(store_->Stat(key_));
    EXPECT_TRUE(std::filesystem::is_empty(root_ / "outside"));
}

/**
 * 测试思路：最终文件链接同样禁止读写删，不能只对父目录加 NOFOLLOW。
 * 示例：合法 .wire 链接到含 secret 的外部文件，三个操作失败且外部内容不变。
 */
TEST_F(HistoryStorage, SymlinkFinalObjectCannotBeReadOverwrittenOrDeleted)
{
    const auto final = root_ / "objects" / key_;
    std::filesystem::create_directories(final.parent_path());
    { std::ofstream out(root_ / "outside"); out << "secret"; }
    std::filesystem::create_symlink(root_ / "outside", final);
    EXPECT_ANY_THROW(store_->Put(Request({1, 2, 3})));
    EXPECT_ANY_THROW(store_->OpenRead(key_, {}));
    EXPECT_ANY_THROW(store_->Delete(key_));
    EXPECT_TRUE(std::filesystem::is_symlink(final));
    std::ifstream in(root_ / "outside"); std::string content; in >> content;
    EXPECT_EQ(content, "secret");
}

/**
 * 测试思路：竞争发布依赖原子的 NOREPLACE，而非两次 Stat 之间没有其他写者。
 * 示例：两个线程用同 key 分别写 aaa/bbb，恰有一个成功，最终是任一完整值。
 */
TEST_F(HistoryStorage, ConcurrentDifferentContentsHaveExactlyOneWinner)
{
    auto first = Request({'a', 'a', 'a'});
    auto second = Request({'b', 'b', 'b'});
    std::atomic<int> successes{0};
    const auto publish = [this, &successes](ObjectPutRequest request) {
        try { store_->Put(request); ++successes; } catch(const std::runtime_error&) { }
    };
    std::thread a(publish, first), b(publish, second);
    a.join(); b.join();
    EXPECT_EQ(successes.load(), 1);
    auto reader = store_->OpenRead(key_, {});
    const auto bytes = ReadAll(*reader);
    EXPECT_TRUE(bytes == std::vector<uint8_t>({'a', 'a', 'a'})
        || bytes == std::vector<uint8_t>({'b', 'b', 'b'}));
    EXPECT_EQ(TempCount(), 0U);
}

/**
 * 测试思路：系统 write 的 EINTR 和短写可恢复，不得丢字节或重复算摘要。
 * 示例：首次 EINTR，后续每次最多写 2 字节，五字节输入仍完整发布。
 */
TEST_F(HistoryStorage, InterruptedAndShortWritesAreRetriedCorrectly)
{
    history_storage_test::FaultState state{history_storage_test::Fault::kShortInterrupted};
    const auto request = Request({1, 2, 3, 4, 5});
    { history_storage_test::FaultScope scope(state); store_->Put(request); }
    EXPECT_GE(state.writes, 4U);
    auto reader = store_->OpenRead(key_, {});
    EXPECT_EQ(ReadAll(*reader), (std::vector<uint8_t>{1, 2, 3, 4, 5}));
}

/**
 * 测试思路：零进展、ENOSPC 与 close 错误不能被当成成功，更不能遗留 tmp。
 * 示例：分别注入三个失败点，每次异常后最终 key 缺失，tmp 目录为空。
 */
TEST_F(HistoryStorage, WriteAndCloseFailuresCleanTemporaryFiles)
{
    using namespace history_storage_test;
    for(const auto fault : {Fault::kZeroWrite, Fault::kWriteError, Fault::kCloseError})
    {
        FaultState state{fault};
        bool failed = false;
        const auto request = Request({1, 2, 3});
        {
            FaultScope scope(state);
            try { store_->Put(request); } catch(const std::runtime_error&) { failed = true; }
        }
        EXPECT_TRUE(failed);
        EXPECT_FALSE(store_->Stat(key_).has_value());
        EXPECT_EQ(TempCount(), 0U);
    }
}

class BlockingSource: public ObjectInputStream
{
public:
    std::promise<void> entered;
    std::shared_future<void> release;
    size_t Read(uint8_t* dst, size_t len) override
    {
        if(done_) { return 0; }
        entered.set_value(); release.wait();
        if(len == 0) { return 0; }
        *dst = 7; done_ = true; return 1;
    }
    uint64_t TotalSize() const override { return 1; }
    void Rewind() override { done_ = false; }
private:
    bool done_{false};
};

/**
 * 测试思路：时钟大幅前跳时，清理器仍须保护正在写的临时文件。
 * 示例：Put 在 Read 阻塞，future cutoff 足以过期所有文件；活动 tmp 不删，放行后成功。
 */
TEST_F(HistoryStorage, SweepProtectsActiveUploadsEvenWithFutureCutoff)
{
    auto source = std::make_shared<BlockingSource>();
    auto entered = source->entered.get_future();
    std::promise<void> release;
    source->release = release.get_future().share();
    const uint8_t byte = 7;
    ObjectPutRequest request{key_, source, 1, Sha256Stream::HexOf(&byte, 1)};
    auto task = std::async(std::launch::async, [this, request]() { return store_->Put(request); });
    {
        struct ReleaseOnExit
        {
            std::promise<void>& signal;
            ~ReleaseOnExit() { signal.set_value(); }
        } cleanup{release};
        ASSERT_EQ(entered.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        const auto cutoff = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() + 3600000;
        EXPECT_EQ(store_->SweepStaleTemp(cutoff), 0);
        EXPECT_EQ(TempCount(), 1U);
    }
    EXPECT_EQ(task.get().size_bytes, 1U);
    EXPECT_EQ(TempCount(), 0U);
}

/**
 * 测试思路：只回收受管理且超过宽限期的 tmp，目录扫描可重复执行。
 * 示例：UUID.tmp mtime=1 秒被删，foreign.txt 保留；第二次扫描不再删除。
 */
TEST_F(HistoryStorage, SweepDeletesOnlyExpiredManagedTemporaryFiles)
{
    const auto stale = root_ / "tmp" / (GenerateUuidV7() + ".tmp");
    { std::ofstream out(stale); out << "old"; }
    { std::ofstream out(root_ / "tmp" / "foreign.txt"); out << "keep"; }
    const struct timespec times[2]{{1, 0}, {1, 0}};
    ASSERT_EQ(::utimensat(AT_FDCWD, stale.c_str(), times, 0), 0);
    EXPECT_EQ(store_->SweepStaleTemp(2000), 1);
    EXPECT_EQ(store_->SweepStaleTemp(2000), 0);
    EXPECT_TRUE(std::filesystem::exists(root_ / "tmp" / "foreign.txt"));
}

} // namespace
