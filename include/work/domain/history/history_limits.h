/**
 * @file history_limits.h
 * @brief 交互历史各项上限的编译期默认值
 * @author Kewin Li
 * @version 1.0
 * @date 2026-11-17
 * @copyright Copyright (c) 2026 Kewin Li
 */
#ifndef __KIT_HISTORY_LIMITS_H__
#define __KIT_HISTORY_LIMITS_H__

#include <cstdint>
#include <cstddef>

namespace kit_domain {

/**
 * @brief 首轮基准默认值；环境变量覆盖不得突破归档格式硬上限
 *
 * 队列、配额和压缩等级不是生产承诺，需按真实数据压测。format_version=1 的单侧 64 MiB、bundle 128 MiB、导出 50000 条/2 GiB 和 JSONL 单行 256 KiB 是工具共同支持的硬上限；环境变量可降低这些值，不能直接提高而不更新格式/工具。
 * 注意 kQueueMaxRecords 与 kQueueMaxBytes 必须配平：
 * 按平均 bundle 254 KiB 估算，512 条约占 130 MiB，
 * 512 MiB 仅能容纳最多 4 条 128 MiB bundle，实际还要扣除保留容量和元数据。
 */
struct InteractionHistoryLimits
{
    // ---- 单条上限 ----
    static constexpr uint64_t kMaxRequestWireBytes  = 64ULL  << 20;  // 64 MiB
    static constexpr uint64_t kMaxResponseWireBytes = 64ULL  << 20;
    static constexpr uint64_t kMaxBundleBytes       = 128ULL << 20;

    // ---- 接入队列（双限，任一超出即丢弃并记 gap）----
    static constexpr size_t   kQueueMaxRecords = 512;
    static constexpr uint64_t kQueueMaxBytes   = 512ULL << 20;  // 512 MiB

    // ---- 录制会话配额（满则环形覆盖，不停止录制）----
    static constexpr uint64_t kSessionQuotaBytes   = 4ULL << 30;  // 4 GiB
    static constexpr int64_t  kSessionQuotaRecords = 20000;

    // ---- 封存会话（按用户淘汰，全局仅作兜底告警）----
    static constexpr uint64_t kUserSealedQuotaBytes = 50ULL  << 30;  // 50 GiB
    static constexpr uint64_t kGlobalCapacityBytes  = 400ULL << 30;  // 400 GiB

    // ---- 列表 ----
    static constexpr int32_t kListDefaultLimit = 50;
    static constexpr int32_t kListMaxLimit     = 100;

    // ---- 导出 ----
    static constexpr int32_t  kExportZstdLevel            = 3;   // 待实测调整
    static constexpr int32_t  kMaxExplicitExportRecords   = 1000;
    static constexpr int32_t  kMaxExportSnapshotRecords   = 50000;
    static constexpr uint64_t kMaxExportJsonlLineBytes     = 256ULL << 10;
    static constexpr uint64_t kMaxExportUncompressedBytes = 2ULL << 30;
    static constexpr int32_t  kExportArtifactTtlSeconds   = 3600;

    // ---- 在线预览 ----
    static constexpr uint64_t kMaxInlineTextBytes  = 64ULL  << 10;  // 64 KiB
    static constexpr uint64_t kMaxInlineImageBytes = 16ULL  << 20;  // 16 MiB

    // ---- 恢复 ----
    static constexpr int64_t kPendingGraceMs = 60 * 1000;
    static constexpr int64_t kTmpGraceMs     = 10 * 60 * 1000;

    // ---- 通知栏 ----
    static constexpr int32_t kNotificationPollSeconds = 5;
    static constexpr int32_t kNotificationMaxEvents   = 50;
};

} // namespace kit_domain
#endif // __KIT_HISTORY_LIMITS_H__
