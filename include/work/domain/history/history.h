/**
 * @file history.h
 * @brief 交互历史领域类型与状态定义
 * @author Kewin Li
 * @version 1.0
 * @date 2026-11-17
 * @copyright Copyright (c) 2026 Kewin Li
 */
#ifndef __KIT_HISTORY_H__
#define __KIT_HISTORY_H__

#include "base/shared_bytes.h"
#include "base/latency_histogram.h"
#include <map>
#include "domain/type.h"
#include "domain/protocol_interaction.h"
#include "nlohmann/json.hpp"

#include <cstddef>
#include <memory>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace kit_domain {

using HistoryRecordId  = std::string;   // UUIDv7 canonical
using HistoryObjectId  = std::string;
using HistorySessionId = std::string;
using HistoryPayloadRefId     = std::string;
using HistoryExportJobId      = std::string;

// ---------------------------------------------------------------------------
// 状态编号：冻结，不得调换
// ---------------------------------------------------------------------------

enum class HistoryObjectKind: int32_t
{
    kWireBundle = 1,
    kExportArchive = 2,
};

enum class HistoryObjectState: int32_t
{
    kPending  = 1,
    kReady    = 2,
    kDeleting = 3,
    kDeleted  = 4,
    kFailed   = 5,
};

enum class HistoryRecordState: int32_t
{
    kPending = 1,
    kReady   = 2,
    kFailed  = 3,
};

/// @brief 录制会话状态；kSealed 为终态
enum class HistorySessionState: int32_t
{
    kRecording = 1,
    kPaused    = 2,
    kSealed    = 3,
};

/// @brief 会话不连续区间的成因
enum class HistorySessionGapReason: int32_t
{
    kManualPause       = 1,  ///< 人工暂停
    kQueueFull         = 2,  ///< 接入队列满，主动丢弃
    kPersistFailed     = 3,  ///< 持久化明确失败
    kCapacityAutoPause = 4,  ///< 全局容量危急，系统自动暂停
    kShutdownDrop      = 5,  ///< 停机 drain 超时丢弃
};

/// @brief 会话操作审计动作
enum class HistorySessionAuditAction: int32_t
{
    kManualPause       = 1,
    kManualResume      = 2,
    kManualSeal        = 3,
    kAutoSealServerStop = 4,
    kAutoSealShutdown  = 5,
    kAutoPauseCapacity = 6,
    kAdminForceSeal    = 7,
    kAdminForceDelete  = 8,
    kAutoSealRecovery  = 9,
    kManualDelete      = 10,
    kAutoEvictSealed   = 11,
};

enum class HistoryExportJobState: int32_t
{
    kPending   = 1,
    kRunning   = 2,
    kCompleted = 3,
    kFailed    = 4,
    kExpired   = 5,
};

enum class HistoryExportSelectionMode: int32_t
{
    kRecordIds      = 1,
    kFilterSnapshot = 2,
};

enum class HistorySide: int32_t
{
    kRequest  = 1,
    kResponse = 2,
    kNotice   = 3,
};

/// @brief payload ref 种类：整体 body 或 multipart 的某个 part
enum class HistoryPayloadRefKind: int32_t
{
    kWholeBody    = 1,
    kMultipartPart = 2,
};

enum class HistoryPayloadParseState: int32_t
{
    kNotParsed = 1,
    kOk        = 2,
    kTruncated = 3,
    kFailed    = 4,
};

NLOHMANN_JSON_SERIALIZE_ENUM(HistorySessionState, {
    {HistorySessionState::kRecording, "recording"},
    {HistorySessionState::kPaused,    "paused"},
    {HistorySessionState::kSealed,    "sealed"},
})

NLOHMANN_JSON_SERIALIZE_ENUM(HistorySessionGapReason, {
    {HistorySessionGapReason::kManualPause,       "manual_pause"},
    {HistorySessionGapReason::kQueueFull,         "queue_full"},
    {HistorySessionGapReason::kPersistFailed,     "persist_failed"},
    {HistorySessionGapReason::kCapacityAutoPause, "capacity_auto_pause"},
    {HistorySessionGapReason::kShutdownDrop,      "shutdown_drop"},
})

NLOHMANN_JSON_SERIALIZE_ENUM(HistoryExportJobState, {
    {HistoryExportJobState::kPending,   "pending"},
    {HistoryExportJobState::kRunning,   "running"},
    {HistoryExportJobState::kCompleted, "completed"},
    {HistoryExportJobState::kFailed,    "failed"},
    {HistoryExportJobState::kExpired,   "expired"},
})

// ---------------------------------------------------------------------------
// 值对象
// ---------------------------------------------------------------------------

/// @brief payload 的字节区间，offset 基准是本 side 起点，见 §A.8
/// @details 复用 base/shared_bytes.h 的 ByteRange，不另立类型
using PayloadByteRange = kit_muduo::ByteRange;

/**
 * @brief 校验 ranges 合法性
 *
 * 要求：非空内容每段 length > 0、按 wire 偏移有序且不重叠、不越过本 side、累计不溢出、
 * 累计长度等于声明的 logical_size。空 multipart 字段使用 logical_size=0、ranges=[]。
 *
 * @param ranges
 * @param wire_size 本 side 的 wire 字节数（不是 bundle 全长）
 * @param logical_size 解码后 payload 的字节数
 */
bool ValidatePayloadRanges(const std::vector<PayloadByteRange>& ranges,
                           uint64_t wire_size,
                           uint64_t logical_size,
                           std::string& error);

/// @brief payload 来源元信息，固定键，永远视为不可信输入
struct HistoryPayloadSourceMeta
{
    std::string media_type;   ///< 最长 128
    std::string charset;      ///< 最长 64
    std::string field_name;   ///< 最长 256
    std::string filename;     ///< 最长 256

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HistoryPayloadSourceMeta, media_type, charset, field_name, filename)
};

bool ValidatePayloadSourceMeta(const HistoryPayloadSourceMeta& meta, std::string& error);

struct HistoryPayloadRef
{
    HistoryPayloadRefId id;
    HistoryRecordId record_id;
    HistoryObjectId source_object_id;
    HistorySide side{HistorySide::kRequest};
    HistoryPayloadRefKind ref_kind{HistoryPayloadRefKind::kWholeBody};
    std::optional<int32_t> part_index;
    std::vector<PayloadByteRange> ranges;
    uint64_t size_bytes{0};
    InteractionPayloadKind content_kind{InteractionPayloadKind::kUnknown};
    std::optional<HistoryPayloadSourceMeta> source_meta;
    HistoryPayloadParseState parse_state{HistoryPayloadParseState::kNotParsed};
    std::string parse_error;
};

struct HistorySessionGap
{
    std::string id;
    HistorySessionId session_id;
    HistorySessionGapReason reason{HistorySessionGapReason::kManualPause};
    int64_t from_ms{0};
    /// @brief 空表示仍在持续
    std::optional<int64_t> to_ms;
    int64_t dropped_records{0};
    uint64_t dropped_bytes{0};
};

/// @brief 单条交互的完整持久化输入
/**
 * @brief 一次交互的完整 wire 捕获结果
 *
 * bundle 布局固定为 [request wire bytes][response wire bytes]，不加任何私有 header。
 * request/response 在内存里仍是两块独立 buffer，只在写对象时按序拼接，
 * 不做内存级 concat —— 这是流式哈希与流式写入成立的前提。
 */
struct InteractionWireCapture
{
    kit_muduo::SharedBytes::Ptr request;
    kit_muduo::SharedBytes::Ptr response;

    uint64_t requestLength() const noexcept
    {
        return request ? static_cast<uint64_t>(request->size()) : 0;
    }

    uint64_t responseLength() const noexcept
    {
        return response ? static_cast<uint64_t>(response->size()) : 0;
    }

    /// @brief 固定为 0
    uint64_t requestOffset() const noexcept { return 0; }

    /// @brief 固定等于 requestLength()
    uint64_t responseOffset() const noexcept { return requestLength(); }

    uint64_t bundleSize() const noexcept { return requestLength() + responseLength(); }

    bool empty() const noexcept { return 0 == bundleSize(); }
};

struct HistoryInteraction
{
    HistoryRecordId  record_id;
    HistoryObjectId  object_id;
    HistorySessionId session_id;

    int64_t project_id{0};
    int64_t protocol_id{0};
    InteractionScope scope{InteractionScope::kProtocol};
    ProtocolType protocol_type{ProtocolType::kUnknown};
    InteractionResult result{InteractionResult::kMatched};

    int64_t request_received_ms{0};
    std::optional<int64_t> response_queued_ms;
    std::optional<int64_t> duration_ms;

    std::string peer_ip;
    std::optional<int32_t> peer_port;

    // location/key 由 Repo 在固定 session 后生成，不属于捕获端输入。

    uint64_t request_offset{0};
    uint64_t request_length{0};
    uint64_t response_offset{0};
    uint64_t response_length{0};

    std::string error_message;
    std::optional<nlohmann::json> protocol_meta;

    std::vector<HistoryPayloadRef> payload_refs;
    /// @brief 原始字节唯一来源，offset/length 均由它推导。
    InteractionWireCapture capture;
    /// @brief 来源运行实例，防止 stop/start 之间的迟到回调串会话。
    uint64_t runtime_generation{0};
    int64_t owner_user_id{0};

    uint64_t bundleSize() const noexcept { return capture.bundleSize(); }
};

// ---------------------------------------------------------------------------
// 查询
// ---------------------------------------------------------------------------

/// @brief 复合游标，禁止只用时间，禁止大 offset 分页
/** @brief 单进程累计计数；队列指标包含正在写入的记录与其实际保留内存。 */
struct HistoryCaptureStats
{
    uint64_t enqueued_total{0};
    uint64_t persisted_total{0};
    uint64_t persist_failed_total{0};
    uint64_t queue_records{0};
    uint64_t queue_bytes{0};
    int64_t queue_oldest_age_ms{0};
    uint64_t dropped_total{0};
    std::map<std::string,uint64_t> dropped_by_reason;
    uint64_t unreported_drops{0};
    bool worker_running{false};
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HistoryCaptureStats, enqueued_total, persisted_total,
        persist_failed_total, queue_records, queue_bytes, queue_oldest_age_ms,
        dropped_total, dropped_by_reason, unreported_drops, worker_running)
};
struct HistoryLatency
{
    uint64_t count{0};
    double sum_seconds{0};
    double max_seconds{0};
    std::array<uint64_t,7> buckets{};
    HistoryLatency()=default;
    explicit HistoryLatency(const kit_muduo::LatencySnapshot& value)
        :count(value.count),sum_seconds(value.total_ns/1e9),max_seconds(value.max_ns/1e9),buckets(value.buckets) { }
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HistoryLatency,count,sum_seconds,max_seconds,buckets)
};
struct HistoryStorageMetrics
{
    int64_t pending_records{0};
    int64_t pending_oldest_age_ms{0};
    std::map<std::string,int64_t> session_count_by_state;
    std::map<std::string,int64_t> gap_count_by_reason;
    std::map<std::string,int64_t> export_count_by_state;
    std::map<std::string,uint64_t> session_used_bytes;
    uint64_t evicted_records_total{0};
    uint64_t evicted_bytes_total{0};
    uint64_t orphan_tmp_deleted_total{0};
    HistoryLatency sqlite_tx_seconds;
    HistoryLatency object_write_seconds;
    HistoryLatency export_seconds;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HistoryStorageMetrics,pending_records,pending_oldest_age_ms,
        session_count_by_state,gap_count_by_reason,export_count_by_state,session_used_bytes,
        evicted_records_total,evicted_bytes_total,orphan_tmp_deleted_total,sqlite_tx_seconds,
        object_write_seconds,export_seconds)
};
struct HistoryMetrics
{
    HistoryCaptureStats capture;
    HistoryStorageMetrics storage;
    bool worker_running{false};
    int64_t last_reconcile_timestamp_ms{0};
    uint64_t export_completed_total{0};
    uint64_t export_failed_total{0};
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HistoryMetrics, capture, storage, worker_running,
        last_reconcile_timestamp_ms, export_completed_total, export_failed_total)
};

struct HistoryCursor
{
    int64_t request_received_ms{0};
    HistoryRecordId record_id;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HistoryCursor, request_received_ms, record_id)
};

struct HistoryQuery
{
    HistorySessionId session_id;

    std::optional<int64_t> received_from_ms;
    std::optional<int64_t> received_to_ms;
    std::optional<InteractionScope> scope;
    std::optional<int64_t> protocol_id;
    std::optional<InteractionResult> result;
    std::optional<std::string> peer_ip;

    std::optional<HistoryCursor> cursor;
    int32_t limit{50};
};

struct HistoryRecordSummary
{
    HistoryRecordId id;
    HistorySessionId session_id;
    int64_t project_id{0};
    int64_t protocol_id{0};
    InteractionScope scope{InteractionScope::kProtocol};
    ProtocolType protocol_type{ProtocolType::kUnknown};
    InteractionResult result{InteractionResult::kMatched};
    int64_t request_received_ms{0};
    std::optional<int64_t> duration_ms;
    std::string peer_ip;
    std::optional<int32_t> peer_port;
    uint64_t request_length{0};
    uint64_t response_length{0};
    std::string error_message;
};

struct HistoryPage
{
    std::vector<HistoryRecordSummary> records;
    std::optional<HistoryCursor> next_cursor;
    bool has_more{false};
};

struct HistoryDetail
{
    HistoryRecordSummary summary;
    HistoryObjectId wire_object_id;
    uint64_t request_offset{0};
    uint64_t request_length{0};
    uint64_t response_offset{0};
    uint64_t response_length{0};
    std::optional<nlohmann::json> protocol_meta;
    std::vector<HistoryPayloadRef> payload_refs;
};

// ---------------------------------------------------------------------------
// 环形覆盖
// ---------------------------------------------------------------------------

/**
 * @brief 环形覆盖计划
 *
 * Service 按 DAO 返回的候选形成计划；提交事务复核会话状态、导出保护
 * 以及实际存在的候选，所有计数由实际变更行计算，不信任过期计划。
 */
struct EvictionPlan
{
    HistorySessionId session_id;
    std::vector<HistoryRecordId> record_ids;
    /// @brief 这些记录引用的、将失去全部引用的对象
    std::vector<HistoryObjectId> object_ids;
    uint64_t freed_bytes{0};
    int64_t  freed_records{0};
    /// @brief 无法释放足够空间时为 true，调用方需降级处理
    bool insufficient{false};
};

// domain/history/history.h，位于 namespace kit_domain 内。
enum class HistoryErrorCode: int32_t
{
    kOk = 0,
    kInvalidArgument = 1000,
    kNotFound,
    kConflict,
    kQuotaExceeded,
    kOverLimit,
    kForbidden,
    kStorageFailed = 2000,
    kBackendError,
    kUnavailable,
    kInternalError = 9000,
};

struct HistoryError
{
    HistoryErrorCode code{HistoryErrorCode::kOk};
    std::string message;
    bool ok() const { return HistoryErrorCode::kOk == code; }
};

template<class T = void>
struct HistoryResult
{
    T val{};
    HistoryError error;
    bool ok() const { return error.ok(); }
};

template<>
struct HistoryResult<void>
{
    HistoryError error;
    bool ok() const { return error.ok(); }
};

struct HistorySession
{
    HistorySessionId id;
    int64_t project_id{0};
    int64_t owner_user_id{0};
    HistorySessionState state{HistorySessionState::kRecording};
    uint64_t quota_bytes{0};
    int64_t quota_records{0};
    uint64_t used_bytes{0};
    int64_t used_records{0};
    int64_t evicted_records{0};
    uint64_t evicted_bytes{0};
    int64_t started_at_ms{0};
    std::optional<int64_t> sealed_at_ms;
    std::optional<int64_t> sealed_by_user_id;
    int64_t last_activity_ms{0};

    bool isRecording() const { return HistorySessionState::kRecording == state; }
    bool isSealed() const { return HistorySessionState::kSealed == state; }
    bool canExport() const { return !isRecording(); }
    bool acceptsWrite() const { return isRecording(); }
    bool pause(int64_t at_ms, std::string& error);
    bool resume(int64_t at_ms, std::string& error);
    bool seal(int64_t at_ms, std::optional<int64_t> actor_user_id, std::string& error);
};

struct HistorySessionListQuery
{
    std::optional<int64_t> project_id;
    std::optional<int64_t> owner_user_id;
    std::optional<HistorySessionState> state;
    std::optional<int64_t> before_started_at_ms;
    std::optional<HistorySessionId> before_id;
    int32_t limit{50};
};

struct HistorySessionAudit
{
    std::string id;
    HistorySessionId session_id;
    HistorySessionAuditAction action;
    std::optional<int64_t> actor_user_id;
    std::string detail;
    int64_t created_at_ms{0};
};

struct HistoryNotification
{
    int64_t id{0};
    int64_t target_user_id{0};
    std::string kind;
    int32_t severity{1};
    nlohmann::json payload;
    int64_t created_at_ms{0};
};

struct HistoryCapacity
{
    uint64_t recording_bytes{0};
    uint64_t paused_bytes{0};
    uint64_t sealed_bytes{0};
    uint64_t pending_delete_bytes{0};
    uint64_t artifact_bytes{0};
    uint64_t temporary_bytes{0};
    uint64_t total_bytes{0};
    uint64_t limit_bytes{0};
    std::optional<uint64_t> available_bytes;
    int64_t session_count{0};
    int32_t used_percent{0};
    bool degraded{false};
};

struct HistoryExportJob
{
    HistoryExportJobId id;
    HistorySessionId session_id;
    int64_t project_id{0};
    int64_t created_by{0};
    HistoryExportJobState state{HistoryExportJobState::kPending};
    HistoryExportSelectionMode selection_mode{HistoryExportSelectionMode::kRecordIds};
    std::optional<nlohmann::json> filter;
    int32_t record_count{0};
    uint64_t logical_size_bytes{0};
    std::optional<HistoryObjectId> artifact_object_id;
    std::string error_message;
    int64_t created_at_ms{0};
    std::optional<int64_t> started_at_ms;
    std::optional<int64_t> completed_at_ms;
    std::optional<int64_t> expires_at_ms;
};

struct CreateExportRequest
{
    HistorySessionId session_id;
    int64_t created_by{0};              // Handler 从当前用户取得
    HistoryExportSelectionMode mode{HistoryExportSelectionMode::kRecordIds};
    std::vector<HistoryRecordId> record_ids;
    std::optional<HistoryQuery> filter;
};

struct HistoryExportListQuery
{
    std::optional<int64_t> created_by;   // 普通用户必填自身；管理员可查询全部
    int32_t limit{50};
};

struct NotificationSessionView
{
    HistorySession session;
    std::string project_name;
    bool has_open_gap{false};
    bool draining{false};              // 瞬时运行状态，不写 sessions 表
};

struct NotificationSummary
{
    std::vector<NotificationSessionView> sessions;
    std::vector<HistoryNotification> events;
    HistoryCapacity capacity;
    int64_t last_event_id{0};
};

class HistoryContentReader
{
public:
    virtual ~HistoryContentReader() = default;
    virtual size_t Read(uint8_t* dst, size_t len) = 0; // 阻塞接口，只在 I/O worker 调用
};

struct HistoryContent
{
    std::shared_ptr<HistoryContentReader> reader;
    uint64_t size_bytes{0};
    std::string safe_content_type;
    std::string download_name;
};

struct HistoryRuntimeBinding
{
    int64_t project_id{0};
    int64_t owner_user_id{0};
    uint64_t runtime_generation{0};
    HistorySessionId session_id;
    bool lazy_create{false};
};

struct HistoryEvictionCandidate
{
    HistoryRecordId record_id;
    HistoryObjectId object_id;
    uint64_t bundle_size_bytes{0};
};

struct HistoryDropBatch
{
    std::string id; // 批次创建一次，重试沿用同一 ID
    HistorySessionId session_id;
    HistoryRuntimeBinding binding; // lazy 会话首次仅有丢弃事件时也可建库
    HistorySessionGapReason reason{HistorySessionGapReason::kQueueFull};
    int64_t from_ms{0};
    int64_t to_ms{0};
    int64_t dropped_records{0};
    uint64_t dropped_bytes{0};
};

struct HistoryWriteResult
{
    HistoryError error;
    std::optional<HistoryDropBatch> retry_drop; // 原写入已结束，但 gap 尚未保存
    bool ok() const { return error.ok(); }
};

} // namespace kit_domain
#endif // __KIT_HISTORY_H__
