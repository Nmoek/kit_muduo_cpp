/**
 * @brief 历史持久化业务契约
 * @author Kewin Li
 */
#ifndef __KIT_REPO_HISTORY_H__
#define __KIT_REPO_HISTORY_H__
#include "domain/history/history.h"
#include "net/call_backs.h"
#include <memory>

namespace kit_domain {

class HistoryRepoInterface
{
public:
    virtual ~HistoryRepoInterface() = default;
    virtual HistoryResult<HistorySession> OpenSession(const HistorySession& session) = 0;
    virtual HistoryResult<HistorySession> GetSession(const HistorySessionId& id) = 0;
    virtual HistoryResult<HistorySession> GetActiveSessionByProject(int64_t project_id) = 0;
    virtual HistoryResult<std::vector<HistorySession>> ListSessions(
        const HistorySessionListQuery& query) = 0;
    /// @brief CAS、导出互斥检查、gap、审计与通知在同一短事务内。
    virtual HistoryResult<void> CommitSessionTransition(const HistorySession& next,
        HistorySessionState expect, const HistorySessionAudit& audit,
        const std::optional<HistorySessionGap>& opened_gap,
        const HistoryNotification& event) = 0;
    virtual HistoryResult<void> DeleteSession(const HistorySessionId& id,
        std::optional<int64_t> actor = std::nullopt,
        HistorySessionAuditAction action = HistorySessionAuditAction::kAutoEvictSealed) = 0;
    virtual HistoryResult<void> SaveInteraction(const HistoryInteraction& interaction) = 0;
    virtual HistoryResult<std::vector<HistoryEvictionCandidate>> ListEvictionCandidates(
        const HistorySessionId& id, int32_t offset, int32_t limit) = 0;
    virtual HistoryResult<void> CommitEviction(const EvictionPlan& plan) = 0;
    virtual HistoryResult<HistoryPage> Query(const HistoryQuery& query) = 0;
    virtual HistoryResult<HistoryDetail> GetDetail(const HistoryRecordId& id) = 0;
    virtual HistoryResult<HistoryPayloadRef> GetPayloadRef(const HistoryPayloadRefId& id) = 0;
    virtual HistoryResult<std::vector<uint8_t>> ReadPayload(
        const HistoryPayloadRef& ref, uint64_t max_bytes) = 0;
    virtual HistoryResult<HistoryContent> OpenRecordContent(
        const HistoryRecordId& id, HistorySide side) = 0;
    virtual HistoryResult<HistoryContent> OpenPayloadContent(const HistoryPayloadRefId& id) = 0;
    virtual HistoryResult<HistoryContent> OpenWireBundle(const HistoryRecordId& id) = 0;
    virtual HistoryResult<void> ReportCorruptRecord(const HistoryRecordId& id,
        const std::string& reason) = 0;
    virtual HistoryResult<std::vector<HistorySessionGap>> ListGaps(const HistorySessionId& id) = 0;
    virtual HistoryResult<void> RecordDrop(const HistoryDropBatch& batch) = 0;
    virtual HistoryResult<void> ExtendGapBoundary(const HistorySessionId& id,
        const std::string& gap_id, int64_t actual_opened_at_ms) = 0;
    virtual HistoryResult<NotificationSummary> QueryNotifications(
        int64_t user_id, int64_t after_event_id, int32_t limit) = 0;
    virtual HistoryResult<HistoryExportJob> CreateExportJob(const CreateExportRequest& request) = 0;
    virtual HistoryResult<std::optional<HistoryExportJob>> ClaimNextExportJob(int64_t at_ms) = 0;
    virtual HistoryResult<std::vector<HistoryRecordId>> ListExportJobRecords(
        const HistoryExportJobId& id, int32_t offset, int32_t limit) = 0;
    virtual HistoryResult<std::vector<HistoryExportJob>> ListExportJobs(
        const HistoryExportListQuery& query) = 0;
    virtual HistoryResult<HistoryExportJob> GetExportJob(const HistoryExportJobId& id) = 0;
    /// @brief 构建并发布归档；staging 路径由 Repo 内部管理。
    virtual HistoryResult<HistoryObjectId> BuildExportArtifact(const HistoryExportJob& job) = 0;
    virtual HistoryResult<void> CompleteExportJob(const HistoryExportJobId& id,
        const HistoryObjectId& artifact_id, int64_t expires_at_ms) = 0;
    virtual HistoryResult<void> FailExportJob(const HistoryExportJobId& id,
        const std::string& reason) = 0;
    virtual HistoryResult<HistoryContent> OpenArtifact(const HistoryExportJobId& id) = 0;
    virtual HistoryResult<void> DeleteArtifact(const HistoryExportJobId& id) = 0;
    virtual HistoryResult<std::vector<HistoryExportJob>> ListExpiredExportJobs(
        int64_t now_ms, int32_t limit) = 0;
    virtual HistoryResult<int32_t> RecoverPending(int64_t older_than_ms) = 0;
    virtual HistoryResult<int32_t> ReconcileReadyObjects(int32_t limit) = 0;
    virtual HistoryResult<int32_t> SweepDeletingObjects() = 0;
    virtual HistoryResult<int32_t> SweepStaleTemp(int64_t older_than_ms) = 0;
    virtual HistoryResult<int32_t> RecoverInterruptedExports() = 0;
    virtual HistoryResult<HistoryStorageMetrics> GetMetrics() = 0;
    virtual HistoryResult<HistoryCapacity> GetGlobalUsage() = 0;
    virtual HistoryResult<HistoryCapacity> GetUserSealedUsage(int64_t user_id) = 0;
    virtual HistoryResult<int32_t> SealInterruptedSessions() = 0;
    virtual HistoryResult<void> Checkpoint() = 0;
    virtual HistoryResult<void> Migrate() = 0;
};

} // namespace kit_domain
#endif // __KIT_REPO_HISTORY_H__
