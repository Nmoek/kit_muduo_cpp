/**
 * @file sqlite_history_dao.h
 * @brief SQLite 历史事务实现，使用独立 SqliteOrmPool 租约
 * @author Kewin Li
 */
#ifndef __KIT_SQLITE_HISTORY_DAO_H__
#define __KIT_SQLITE_HISTORY_DAO_H__
#include "dao/history/dao_history.h"
#include <memory>
namespace kit_dao {
class SqliteOrmPool;
class SqliteOrmHistoryDao final: public HistoryDaoInterface
{
public:
    explicit SqliteOrmHistoryDao(std::shared_ptr<SqliteOrmPool> pool);
    ~SqliteOrmHistoryDao() override;
    bool InsertSession(const HistorySession& session) override;
    std::optional<HistorySession> GetSessionById(const std::string& id) override;
    std::optional<HistorySession> GetActiveSessionByProject(int64_t project_id) override;
    std::vector<HistorySession> ListSessions(const HistorySessionListQuery& query) override;
    bool CommitSessionTransition(const SessionTransitionCommand& command) override;
    bool ExtendGapBoundary(const std::string& session_id, const std::string& gap_id,
        int64_t actual_opened_at_ms) override;
    bool BeginPending(const PendingWriteCommand& command) override;
    bool MarkReady(const std::string& record_id, int64_t size_bytes,
        const std::string& sha256, int64_t persisted_at_ms) override;
    bool MarkFailed(const std::string& record_id,
        const std::string& reason, const HistoryGap& gap) override;
    std::vector<HistoryInteraction> ListOldestForEviction(
        const std::string& session_id, int32_t offset, int32_t limit) override;
    bool EvictRecords(const std::string& session_id,
        const std::vector<std::string>& record_ids) override;
    std::vector<HistoryInteraction> QueryRecords(
        const HistoryRecordQuery& query, int32_t limit_plus_one) override;
    std::optional<HistoryInteraction> GetRecordById(const std::string& id) override;
    std::optional<HistoryInteraction> GetRecordByObjectId(const std::string& id) override;
    std::vector<HistoryPayloadRef> ListPayloadRefs(const std::string& record_id) override;
    std::optional<HistoryPayloadRef> GetPayloadRefById(const std::string& id) override;
    std::vector<HistoryGap> ListGaps(const std::string& session_id) override;
    void RecordDrop(const HistoryGap& closed_batch_gap) override;
    std::vector<HistoryNotification> QueryNotifications(
        int64_t user_id, int64_t after_event_id, int32_t limit) override;
    HistoryStatistics GetStatistics() override;
    HistoryCapacity GetGlobalUsage() override;
    HistoryCapacity GetUserSealedUsage(int64_t user_id) override;
    HistoryExportJob InsertExportJob(const ExportCreateCommand& command) override;
    std::optional<HistoryExportJob> ClaimNextExportJob(int64_t at_ms) override;
    std::vector<std::string> ListExportJobRecords(
        const std::string& job_id, int32_t offset, int32_t limit) override;
    std::vector<HistoryExportJob> ListExportJobs(const HistoryExportListQuery& query) override;
    std::optional<HistoryExportJob> GetExportJobById(const std::string& id) override;
    std::optional<HistoryObject> GetObjectById(const std::string& id) override;
    std::optional<HistoryObject> GetArtifactByJob(const std::string& job_id) override;
    bool InsertArtifactPending(const HistoryObject& artifact) override;
    bool MarkArtifactReady(const std::string& object_id, int64_t size_bytes,
        const std::string& sha256, int64_t at_ms) override;
    bool CompleteExportJob(const std::string& job_id,
        const std::string& artifact_id, int64_t expires_at_ms) override;
    bool FailExportJob(const std::string& job_id, const std::string& reason) override;
    bool DeleteArtifact(const std::string& job_id) override;
    std::vector<HistoryExportJob> ListExpiredExportJobs(int64_t now_ms, int32_t limit) override;
    bool DeleteSession(const std::string& session_id,
        const std::optional<HistorySessionAudit>& audit = std::nullopt) override;
    std::vector<HistoryObject> ScanPendingObjects(
        int64_t older_than_ms, const std::string& after_id, int32_t limit) override;
    std::vector<HistoryObject> ScanReadyObjects(
        const std::string& after_id, int32_t limit) override;
    std::vector<HistoryObject> ScanDeletingObjects(
        const std::string& after_id, int32_t limit) override;
    bool MarkObjectDeleted(const std::string& id, int64_t at_ms) override;
    bool MarkObjectFailed(const std::string& id,
        const std::string& reason, int64_t at_ms) override;
    int32_t RecoverInterruptedExports(int64_t at_ms) override;
    int32_t SealInterruptedSessions(int64_t at_ms) override;
    void Checkpoint() override;
    void Migrate() override;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace kit_dao
#endif // __KIT_SQLITE_HISTORY_DAO_H__
