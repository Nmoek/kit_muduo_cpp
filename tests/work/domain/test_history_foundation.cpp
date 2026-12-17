/**
 * @file test_history_foundation.cpp
 * @brief 历史持久化基础契约测试
 * @author Kewin Li
 */
#include "base/sha256.h"
#include "base/shared_bytes.h"
#include "base/util.h"
#include "dao/object_storage.h"
#include "domain/history/history.h"

#include "gtest/gtest.h"

#include <array>
#include <chrono>
#include <limits>
#include <set>
#include <stdexcept>
#include <thread>
#include <type_traits>

using namespace kit_domain;
using namespace kit_muduo;

namespace {

std::vector<uint8_t> ReadAll(kit_dao::ObjectInputStream& stream, size_t chunk_size)
{
    std::vector<uint8_t> output;
    std::vector<uint8_t> chunk(chunk_size);
    for(;;)
    {
        const auto count = stream.Read(chunk.data(), chunk.size());
        if(count == 0) { return output; }
        output.insert(output.end(), chunk.begin(), chunk.begin() + count);
    }
}

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace

/**
 * 测试思路：固定耗时桶必须准确区分边界和超出边界，汇总不能漏掉长时间操作。
 * 示例：1ms、1ms+1ns、100ms、60s+1ns 分别进入桶 0、1、2、6，count=4。
 */
TEST(HistoryFoundation, LatencyHistogramPreservesBoundariesAndTotals)
{
    kit_muduo::LatencyHistogram latency;
    const std::array<uint64_t,4> samples{{1000000,1000001,100000000,60000000001}};
    uint64_t total=0;
    for(const auto value:samples) { latency.Observe(value); total+=value; }
    const auto snapshot=latency.Snapshot();
    EXPECT_EQ(snapshot.count,4U); EXPECT_EQ(snapshot.total_ns,total);
    EXPECT_EQ(snapshot.max_ns,samples.back());
    EXPECT_EQ(snapshot.buckets[0],1U); EXPECT_EQ(snapshot.buckets[1],1U);
    EXPECT_EQ(snapshot.buckets[2],1U); EXPECT_EQ(snapshot.buckets[6],1U);
}

/**
 * 测试思路：用公开 SHA-256 向量核对摘要，分块路径必须与一次性路径相同。
 * 示例：空串 -> e3b0...；"a" + "bc" -> ba78...，不能只做实现自身对拍。
 */
TEST(HistoryFoundation, Sha256MatchesKnownVectorsAcrossChunks)
{
    EXPECT_EQ(Sha256Stream::HexOf(nullptr, 0),
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    Sha256Stream digest;
    digest.Update("a", 1);
    digest.Update(nullptr, 0);
    digest.Update("bc", 2);
    EXPECT_EQ(digest.HexDigest(),
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

/**
 * 测试思路：终结后的上下文不能继续写或重复取摘要；Reset 后恢复可用。
 * 示例：abc -> finalize -> 写 d 抛错 -> reset -> abc 仍得到已知摘要。
 */
TEST(HistoryFoundation, Sha256EnforcesFinalizationAndReset)
{
    Sha256Stream digest;
    EXPECT_THROW(digest.Update(nullptr, 1), std::runtime_error);
    digest.Update("abc", 3);
    const auto expected = digest.HexDigest();
    EXPECT_THROW(digest.Update("d", 1), std::runtime_error);
    EXPECT_THROW(digest.HexDigest(), std::runtime_error);
    digest.Reset();
    digest.Update("abc", 3);
    EXPECT_EQ(digest.HexDigest(), expected);
}

/**
 * 测试思路：冻结接管原分配；视图拥有生命周期，队列计量包含未使用容量。
 * 示例：3 字节 vector reserve 128，清源并释放 owner 变量后视图仍能读到 2/3。
 */
TEST(HistoryFoundation, FrozenViewsOwnBytesWithoutCopyingAllocation)
{
    static_assert(std::is_const<SharedBytes::Ptr::element_type>::value,
        "shared capture must expose immutable bytes");
    std::vector<uint8_t> source{1, 2, 3};
    source.reserve(128);
    const auto* original = source.data();
    auto owner = FreezeSharedBytes(std::move(source));
    source.clear();
    EXPECT_EQ(owner->data(), original);
    EXPECT_GE(owner->retainedBytes(), 128U);
    SharedBytesView view{owner, 1, 2};
    owner.reset();
    ASSERT_TRUE(view.valid());
    EXPECT_EQ(view.data()[0], 2);
    EXPECT_EQ(view.data()[1], 3);
}

/**
 * 测试思路：空视图可安全查询，越界与整数回绕不能构造有效地址。
 * 示例：3 字节 owner 上 {2,2} 或 {UINT64_MAX,2} 无效；空 owner 不解引用。
 */
TEST(HistoryFoundation, SharedViewRejectsBoundsAndHandlesEmptyOwners)
{
    const auto owner = FreezeSharedBytes(std::vector<uint8_t>{1, 2, 3});
    EXPECT_FALSE((SharedBytesView{owner, 2, 2}.valid()));
    EXPECT_FALSE((SharedBytesView{owner, std::numeric_limits<uint64_t>::max(), 2}.valid()));
    EXPECT_EQ((SharedBytesView{owner, 2, 2}.data()), nullptr);
    const SharedBytesView empty;
    EXPECT_TRUE(empty.valid());
    EXPECT_TRUE(empty.empty());
    EXPECT_EQ(empty.data(), nullptr);
    EXPECT_EQ(SharedBytes::Empty(), SharedBytes::Empty());
    EXPECT_EQ((SharedBytesView{SharedBytes::Empty(), 0, 0}.data()), nullptr);
}

/**
 * 测试思路：每个 side 的范围独立校验，chunk framing 中间的间隙允许存在。
 * 示例：wire 121 的 {75,9}/{93,8}/{106,8} 组成 25 字节；wire 64 上 {60,8} 越界。
 */
TEST(HistoryFoundation, PayloadRangesUseSideBoundsAndAllowChunkGaps)
{
    std::string error;
    EXPECT_TRUE(ValidatePayloadRanges({{75, 9}, {93, 8}, {106, 8}}, 121, 25, error));
    EXPECT_TRUE(error.empty());
    EXPECT_FALSE(ValidatePayloadRanges({{60, 8}}, 64, 8, error));
    EXPECT_FALSE(error.empty());
}

/**
 * 测试思路：拒绝不能对应真实有序字节流的元数据，避免重复/错误提取。
 * 示例：重叠 {1,3}/{2,2}、倒序、零长度及累计长度不符均失败；空字段只能使用空集合+size=0。
 */
TEST(HistoryFoundation, PayloadRangesRejectOverlapOrderAndDeclaredSizeMismatch)
{
    std::string error;
    EXPECT_TRUE(ValidatePayloadRanges({}, 64, 0, error));
    EXPECT_FALSE(ValidatePayloadRanges({}, 64, 1, error));
    EXPECT_FALSE(ValidatePayloadRanges({{1, 0}}, 64, 0, error));
    EXPECT_FALSE(ValidatePayloadRanges({{1, 3}, {2, 2}}, 64, 5, error));
    EXPECT_FALSE(ValidatePayloadRanges({{4, 2}, {1, 2}}, 64, 4, error));
    EXPECT_FALSE(ValidatePayloadRanges({{1, 3}}, 64, 4, error));
    EXPECT_FALSE(ValidatePayloadRanges({{std::numeric_limits<uint64_t>::max(), 2}},
        std::numeric_limits<uint64_t>::max(), 2, error));
}

/**
 * 测试思路：合法多语言展示元数据可保留，超长/坏编码不能进入 JSON 存储。
 * 示例：中文文件名有效；filename 257 字节或单个 0xff 非 UTF-8 均失败。
 */
TEST(HistoryFoundation, PayloadMetadataValidatesLengthAndUtf8)
{
    std::string error;
    HistoryPayloadSourceMeta meta{"image/png", "", "file", "现场.png"};
    EXPECT_TRUE(ValidatePayloadSourceMeta(meta, error));
    meta.filename.assign(257, 'x');
    EXPECT_FALSE(ValidatePayloadSourceMeta(meta, error));
    meta.filename.assign(1, static_cast<char>(0xff));
    EXPECT_FALSE(ValidatePayloadSourceMeta(meta, error));
}

/**
 * 测试思路：实体只接受合法迁移，失败不修改状态、封存时间或操作人。
 * 示例：recording -> paused -> recording -> sealed，sealed 后任何操作均失败。
 */
TEST(HistoryFoundation, SessionTransitionsPreserveTerminalStateAndActor)
{
    HistorySession session;
    std::string error;
    EXPECT_FALSE(session.resume(1, error));
    EXPECT_TRUE(session.isRecording());
    ASSERT_TRUE(session.pause(2, error));
    EXPECT_TRUE(session.canExport());
    EXPECT_FALSE(session.pause(3, error));
    ASSERT_TRUE(session.resume(4, error));
    ASSERT_TRUE(session.seal(5, 42, error));
    EXPECT_EQ(session.sealed_at_ms, 5);
    EXPECT_EQ(session.sealed_by_user_id, 42);
    EXPECT_FALSE(session.pause(6, error));
    EXPECT_FALSE(session.resume(6, error));
    EXPECT_FALSE(session.seal(6, 99, error));
    EXPECT_EQ(session.sealed_at_ms, 5);
    EXPECT_EQ(session.sealed_by_user_id, 42);
}

/**
 * 测试思路：系统封存使用 SQL NULL 对应的 optional，不用用户 0 充当系统用户。
 * 示例：paused -> seal(123,nullopt)，sealed_at=123，sealed_by 无值。
 */
TEST(HistoryFoundation, SystemSealingPreservesNullActor)
{
    HistorySession session;
    std::string error;
    ASSERT_TRUE(session.pause(1, error));
    ASSERT_TRUE(session.seal(123, std::nullopt, error));
    EXPECT_EQ(session.sealed_at_ms, 123);
    EXPECT_FALSE(session.sealed_by_user_id.has_value());
}

/**
 * 测试思路：从生成 ID 反解毫秒时间并检查规范位，不要求随机后缀递增。
 * 示例：第 14 字符为 7，第 19 字符为 8/9/a/b，前 48 bit 位于调用时间窗口内。
 */
TEST(HistoryFoundation, UuidV7HasCanonicalVersionVariantAndTimestamp)
{
    const auto before = NowMs();
    const auto id = GenerateUuidV7();
    const auto after = NowMs();
    ASSERT_TRUE(IsCanonicalUuid(id)) << id;
    EXPECT_EQ(id[14], '7');
    EXPECT_NE(std::string("89ab").find(id[19]), std::string::npos);
    std::string timestamp = id.substr(0, 8) + id.substr(9, 4);
    const auto extracted = static_cast<int64_t>(std::stoull(timestamp, nullptr, 16));
    EXPECT_GE(extracted, before);
    EXPECT_LE(extracted, after);
    EXPECT_FALSE(IsCanonicalUuid("018F4f20-1f1d-7b65-9d11-7b6d5f5e0a01"));
    EXPECT_FALSE(IsCanonicalUuid(id + "x"));
}

/**
 * 测试思路：并发调用不共享非线程安全的随机状态，样本不应发生重复。
 * 示例：4 个线程各生成 4096 个 ID，集合应恰有 16384 项；不声称数学零碰撞。
 */
TEST(HistoryFoundation, ConcurrentUuidV7SampleHasNoDuplicates)
{
    std::array<std::vector<std::string>, 4> ids;
    std::vector<std::thread> threads;
    for(size_t index = 0; index < ids.size(); ++index)
    {
        threads.emplace_back([index, &ids]() {
            for(size_t count = 0; count < 4096; ++count)
            {
                ids[index].push_back(GenerateUuidV7());
            }
        });
    }
    for(auto& thread : threads) { thread.join(); }
    std::set<std::string> unique;
    for(const auto& group : ids) { unique.insert(group.begin(), group.end()); }
    EXPECT_EQ(unique.size(), 4U * 4096U);
}

/**
 * 测试思路：上传流跨 request/response 边界读取，不在内存合并两块 owner。
 * 示例：request={0,1,2}、response={255,4}，块长 2/4/20 的输出均为原顺序五字节。
 */
TEST(HistoryFoundation, CaptureInputStreamCrossesSidesAndRewinds)
{
    InteractionWireCapture capture{FreezeSharedBytes(std::vector<uint8_t>{0, 1, 2}),
        FreezeSharedBytes(std::vector<uint8_t>{255, 4})};
    EXPECT_EQ(capture.responseOffset(), 3U);
    kit_dao::WireCaptureInputStream stream(capture);
    EXPECT_EQ(stream.TotalSize(), 5U);
    const std::vector<uint8_t> expected{0, 1, 2, 255, 4};
    for(const auto chunk : {2U, 4U, 20U})
    {
        stream.Rewind();
        EXPECT_EQ(ReadAll(stream, chunk), expected);
    }
}

/**
 * 测试思路：无响应/无请求/两侧都空的记录仍有确定的流语义；调用错误不冒充 EOF。
 * 示例：仅 response={7} 输出 7；空 bundle 正常结束；非零长度的 nullptr 读取抛错。
 */
TEST(HistoryFoundation, CaptureInputStreamHandlesMissingSidesAndRejectsNullBuffer)
{
    kit_dao::WireCaptureInputStream response_only(
        InteractionWireCapture{nullptr, FreezeSharedBytes(std::vector<uint8_t>{7})});
    EXPECT_EQ(ReadAll(response_only, 1), (std::vector<uint8_t>{7}));
    kit_dao::WireCaptureInputStream empty(InteractionWireCapture{});
    EXPECT_TRUE(ReadAll(empty, 1).empty());
    EXPECT_EQ(empty.Read(nullptr, 0), 0U);
    EXPECT_THROW(empty.Read(nullptr, 1), std::invalid_argument);
}


// 思路：区间读/切片保持 owner 和坐标，读取时跳过 framing；保留容量独立于 logical size。
// 示例：wire=ab--cd，ranges=[0,2],[4,2]，Slice(1,2)=bc，仍共享最初的 owner。
TEST(HistoryFoundation, SharedRangesReadSliceAndCapacityPreserveOwnership)
{
    std::vector<uint8_t> wire{'a','b','-','-','c','d'}; wire.reserve(4096);
    auto owner = kit_muduo::FreezeSharedBytes(std::move(wire));
    auto view = std::make_shared<const kit_muduo::SharedByteRanges>(owner,
        std::vector<kit_muduo::ByteRange>{{0,2},{4,2}});
    EXPECT_EQ(view->Prefix(100), (std::vector<uint8_t>{'a','b','c','d'}));
    auto slice = view->Slice(1,2);
    EXPECT_EQ(slice->owner(), owner);
    EXPECT_EQ(slice->Prefix(100), (std::vector<uint8_t>{'b','c'}));
    EXPECT_GE(view->retainedBytes(), 4096U);
    uint8_t tail[4]{};
    EXPECT_EQ(view->Read(3, tail, 4), 1U); EXPECT_EQ(tail[0], 'd');
    EXPECT_EQ(view->Read(4, nullptr, 0), 0U);
    EXPECT_THROW(view->Read(5, tail, 1), std::out_of_range);
    EXPECT_THROW(view->Slice(3,2), std::out_of_range);
    EXPECT_THROW((kit_muduo::SharedByteRanges(owner, {{4,2},{0,2}})), std::invalid_argument);
    EXPECT_EQ(std::vector<uint8_t>(view->begin(), view->end()), view->Prefix(4));
    EXPECT_EQ(*(view->end()-1), 'd');
}
