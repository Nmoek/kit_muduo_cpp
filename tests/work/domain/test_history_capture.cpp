/**
 * @file test_history_capture.cpp
 * @brief 历史接纳屏障、运行隔离与有界队列测试
 * @author Kewin Li
 */
#include "domain/protocol_interaction_hub.h"
#include "base/util.h"
#include "net/http/http_context.h"
#include "net/buffer.h"
#include <sstream>

#include "gtest/gtest.h"

#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>
#include <set>
#include <thread>

namespace {

using namespace kit_domain;
using namespace kit_muduo;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

HistoryRuntimeBinding Binding(uint64_t generation = 1)
{ return {12, 7, generation, GenerateUuidV7(), false}; }

ProtocolInteractionObservation Observation(uint64_t generation = 1)
{
    ProtocolInteractionObservation observation;
    observation.project_id = 12; observation.protocol_id = 34;
    observation.scope = InteractionScope::kProtocol;
    observation.protocol_type = ProtocolType::kCustomTcp;
    observation.runtime_generation = generation;
    observation.time_ms = observation.request_received_ms = 100;
    observation.peer_ip = "::1"; observation.peer_port = 1234;
    observation.request.wire_bytes = FreezeSharedBytes(std::vector<uint8_t>{1, 2, 3});
    observation.request.body_ranges = {{0, 3}};
    observation.request.body_size = 3;
    observation.request.expect_body_type = ProtocolBodyType::kBinary;
    return observation;
}

struct Collected
{
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<HistoryInteraction> records;
    std::vector<HistoryDropBatch> gaps;
    HistoryWriteResult Persist(HistoryInteraction&& record)
    {
        std::lock_guard<std::mutex> lock(mutex);
        records.push_back(std::move(record)); condition.notify_all(); return {};
    }
    HistoryResult<void> Drop(const HistoryDropBatch& batch)
    {
        std::lock_guard<std::mutex> lock(mutex);
        gaps.push_back(batch); condition.notify_all(); return {};
    }
    bool WaitRecords(size_t count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, 3s, [&]() { return records.size() >= count; });
    }
};

struct Gate
{
    std::mutex mutex;
    std::condition_variable condition;
    bool entered{false};
    bool released{false};
    void Block()
    {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true; condition.notify_all();
        condition.wait(lock, [&]() { return released; });
    }
    bool WaitEntered()
    {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, 3s, [&]() { return entered; });
    }
    void Release()
    { std::lock_guard<std::mutex> lock(mutex); released = true; condition.notify_all(); }
};

struct ReleaseOnExit
{
    Gate& gate;
    ~ReleaseOnExit() { gate.Release(); }
};

/**
 * 测试思路：把写入阻塞在 persist 内，监控必须仍统计在途记录及 retained-bytes；排空后队列归零。
 * 示例：一条 3 字节 wire -> enqueued=1、queue_records=1；放行后 persisted=1、queue_bytes=0。
 */
TEST(HistoryCapture, StatisticsIncludeInflightOwnershipAndSettledWrites)
{
    Collected collected;
    Gate gate;
    HistoryCaptureSink sink({}, [&](HistoryInteraction&& record) {
        gate.Block(); return collected.Persist(std::move(record));
    }, [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    ReleaseOnExit cleanup{gate};
    const auto binding=Binding();
    sink.registerSession(binding); sink.start(); sink.publish(Observation());
    ASSERT_TRUE(gate.WaitEntered());
    const auto inflight=sink.statistics();
    EXPECT_TRUE(inflight.worker_running);
    EXPECT_EQ(inflight.enqueued_total,1U);
    EXPECT_EQ(inflight.persisted_total,0U);
    EXPECT_EQ(inflight.queue_records,1U);
    EXPECT_GE(inflight.queue_bytes,3U);
    sink.closeAdmission(binding.session_id); gate.Release();
    ASSERT_TRUE(sink.drainSession(binding.session_id,Clock::now()+3s).ok());
    const auto drained=sink.statistics();
    EXPECT_EQ(drained.persisted_total,1U);
    EXPECT_EQ(drained.persist_failed_total,0U);
    EXPECT_EQ(drained.queue_records,0U);
    EXPECT_EQ(drained.queue_bytes,0U);
    EXPECT_EQ(drained.queue_oldest_age_ms,0);
    ASSERT_TRUE(sink.stop().ok());
    EXPECT_FALSE(sink.statistics().worker_running);
}

/**
 * 测试思路：worker 输入直接来自完整 Observation，展示 cache 即使失效也不参与历史判定。
 * 示例：没有实时 cache 的 {1,2,3} 请求仍写出原 owner、side 坐标和 IPv6 peer。
 */
TEST(HistoryCapture, ObservationConversionPreservesOwnerLayoutAndPeer)
{
    const auto binding = Binding();
    const auto observation = Observation();
    const auto result = BuildHistoryInteraction(observation, binding);
    ASSERT_TRUE(result.ok()) << result.error.message;
    EXPECT_EQ(result.val.capture.request, observation.request.wire_bytes);
    EXPECT_EQ(result.val.session_id, binding.session_id);
    EXPECT_EQ(result.val.runtime_generation, 1U);
    EXPECT_EQ(result.val.request_length, 3U);
    EXPECT_EQ(result.val.response_offset, 3U);
    EXPECT_EQ(result.val.peer_ip, "::1");
    EXPECT_EQ(result.val.peer_port, 1234);
    ASSERT_EQ(result.val.payload_refs.size(), 1U);
    EXPECT_EQ(result.val.payload_refs.front().source_object_id, result.val.object_id);
    EXPECT_EQ(result.val.payload_refs.front().ranges.front().offset, 0U);
    EXPECT_TRUE(IsCanonicalUuid(result.val.record_id));
}

/**
 * 测试思路：非法元数据/超限不能冒充成功历史，诊断样本必须明确不完整。
 * 示例：range {2,2} 越过 3 字节；over_limit 返回 kOverLimit；error sample 不建 payload。
 */
TEST(HistoryCapture, InvalidRangesAndOverLimitFailWhileSamplesRemainExplicit)
{
    auto observation = Observation();
    const auto binding = Binding();
    observation.request.body_ranges = {{2, 2}};
    EXPECT_FALSE(BuildHistoryInteraction(observation, binding).ok());
    observation.request.wire_over_limit = true;
    EXPECT_EQ(BuildHistoryInteraction(observation, binding).error.code, HistoryErrorCode::kOverLimit);
    observation.request.wire_over_limit = false;
    observation.request.wire_truncated = true;
    const auto sample = BuildHistoryInteraction(observation, binding);
    ASSERT_TRUE(sample.ok());
    EXPECT_TRUE(sample.val.payload_refs.empty());
    EXPECT_EQ((*sample.val.protocol_meta)["request"]["capture_status"], "error_sample");
}

/**
 * 测试思路：暂停必须包含正在执行的持久化，返回超时时关闸仍有效。
 * 示例：A 在 persist 中阻塞，close 后 drain 超时；新 B 不接纳，放行 A 后 drain 成功。
 */
TEST(HistoryCapture, DrainIncludesInflightWriteAndKeepsAdmissionClosedOnTimeout)
{
    Collected collected;
    Gate gate;
    HistoryCaptureSink sink({}, [&](HistoryInteraction&& record) {
        gate.Block(); return collected.Persist(std::move(record));
    }, [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    ReleaseOnExit cleanup{gate};
    const auto binding = Binding();
    sink.registerSession(binding); sink.start(); sink.publish(Observation());
    ASSERT_TRUE(gate.WaitEntered());
    sink.closeAdmission(binding.session_id);
    EXPECT_FALSE(sink.drainSession(binding.session_id, Clock::now() + 20ms).ok());
    EXPECT_TRUE(sink.isDraining(binding.session_id));
    sink.publish(Observation());
    EXPECT_EQ(sink.queuedRecords(), 1U);
    gate.Release();
    ASSERT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    EXPECT_FALSE(sink.isDraining(binding.session_id));
    EXPECT_EQ(sink.queuedRecords(), 0U);
    EXPECT_EQ(sink.queuedBytes(), 0U);
    EXPECT_EQ(collected.records.size(), 1U);
    EXPECT_TRUE(sink.stop().ok());
}

/**
 * 测试思路：记录数限制包括在途写入，不能一 pop 就返还其内存/槽位。
 * 示例：上限 2，A 阻塞、B 入队、C/D 丢弃，关闸排空后 2 记录、合计 2 条/6 字节 gap。
 */
TEST(HistoryCapture, QueueRecordLimitIncludesInflightAndAggregatesDrops)
{
    Collected collected; Gate gate;
    HistoryCaptureSinkConfig config; config.queue_max_records = 2;
    HistoryCaptureSink sink(config, [&](HistoryInteraction&& record) {
        gate.Block(); return collected.Persist(std::move(record));
    }, [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    ReleaseOnExit cleanup{gate};
    const auto binding = Binding(); sink.registerSession(binding); sink.start();
    sink.publish(Observation()); ASSERT_TRUE(gate.WaitEntered());
    sink.publish(Observation()); sink.publish(Observation()); sink.publish(Observation());
    EXPECT_EQ(sink.queuedRecords(), 2U);
    EXPECT_EQ(sink.droppedRecords(), 2U);
    sink.closeAdmission(binding.session_id); gate.Release();
    ASSERT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    EXPECT_EQ(collected.records.size(), 2U);
    int64_t drops = 0; uint64_t bytes = 0;
    for(const auto& batch : collected.gaps)
    {
        EXPECT_EQ(batch.reason, HistorySessionGapReason::kQueueFull);
        drops += batch.dropped_records; bytes += batch.dropped_bytes;
    }
    EXPECT_EQ(drops, 2); EXPECT_EQ(bytes, 6U);
}

/**
 * 测试思路：小 size 大 capacity 不能突破内存预算，gap 写入也在 worker 线程。
 * 示例：3 字节 vector reserve 8192，预算 4096，拒绝接纳但仍异步记一次 queue_full。
 */
TEST(HistoryCapture, QueueByteLimitCountsRetainedCapacityAndReportsOffProducerThread)
{
    Collected collected;
    const auto producer = std::this_thread::get_id();
    std::atomic_bool off_thread{false};
    HistoryCaptureSinkConfig config; config.queue_max_bytes = 4096;
    HistoryCaptureSink sink(config, [&](HistoryInteraction&& record) { return collected.Persist(std::move(record)); },
        [&](const HistoryDropBatch& batch) {
            off_thread = std::this_thread::get_id() != producer;
            return collected.Drop(batch);
        });
    const auto binding = Binding(); sink.registerSession(binding); sink.start();
    auto observation = Observation(); std::vector<uint8_t> bytes{1, 2, 3}; bytes.reserve(8192);
    observation.request.wire_bytes = FreezeSharedBytes(std::move(bytes));
    EXPECT_GE(RetainedObservationBytes(observation), 8192U);
    sink.publish(observation); sink.closeAdmission(binding.session_id);
    ASSERT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    EXPECT_TRUE(collected.records.empty()); EXPECT_TRUE(off_thread);
    ASSERT_EQ(collected.gaps.size(), 1U);
    EXPECT_EQ(collected.gaps.front().dropped_bytes, 3U);
    EXPECT_EQ(sink.queuedBytes(), 0U);
}

/**
 * 测试思路：drop 写入失败不能在排空中消失，重试沿用相同批次 ID/内容。
 * 示例：首次 drop 失败、第二次成功；drain 等到成功，两个回调的 ID 和计数一致。
 */
TEST(HistoryCapture, GapRetriesKeepStableIdentityAndDrainWaitsForSuccess)
{
    Collected collected;
    std::atomic<int> attempts{0};
    std::vector<HistoryDropBatch> calls;
    HistoryCaptureSinkConfig config; config.queue_max_bytes = 1;
    HistoryCaptureSink sink(config, [](HistoryInteraction&&) { return HistoryWriteResult{}; },
        [&](const HistoryDropBatch& batch) -> HistoryResult<void> {
            calls.push_back(batch);
            if(attempts++ == 0) { return {{HistoryErrorCode::kStorageFailed, "retry"}}; }
            return collected.Drop(batch);
        });
    const auto binding = Binding(); sink.registerSession(binding); sink.start();
    sink.publish(Observation()); sink.closeAdmission(binding.session_id);
    ASSERT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls[0].id, calls[1].id);
    EXPECT_EQ(calls[0].dropped_records, calls[1].dropped_records);
    EXPECT_EQ(calls[0].binding.runtime_generation, 1U);
}

/**
 * 测试思路：persist 返回未保存的 gap 时，记录已结束但 session 仍不可报告排空成功。
 * 示例：retry_drop 回调被阻塞，drain 超时；放行 gap 后排空完成，预算归零。
 */
TEST(HistoryCapture, PersistFailureRetainsUnsavedGapInDrainBoundary)
{
    Gate gap_gate;
    HistoryCaptureSink sink({}, [](HistoryInteraction&& record) {
        HistoryWriteResult result;
        result.error = {HistoryErrorCode::kStorageFailed, "database unavailable"};
        HistoryDropBatch batch;
        batch.id = record.record_id; batch.session_id = record.session_id;
        batch.reason = HistorySessionGapReason::kPersistFailed;
        batch.from_ms = batch.to_ms = 100; batch.dropped_records = 1;
        batch.dropped_bytes = record.bundleSize(); result.retry_drop = batch;
        return result;
    }, [&](const HistoryDropBatch&) { gap_gate.Block(); return HistoryResult<void>{}; });
    ReleaseOnExit cleanup{gap_gate};
    const auto binding = Binding(); sink.registerSession(binding); sink.start(); sink.publish(Observation());
    ASSERT_TRUE(gap_gate.WaitEntered()); sink.closeAdmission(binding.session_id);
    EXPECT_FALSE(sink.drainSession(binding.session_id, Clock::now() + 20ms).ok());
    EXPECT_TRUE(sink.isDraining(binding.session_id));
    gap_gate.Release();
    EXPECT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    EXPECT_EQ(sink.queuedBytes(), 0U);
}

/**
 * 测试思路：运行代号隔离早于 worker，不让停止服务的迟到回调落入后续会话。
 * 示例：代号 1 关闸排空后注册代号 2；旧回调拒绝，新回调恰写入新 session。
 */
TEST(HistoryCapture, RuntimeGenerationRejectsLateCallbacksAndAllowsNewSession)
{
    Collected collected;
    HistoryCaptureSink sink({}, [&](HistoryInteraction&& record) { return collected.Persist(std::move(record)); },
        [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    const auto old = Binding(); sink.registerSession(old); sink.start();
    sink.publish(Observation()); sink.closeAdmission(old.session_id);
    ASSERT_TRUE(sink.drainSession(old.session_id, Clock::now() + 3s).ok());
    const auto next = Binding(2); sink.registerSession(next);
    sink.publish(Observation(1)); sink.publish(Observation(2));
    sink.closeAdmission(next.session_id);
    ASSERT_TRUE(sink.drainSession(next.session_id, Clock::now() + 3s).ok());
    ASSERT_EQ(collected.records.size(), 2U);
    EXPECT_EQ(collected.records.front().session_id, old.session_id);
    EXPECT_EQ(collected.records.back().session_id, next.session_id);
    EXPECT_NO_THROW(sink.unregisterRuntime(12, 1));
    EXPECT_NO_THROW(sink.unregisterRuntime(12, 2));
}

/**
 * 测试思路：持久化异常不能杀死 worker 或留下永不归还的配额；用明确失败 gap 留证。
 * 示例：persist 抛错，drain 仍等 gap 成功后返回，drop reason=persist_failed，队列空。
 */
TEST(HistoryCapture, PersistExceptionsBecomeGapsAndReleaseReservations)
{
    Collected collected;
    HistoryCaptureSink sink({}, [](HistoryInteraction&&) -> HistoryWriteResult {
        throw std::runtime_error("injected storage exception");
    }, [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    const auto binding = Binding(); sink.registerSession(binding); sink.start(); sink.publish(Observation());
    sink.closeAdmission(binding.session_id);
    ASSERT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    EXPECT_EQ(sink.queuedRecords(), 0U); EXPECT_EQ(sink.queuedBytes(), 0U);
    ASSERT_EQ(collected.gaps.size(), 1U);
    EXPECT_EQ(collected.gaps.front().reason, HistorySessionGapReason::kPersistFailed);
    EXPECT_EQ(collected.gaps.front().dropped_records, 1);
}

/**
 * 测试思路：关闸后可安全恢复；未关闸 drain 不允许伪成功，重复启动被拒绝。
 * 示例：drain(open) 返回 conflict，close/drain/open 后第二条被接纳，start 两次抛错。
 */
TEST(HistoryCapture, AdmissionLifecycleRejectsUnsafeOperations)
{
    Collected collected;
    HistoryCaptureSink sink({}, [&](HistoryInteraction&& record) { return collected.Persist(std::move(record)); },
        [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    const auto binding = Binding(); sink.registerSession(binding); sink.start();
    EXPECT_THROW(sink.start(), std::logic_error);
    EXPECT_EQ(sink.drainSession(binding.session_id, Clock::now()).error.code, HistoryErrorCode::kConflict);
    sink.closeAdmission(binding.session_id);
    EXPECT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 1s).ok());
    EXPECT_GT(sink.openAdmission(binding.session_id), 0);
    sink.publish(Observation()); ASSERT_TRUE(collected.WaitRecords(1));
    sink.closeAdmission(binding.session_id);
    EXPECT_TRUE(sink.drainSession(binding.session_id, Clock::now() + 3s).ok());
    EXPECT_TRUE(sink.stop().ok());
    EXPECT_THROW(sink.openAdmission(binding.session_id), std::logic_error);
}


/**
 * 测试思路：multipart part 的 logical 偏移映射回本 side 的 wire，chunk framing 不属于 part。
 * 示例：每 3 字节一个 chunk，两个同名 part 分别为 hello/PNG；part ranges 可跨多个 chunk。
 */
TEST(HistoryCapture, MultipartPartsMapThroughChunkRangesAndPreserveDuplicateFields)
{
    const std::string body = "--XYZ\r\nContent-Disposition: form-data; name=\"item\"\r\n\r\nhello\r\n"
        "--XYZ\r\nContent-Disposition: form-data; name=\"item\"; filename=\"a.png\"\r\n"
        "Content-Type: image/png\r\n\r\nPNG\r\n--XYZ--\r\n";
    std::ostringstream out;
    out << "POST / HTTP/1.1\r\nContent-Type: multipart/form-data; boundary=XYZ\r\nTransfer-Encoding: chunked\r\n\r\n";
    for(size_t i = 0; i < body.size(); i += 3)
    { const size_t count = std::min<size_t>(3, body.size() - i); out << std::hex << count << "\r\n" << body.substr(i, count) << "\r\n"; }
    out << "0\r\n\r\n";
    kit_muduo::http::HttpParseLimits limits; limits.capture_wire = true;
    kit_muduo::http::HttpContext context(limits);
    ASSERT_TRUE(context.parseRequest(out.str(), TimeStamp(100)));
    ASSERT_TRUE(context.gotAll());
    auto capture = context.takeWireCapture();
    auto observation = Observation();
    observation.protocol_type = ProtocolType::kHttp;
    observation.request.wire_bytes = capture.bytes;
    observation.request.body_ranges = capture.body_ranges;
    observation.request.body_size = capture.body_size;
    observation.request.content_meta = context.request()->contentMeta();
    const auto result = BuildHistoryInteraction(observation, Binding());
    ASSERT_TRUE(result.ok()) << result.error.message;
    ASSERT_EQ(result.val.payload_refs.size(), 3U);
    const auto& text = result.val.payload_refs[1];
    const auto& image = result.val.payload_refs[2];
    EXPECT_EQ(text.ref_kind, HistoryPayloadRefKind::kMultipartPart);
    EXPECT_EQ(text.part_index, 0); EXPECT_EQ(image.part_index, 1);
    EXPECT_EQ(text.source_meta->field_name, "item");
    EXPECT_EQ(image.source_meta->field_name, "item");
    EXPECT_EQ(image.source_meta->filename, "a.png");
    EXPECT_EQ(image.content_kind, InteractionPayloadKind::kImage);
    SharedByteRanges text_view(capture.bytes, text.ranges);
    SharedByteRanges image_view(capture.bytes, image.ranges);
    EXPECT_EQ(text_view.Prefix(100), (std::vector<uint8_t>{'h','e','l','l','o'}));
    EXPECT_EQ(image_view.Prefix(100), (std::vector<uint8_t>{'P','N','G'}));
    EXPECT_GT(text.ranges.size(), 1U);
}

/**
 * 测试思路：错误 multipart 仍保留 whole body 和真实 wire，part 解析失败不伪造 part refs。
 * 示例：boundary 不闭合返回 parse_state=failed，同时整个 body 仍可下载。
 */
TEST(HistoryCapture, MalformedMultipartKeepsWholeBodyAndReportsParseFailure)
{
    auto observation = Observation(); observation.protocol_type = ProtocolType::kHttp;
    observation.request.content_meta = kit_muduo::http::ParseHttpContentType("multipart/form-data; boundary=x");
    const auto result = BuildHistoryInteraction(observation, Binding());
    ASSERT_TRUE(result.ok()); ASSERT_EQ(result.val.payload_refs.size(), 1U);
    EXPECT_EQ(result.val.payload_refs.front().parse_state, HistoryPayloadParseState::kFailed);
    EXPECT_FALSE(result.val.payload_refs.front().parse_error.empty());
    EXPECT_EQ(result.val.capture.request, observation.request.wire_bytes);
}

/**
 * 测试思路：样本已完整保存不等于成功报文，error_sample 标志独立于 truncated。
 * 示例：畸形 3 字节未被采样截断，仍不创建可被误解的 body payload。
 */
TEST(HistoryCapture, CompleteDiagnosticSampleIsStillNotAValidPayload)
{
    auto observation = Observation(); observation.request.wire_error_sample = true;
    const auto result = BuildHistoryInteraction(observation, Binding());
    ASSERT_TRUE(result.ok()); EXPECT_TRUE(result.val.payload_refs.empty());
    EXPECT_EQ((*result.val.protocol_meta)["request"]["capture_status"], "error_sample");
    EXPECT_FALSE((*result.val.protocol_meta)["request"]["truncated"].get<bool>());
}


/**
 * 测试思路：数据库返回结果不确定时，不允许把 accepted 记录当成已经排空或伪造丢弃 gap。
 * 示例：persist 返回 unavailable 且无可确认 loss，admission 关闭，drain/stop 明确失败。
 */
TEST(HistoryCapture, UncertainPersistenceClosesAdmissionAndCannotReportSuccessfulDrain)
{
    std::promise<void> called; auto future=called.get_future();
    HistoryCaptureSink sink({},[&](HistoryInteraction&&) {
        called.set_value();
        return HistoryWriteResult{{HistoryErrorCode::kUnavailable,"pending transaction requires recovery"},std::nullopt};
    },[](const HistoryDropBatch&) { return HistoryResult<void>{}; });
    const auto binding=Binding(); sink.registerSession(binding); sink.start(); sink.publish(Observation());
    ASSERT_EQ(future.wait_for(3s),std::future_status::ready);
    sink.closeAdmission(binding.session_id);
    EXPECT_FALSE(sink.drainSession(binding.session_id,Clock::now()+3s).ok());
    EXPECT_TRUE(sink.isDraining(binding.session_id));
    EXPECT_EQ(sink.unreportedDrops(),1U);
    EXPECT_FALSE(sink.stop().ok());
}


/**
 * 测试思路：停机 deadline 到期后丢弃尚未执行的条目，gap 字节统计用实际 wire 大小。
 * 示例：A 在途阻塞、B wire=3/capacity=8192 等待，stop 超时后 B 的 shutdown_drop 必须为 3 字节。
 */
TEST(HistoryCapture, ShutdownDropCountsLogicalWireBytesRatherThanRetainedCapacity)
{
    Collected collected; Gate gate; HistoryCaptureSinkConfig config; config.stop_drain_timeout_ms=10;
    HistoryCaptureSink sink(config,[&](HistoryInteraction&& record) { gate.Block(); return collected.Persist(std::move(record)); },
        [&](const HistoryDropBatch& batch) { return collected.Drop(batch); });
    ReleaseOnExit cleanup{gate};
    const auto binding=Binding(); sink.registerSession(binding); sink.start(); sink.publish(Observation());
    ASSERT_TRUE(gate.WaitEntered()); auto second=Observation(); std::vector<uint8_t> bytes{1,2,3}; bytes.reserve(8192);
    second.request.wire_bytes=FreezeSharedBytes(std::move(bytes)); sink.publish(second);
    auto stopped=std::async(std::launch::async,[&]() { return sink.stop(); });
    for(int i=0;i<3000 && !sink.isDraining(binding.session_id);++i) { std::this_thread::sleep_for(1ms); }
    if(!sink.isDraining(binding.session_id)) { gate.Release(); FAIL() << "stop did not close admission"; }
    std::this_thread::sleep_for(20ms); gate.Release();
    ASSERT_EQ(stopped.wait_for(3s),std::future_status::ready); EXPECT_TRUE(stopped.get().ok());
    ASSERT_EQ(collected.gaps.size(),1U);
    EXPECT_EQ(collected.gaps[0].reason,HistorySessionGapReason::kShutdownDrop);
    EXPECT_EQ(collected.gaps[0].dropped_bytes,3U); EXPECT_EQ(collected.gaps[0].dropped_records,1);
    EXPECT_EQ(sink.queuedBytes(),0U);
}

} // namespace
