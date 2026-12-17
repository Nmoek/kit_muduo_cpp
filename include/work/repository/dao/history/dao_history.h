/**
 * @file dao_history.h
 * @brief 历史元数据的后端无关事务契约
 * @author Kewin Li
 */
#ifndef __KIT_DAO_HISTORY_H__
#define __KIT_DAO_HISTORY_H__
#include "dao/history/history.h"

namespace kit_dao {

struct SessionTransitionCommand
{
    HistorySession next;
    int32_t expect_state{1};
    HistorySessionAudit audit;
    std::optional<HistoryGap> opened_gap;
    HistoryNotification notification;
};

struct PendingWriteCommand
{
    HistoryObject object;
    HistoryInteraction record;
    std::vector<HistoryPayloadRef> refs;
};

struct ExportCreateCommand
{
    HistoryExportJob job;
    std::vector<std::string> record_ids;
    std::optional<HistoryRecordQuery> filter;
    int32_t max_records{50000};
    int32_t max_explicit_records{1000};
    int64_t max_logical_bytes{2LL << 30};
};

class HistoryDaoInterface
{
public:
    virtual ~HistoryDaoInterface() = default;
    virtual bool InsertSession(const HistorySession& session) = 0;
    virtual std::optional<HistorySession> GetSessionById(const std::string& id) = 0;
    virtual std::optional<HistorySession> GetActiveSessionByProject(int64_t project_id) = 0;
    virtual std::vector<HistorySession> ListSessions(const HistorySessionListQuery& query) = 0;
    virtual bool CommitSessionTransition(const SessionTransitionCommand& command) = 0;
    virtual bool ExtendGapBoundary(const std::string& session_id, const std::string& gap_id,
        int64_t actual_opened_at_ms) = 0;
    virtual bool BeginPending(const PendingWriteCommand& command) = 0;
    virtual bool MarkReady(const std::string& record_id, int64_t size_bytes,
        const std::string& sha256, int64_t persisted_at_ms) = 0;
    virtual bool MarkFailed(const std::string& record_id,
        const std::string& reason, const HistoryGap& gap) = 0;
    virtual std::vector<HistoryInteraction> ListOldestForEviction(
        const std::string& session_id, int32_t offset, int32_t limit) = 0;
    virtual bool EvictRecords(const std::string& session_id,
        const std::vector<std::string>& record_ids) = 0;
    virtual std::vector<HistoryInteraction> QueryRecords(
        const HistoryRecordQuery& query, int32_t limit_plus_one) = 0;
    virtual std::optional<HistoryInteraction> GetRecordById(const std::string& id) = 0;
    virtual std::optional<HistoryInteraction> GetRecordByObjectId(const std::string& id) = 0;
    virtual std::vector<HistoryPayloadRef> ListPayloadRefs(const std::string& record_id) = 0;
    virtual std::optional<HistoryPayloadRef> GetPayloadRefById(const std::string& id) = 0;
    virtual std::vector<HistoryGap> ListGaps(const std::string& session_id) = 0;
    virtual void RecordDrop(const HistoryGap& closed_batch_gap) = 0;
    virtual std::vector<HistoryNotification> QueryNotifications(
        int64_t user_id, int64_t after_event_id, int32_t limit) = 0;
    virtual HistoryStatistics GetStatistics() = 0;
    virtual HistoryCapacity GetGlobalUsage() = 0;
    virtual HistoryCapacity GetUserSealedUsage(int64_t user_id) = 0;
    virtual HistoryExportJob InsertExportJob(const ExportCreateCommand& command) = 0;
    virtual std::optional<HistoryExportJob> ClaimNextExportJob(int64_t at_ms) = 0;
    virtual std::vector<std::string> ListExportJobRecords(
        const std::string& job_id, int32_t offset, int32_t limit) = 0;
    virtual std::vector<HistoryExportJob> ListExportJobs(const HistoryExportListQuery& query) = 0;
    virtual std::optional<HistoryExportJob> GetExportJobById(const std::string& id) = 0;
    virtual std::optional<HistoryObject> GetObjectById(const std::string& id) = 0;
    virtual std::optional<HistoryObject> GetArtifactByJob(const std::string& job_id) = 0;
    virtual bool InsertArtifactPending(const HistoryObject& artifact) = 0;
    virtual bool MarkArtifactReady(const std::string& object_id, int64_t size_bytes,
        const std::string& sha256, int64_t at_ms) = 0;
    virtual bool CompleteExportJob(const std::string& job_id,
        const std::string& artifact_id, int64_t expires_at_ms) = 0;
    virtual bool FailExportJob(const std::string& job_id, const std::string& reason) = 0;
    virtual bool DeleteArtifact(const std::string& job_id) = 0;
    virtual std::vector<HistoryExportJob> ListExpiredExportJobs(int64_t now_ms, int32_t limit) = 0;
    virtual bool DeleteSession(const std::string& session_id,
        const std::optional<HistorySessionAudit>& audit = std::nullopt) = 0;
    virtual std::vector<HistoryObject> ScanPendingObjects(
        int64_t older_than_ms, const std::string& after_id, int32_t limit) = 0;
    virtual std::vector<HistoryObject> ScanReadyObjects(
        const std::string& after_id, int32_t limit) = 0;
    virtual std::vector<HistoryObject> ScanDeletingObjects(
        const std::string& after_id, int32_t limit) = 0;
    virtual bool MarkObjectDeleted(const std::string& id, int64_t at_ms) = 0;
    virtual bool MarkObjectFailed(const std::string& id,
        const std::string& reason, int64_t at_ms) = 0;
    virtual int32_t RecoverInterruptedExports(int64_t at_ms) = 0;
    virtual int32_t SealInterruptedSessions(int64_t at_ms) = 0;
    virtual void Checkpoint() = 0;
    virtual void Migrate() = 0;
};

} // namespace kit_dao
#endif // __KIT_DAO_HISTORY_H__
