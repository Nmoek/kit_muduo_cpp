/** @brief 历史领域对象与元数据/对象存储之间的转换和协调。 */
#ifndef __KIT_HISTORY_REPOSITORY_H__
#define __KIT_HISTORY_REPOSITORY_H__
#include "repository/repo_history.h"
#include "dao/history/dao_history.h"
#include "dao/object_storage.h"
#include "domain/history/history_limits.h"
namespace kit_domain {
struct HistoryRepositoryConfig
{
    std::string temp_root;
    std::string capacity_root;
    uint64_t global_capacity_bytes{InteractionHistoryLimits::kGlobalCapacityBytes};
    uint64_t export_max_bytes{InteractionHistoryLimits::kMaxExportUncompressedBytes};
    int32_t export_max_records{InteractionHistoryLimits::kMaxExportSnapshotRecords};
    int32_t export_zstd_level{InteractionHistoryLimits::kExportZstdLevel};
};
class HistoryRepository final: public HistoryRepoInterface
{
public:
    HistoryRepository(std::shared_ptr<kit_dao::HistoryDaoInterface> dao,
        std::shared_ptr<kit_dao::InteractionObjectStorage> raw,
        std::shared_ptr<kit_dao::InteractionObjectStorage> exports,
        HistoryRepositoryConfig config);
    ~HistoryRepository() override;
    HistoryResult<HistorySession> OpenSession(const HistorySession& session) override;
    HistoryResult<HistorySession> GetSession(const HistorySessionId& id) override;
    HistoryResult<HistorySession> GetActiveSessionByProject(int64_t project_id) override;
    HistoryResult<std::vector<HistorySession>> ListSessions(
        const HistorySessionListQuery& query) override;
    /// @brief CAS、导出互斥检查、gap、审计与通知在同一短事务内。
    HistoryResult<void> CommitSessionTransition(const HistorySession& next,
        HistorySessionState expect, const HistorySessionAudit& audit,
        const std::optional<HistorySessionGap>& opened_gap,
        const HistoryNotification& event) override;
    HistoryResult<void> DeleteSession(const HistorySessionId& id,
        std::optional<int64_t> actor = std::nullopt,
        HistorySessionAuditAction action = HistorySessionAuditAction::kAutoEvictSealed) override;
    HistoryResult<void> SaveInteraction(const HistoryInteraction& interaction) override;
    HistoryResult<std::vector<HistoryEvictionCandidate>> ListEvictionCandidates(
        const HistorySessionId& id, int32_t offset, int32_t limit) override;
    HistoryResult<void> CommitEviction(const EvictionPlan& plan) override;
    HistoryResult<HistoryPage> Query(const HistoryQuery& query) override;
    HistoryResult<HistoryDetail> GetDetail(const HistoryRecordId& id) override;
    HistoryResult<HistoryPayloadRef> GetPayloadRef(const HistoryPayloadRefId& id) override;
    HistoryResult<std::vector<uint8_t>> ReadPayload(
        const HistoryPayloadRef& ref, uint64_t max_bytes) override;
    HistoryResult<HistoryContent> OpenRecordContent(
        const HistoryRecordId& id, HistorySide side) override;
    HistoryResult<HistoryContent> OpenPayloadContent(const HistoryPayloadRefId& id) override;
    HistoryResult<HistoryContent> OpenWireBundle(const HistoryRecordId& id) override;
    HistoryResult<void> ReportCorruptRecord(const HistoryRecordId& id,
        const std::string& reason) override;
    HistoryResult<std::vector<HistorySessionGap>> ListGaps(const HistorySessionId& id) override;
    HistoryResult<void> RecordDrop(const HistoryDropBatch& batch) override;
    HistoryResult<void> ExtendGapBoundary(const HistorySessionId& id,
        const std::string& gap_id, int64_t actual_opened_at_ms) override;
    HistoryResult<NotificationSummary> QueryNotifications(
        int64_t user_id, int64_t after_event_id, int32_t limit) override;
    HistoryResult<HistoryExportJob> CreateExportJob(const CreateExportRequest& request) override;
    HistoryResult<std::optional<HistoryExportJob>> ClaimNextExportJob(int64_t at_ms) override;
    HistoryResult<std::vector<HistoryRecordId>> ListExportJobRecords(
        const HistoryExportJobId& id, int32_t offset, int32_t limit) override;
    HistoryResult<std::vector<HistoryExportJob>> ListExportJobs(
        const HistoryExportListQuery& query) override;
    HistoryResult<HistoryExportJob> GetExportJob(const HistoryExportJobId& id) override;
    /// @brief 构建并发布归档；staging 路径由 Repo 内部管理。
    HistoryResult<HistoryObjectId> BuildExportArtifact(const HistoryExportJob& job) override;
    HistoryResult<void> CompleteExportJob(const HistoryExportJobId& id,
        const HistoryObjectId& artifact_id, int64_t expires_at_ms) override;
    HistoryResult<void> FailExportJob(const HistoryExportJobId& id,
        const std::string& reason) override;
    HistoryResult<HistoryContent> OpenArtifact(const HistoryExportJobId& id) override;
    HistoryResult<void> DeleteArtifact(const HistoryExportJobId& id) override;
    HistoryResult<std::vector<HistoryExportJob>> ListExpiredExportJobs(
        int64_t now_ms, int32_t limit) override;
    HistoryResult<int32_t> RecoverPending(int64_t older_than_ms) override;
    HistoryResult<int32_t> ReconcileReadyObjects(int32_t limit) override;
    HistoryResult<int32_t> SweepDeletingObjects() override;
    HistoryResult<int32_t> SweepStaleTemp(int64_t older_than_ms) override;
    HistoryResult<int32_t> RecoverInterruptedExports() override;
    HistoryResult<HistoryStorageMetrics> GetMetrics() override;
    HistoryResult<HistoryCapacity> GetGlobalUsage() override;
    HistoryResult<HistoryCapacity> GetUserSealedUsage(int64_t user_id) override;
    HistoryResult<int32_t> SealInterruptedSessions() override;
    HistoryResult<void> Checkpoint() override;
    HistoryResult<void> Migrate() override;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace kit_domain
#endif
