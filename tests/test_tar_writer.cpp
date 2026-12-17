/**
 * @file test_tar_writer.cpp
 * @brief libarchive ustar 与现有 zstd 的互读及失败路径测试
 * @author Kewin Li
 */
#include "base/tar_writer.h"
#include "base/zstd_compression.h"

#include "gtest/gtest.h"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <limits>
#include <map>
#include <stdexcept>
#include <vector>

using namespace kit_muduo;

namespace {

TarWriter::Sink Append(std::vector<uint8_t>& output)
{
    return [&output](Span<const uint8_t> block) {
        output.insert(output.end(), block.begin(), block.end());
        return true;
    };
}

bool WriteEntry(TarWriter& writer, const std::string& name, const std::vector<uint8_t>& data)
{
    if(!writer.BeginEntry(name, data.size(), 1777000000)) { return false; }
    for(size_t offset = 0; offset < data.size();)
    {
        const auto length = std::min<size_t>(7, data.size() - offset);
        if(!writer.WriteData({data.data() + offset, length})) { return false; }
        offset += length;
    }
    return writer.EndEntry();
}

std::map<std::string, std::vector<uint8_t>> ReadArchive(const std::vector<uint8_t>& bytes)
{
    auto* raw = archive_read_new();
    std::unique_ptr<struct archive, int(*)(struct archive*)> reader(raw, archive_read_free);
    if(!raw || archive_read_support_filter_none(raw) != ARCHIVE_OK
       || archive_read_support_format_tar(raw) != ARCHIVE_OK
       || archive_read_open_memory(raw, bytes.data(), bytes.size()) != ARCHIVE_OK)
    {
        throw std::runtime_error("cannot open generated tar with libarchive reader");
    }
    std::map<std::string, std::vector<uint8_t>> contents;
    struct archive_entry* entry = nullptr;
    int state;
    while((state = archive_read_next_header(raw, &entry)) == ARCHIVE_OK)
    {
        EXPECT_EQ(archive_format(raw), ARCHIVE_FORMAT_TAR_USTAR);
        EXPECT_EQ(archive_entry_filetype(entry), AE_IFREG);
        EXPECT_EQ(archive_entry_perm(entry), 0644);
        EXPECT_EQ(archive_entry_uid(entry), 0);
        EXPECT_EQ(archive_entry_gid(entry), 0);
        EXPECT_EQ(archive_entry_mtime(entry), 1777000000);
        const auto* user = archive_entry_uname(entry);
        EXPECT_TRUE(!user || !*user);
        const auto* group = archive_entry_gname(entry);
        EXPECT_TRUE(!group || !*group);
        std::vector<uint8_t> data;
        uint8_t chunk[4096];
        for(;;)
        {
            const auto count = archive_read_data(raw, chunk, sizeof(chunk));
            if(count < 0) { throw std::runtime_error("cannot read generated tar member"); }
            if(count == 0) { break; }
            data.insert(data.end(), chunk, chunk + count);
        }
        contents.emplace(archive_entry_pathname(entry), std::move(data));
    }
    if(state != ARCHIVE_EOF) { throw std::runtime_error("generated tar did not end cleanly"); }
    return contents;
}

} // namespace

/**
 * 测试思路：不含成员的 writer 仍生成有效结束块，由独立读取 API 验证 EOF。
 * 示例：Finish -> 至少 1024 个零字节；读取到的成员集合为空。
 */
TEST(TarWriter, EmptyArchiveHasValidEndBlocks)
{
    std::vector<uint8_t> bytes;
    TarWriter writer(Append(bytes));
    ASSERT_TRUE(writer.Finish()) << writer.error();
    ASSERT_GE(bytes.size(), 1024U);
    EXPECT_EQ(bytes.size() % 512, 0U);
    EXPECT_TRUE(std::all_of(bytes.end() - 1024, bytes.end(), [](uint8_t value) { return value == 0; }));
    EXPECT_TRUE(ReadArchive(bytes).empty());
}

/**
 * 测试思路：让 libarchive reader 校验格式和完整内容，不自行解析 tar 头做对拍。
 * 示例：空 JSONL、512 字节 request、513 字节 response，7 字节分块写入仍准确对齐。
 */
TEST(TarWriter, EmptyAndBlockBoundaryMembersRoundTripWithFixedMetadata)
{
    const std::string prefix = "raw/018f4f20-1f1d-7b65-9d11-7b6d5f5e0a01/";
    const std::map<std::string, std::vector<uint8_t>> expected{
        {"manifest.json", {'{', '}'}}, {"records.jsonl", {}},
        {prefix + "request.bin", std::vector<uint8_t>(512, 0)},
        {prefix + "response.bin", std::vector<uint8_t>(513, 255)}};
    std::vector<uint8_t> bytes;
    TarWriter writer(Append(bytes));
    for(const auto& member : expected)
    {
        ASSERT_TRUE(WriteEntry(writer, member.first, member.second)) << writer.error();
    }
    ASSERT_TRUE(writer.Finish()) << writer.error();
    EXPECT_EQ(ReadArchive(bytes), expected);
    EXPECT_EQ(bytes.size() % 512, 0U);
}

/**
 * 测试思路：路径检查在任何成员数据写出前执行，拒绝 Unix/Windows 路径别名。
 * 示例：/abs、../x、raw//x、C:/x、反斜杠、NUL、100 字节路径全部失败。
 */
TEST(TarWriter, UnsafeAndUnrepresentableMemberHeadersAreRejected)
{
    const std::vector<std::string> names{"/abs", "../x", "raw/../x", ".", "raw//x",
        "raw\\x", "C:/x", std::string("raw/x\0z", 7), std::string(100, 'x')};
    for(const auto& name : names)
    {
        TarWriter writer([](Span<const uint8_t>) { return true; });
        EXPECT_FALSE(writer.BeginEntry(name, 0, 0)) << name;
        EXPECT_TRUE(writer.failed());
    }
    TarWriter writer([](Span<const uint8_t>) { return true; });
    EXPECT_FALSE(writer.BeginEntry("huge.bin", std::numeric_limits<uint64_t>::max(), 0));
}

/**
 * 测试思路：显式校验短读，不能接受 libarchive 自动补零凑足声明长度。
 * 示例：声明 3 字节，只写 2，EndEntry/Finish 均失败，后续写入不再调用 sink。
 */
TEST(TarWriter, ShortMemberDataIsRejectedBeforeLibraryPadding)
{
    size_t callbacks = 0;
    TarWriter writer([&callbacks](Span<const uint8_t>) { ++callbacks; return true; });
    ASSERT_TRUE(writer.BeginEntry("short.bin", 3, 0));
    const uint8_t bytes[]{1, 2};
    ASSERT_TRUE(writer.WriteData({bytes, sizeof(bytes)}));
    EXPECT_FALSE(writer.EndEntry());
    const auto before = callbacks;
    EXPECT_FALSE(writer.Finish());
    EXPECT_FALSE(writer.WriteData({bytes, 1}));
    EXPECT_EQ(callbacks, before);
}

/**
 * 测试思路：写入超过声明长度或在错误生命周期中操作，都不能生成成功归档。
 * 示例：未 Begin 就写、未 End 就 Finish、结束后新成员、声明 0 却写 1 均失败。
 */
TEST(TarWriter, InvalidLifecycleAndOversizedDataPoisonWriter)
{
    const uint8_t byte = 1;
    {
        TarWriter writer([](Span<const uint8_t>) { return true; });
        EXPECT_FALSE(writer.WriteData({&byte, 1}));
    }
    {
        TarWriter writer([](Span<const uint8_t>) { return true; });
        ASSERT_TRUE(writer.BeginEntry("open.bin", 0, 0));
        EXPECT_FALSE(writer.Finish());
    }
    {
        TarWriter writer([](Span<const uint8_t>) { return true; });
        ASSERT_TRUE(writer.Finish());
        EXPECT_FALSE(writer.BeginEntry("late.bin", 0, 0));
    }
    {
        TarWriter writer([](Span<const uint8_t>) { return true; });
        ASSERT_TRUE(writer.BeginEntry("empty.bin", 0, 0));
        EXPECT_FALSE(writer.WriteData({&byte, 1}));
    }
}

/**
 * 测试思路：延迟到 close 的 sink 错误也必须传回调用方，失败后不继续写出。
 * 示例：1 字节成员进入库缓冲，Finish 刷出时 sink=false，writer 保留错误。
 */
TEST(TarWriter, BufferedOutputFailureIsReportedAtFinish)
{
    size_t callbacks = 0;
    TarWriter writer([&callbacks](Span<const uint8_t>) { ++callbacks; return false; });
    ASSERT_TRUE(WriteEntry(writer, "small.bin", {1}));
    EXPECT_FALSE(writer.Finish());
    EXPECT_TRUE(writer.failed());
    EXPECT_FALSE(writer.error().empty());
    EXPECT_FALSE(writer.Finish());
    EXPECT_EQ(callbacks, 1U);
}

/**
 * 测试思路：C++ sink 异常必须在桥接回调捕获，不穿过 libarchive 的 C 调用栈。
 * 示例：sink 抛 runtime_error，Finish 只返回 false，进程不崩溃且有错误描述。
 */
TEST(TarWriter, SinkExceptionsDoNotEscapeThroughCFrames)
{
    TarWriter writer([](Span<const uint8_t>) -> bool { throw std::runtime_error("disk failure"); });
    ASSERT_TRUE(WriteEntry(writer, "small.bin", {1}));
    bool success = true;
    EXPECT_NO_THROW(success = writer.Finish());
    EXPECT_FALSE(success);
    EXPECT_TRUE(writer.failed());
    EXPECT_FALSE(writer.error().empty());
}

/**
 * 测试思路：真实串联 tar 回调和现有 zstd，再反向解压/读 tar 验证收尾完整。
 * 示例：16 MiB 全零成员会有很高压缩比，完整还原后与原 payload 逐字节一致。
 */
TEST(TarWriter, ZstdPipelineFinishesAndPreservesLargeCompressibleMember)
{
    const std::vector<uint8_t> payload(16 * 1024 * 1024, 0);
    ZstdCompressionCodec codec(ZstdCodecOptions{3, true});
    auto compressor = codec.createCompressor();
    std::vector<uint8_t> compressed;
    const auto compressed_sink = [&compressed](Span<const uint8_t> block) {
        compressed.insert(compressed.end(), block.begin(), block.end());
        return CompressionCallbackResult::Ok();
    };
    TarWriter writer([&compressor, &compressed_sink](Span<const uint8_t> block) {
        return compressor->write(block, compressed_sink).ok();
    });
    ASSERT_TRUE(writer.BeginEntry("payload.bin", payload.size(), 1777000000));
    for(size_t offset = 0; offset < payload.size(); offset += 65536)
    {
        ASSERT_TRUE(writer.WriteData({payload.data() + offset, 65536})) << writer.error();
    }
    ASSERT_TRUE(writer.EndEntry());
    ASSERT_TRUE(writer.Finish()) << writer.error();
    ASSERT_TRUE(compressor->finish(compressed_sink).ok());
    EXPECT_LT(compressed.size(), 1024U * 1024U);
    std::vector<uint8_t> raw;
    const auto result = codec.decompress({compressed.data(), compressed.size()},
        [&raw](Span<const uint8_t> block) {
            raw.insert(raw.end(), block.begin(), block.end());
            return CompressionCallbackResult::Ok();
        });
    ASSERT_TRUE(result.ok()) << result.message;
    const auto contents = ReadArchive(raw);
    ASSERT_EQ(contents.size(), 1U);
    EXPECT_EQ(contents.at("payload.bin"), payload);
}
