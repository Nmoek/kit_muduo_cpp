/**
 * @brief 历史持久化业务契约
 * @author Kewin Li
 */
#ifndef __KIT_SVC_HISTORY_H__
#define __KIT_SVC_HISTORY_H__
#include "domain/history/history.h"
#include "net/call_backs.h"
#include <memory>

namespace kit_domain {
class HistoryCaptureSink;

class HistorySvcInterface
{
public:
    virtual ~HistorySvcInterface() = default;
    virtual void AttachCaptureSink(std::shared_ptr<HistoryCaptureSink> sink) = 0;
    virtual HistoryResult<HistorySession> EnsureSession(kit_muduo::HttpContextPtr ctx,
        int64_t project_id, int64_t owner_user_id, uint64_t runtime_generation) = 0;
    virtual HistoryResult<HistorySession> Pause(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t actor_user_id) = 0;
    virtual HistoryResult<HistorySession> Resume(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t actor_user_id) = 0;
    virtual HistoryResult<HistorySession> Seal(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t actor_user_id) = 0;
    virtual HistoryResult<void> SealByProject(kit_muduo::HttpContextPtr ctx,
        int64_t project_id, uint64_t runtime_generation) = 0;
    virtual HistoryResult<void> SealAllOnShutdown() = 0;
    virtual HistoryResult<std::vector<HistorySession>> ListSessions(
        kit_muduo::HttpContextPtr ctx, const HistorySessionListQuery& query) = 0;
    virtual HistoryResult<HistorySession> GetSession(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id) = 0;
    virtual HistoryResult<std::vector<HistorySessionGap>> ListGaps(
        kit_muduo::HttpContextPtr ctx, const HistorySessionId& id) = 0;
    virtual HistoryResult<void> DeleteSession(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id) = 0;

    virtual HistoryWriteResult AcceptInteraction(HistoryInteraction interaction) = 0;
    virtual HistoryResult<void> RecordDrop(const HistoryDropBatch& batch) = 0;
    virtual HistoryResult<HistoryPage> Query(kit_muduo::HttpContextPtr ctx,
        const HistoryQuery& query) = 0;
    virtual HistoryResult<HistoryDetail> GetDetail(kit_muduo::HttpContextPtr ctx,
        const HistoryRecordId& id) = 0;
    virtual HistoryResult<std::vector<uint8_t>> ReadPayload(kit_muduo::HttpContextPtr ctx,
        const HistoryPayloadRefId& id, uint64_t max_bytes) = 0;
    virtual HistoryResult<HistoryContent> OpenRecordContent(kit_muduo::HttpContextPtr ctx,
        const HistoryRecordId& id, HistorySide side) = 0;
    virtual HistoryResult<HistoryContent> OpenPayloadContent(kit_muduo::HttpContextPtr ctx,
        const HistoryPayloadRefId& id) = 0;

    virtual HistoryResult<HistoryExportJob> CreateExport(kit_muduo::HttpContextPtr ctx,
        const CreateExportRequest& request) = 0;
    virtual HistoryResult<std::vector<HistoryExportJob>> ListExportJobs(
        kit_muduo::HttpContextPtr ctx, const HistoryExportListQuery& query) = 0;
    virtual HistoryResult<HistoryExportJob> GetExportJob(kit_muduo::HttpContextPtr ctx,
        const HistoryExportJobId& id) = 0;
    virtual HistoryResult<HistoryContent> OpenArtifact(kit_muduo::HttpContextPtr ctx,
        const HistoryExportJobId& id) = 0;
    virtual HistoryResult<void> DeleteArtifact(kit_muduo::HttpContextPtr ctx,
        const HistoryExportJobId& id) = 0;
    virtual HistoryResult<HistoryMetrics> GetMetrics(kit_muduo::HttpContextPtr ctx) = 0;
    virtual HistoryResult<HistoryCapacity> GetCapacity(kit_muduo::HttpContextPtr ctx) = 0;
    virtual HistoryResult<NotificationSummary> GetNotificationSummary(
        kit_muduo::HttpContextPtr ctx, int64_t current_user_id, int64_t after_event_id) = 0;
    virtual HistoryResult<void> ForceSeal(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t admin_user_id) = 0;
    virtual HistoryResult<void> ForceDelete(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t admin_user_id) = 0;
    virtual HistoryResult<void> Start() = 0;
    virtual HistoryResult<void> Shutdown() = 0;
};

} // namespace kit_domain
#endif // __KIT_SVC_HISTORY_H__
