/** @brief 历史会话生命周期、配额和后台任务编排。 */
#ifndef __KIT_HISTORY_SERVICE_H__
#define __KIT_HISTORY_SERVICE_H__
#include "service/svc_history.h"
#include "repository/repo_history.h"
#include "domain/history/history_limits.h"
#include <functional>
namespace kit_domain {
struct HistoryServiceConfig
{
    uint64_t session_quota_bytes{InteractionHistoryLimits::kSessionQuotaBytes};
    int64_t session_quota_records{InteractionHistoryLimits::kSessionQuotaRecords};
    uint64_t user_sealed_quota_bytes{InteractionHistoryLimits::kUserSealedQuotaBytes};
    int64_t drain_timeout_ms{10000};
    int32_t export_ttl_seconds{InteractionHistoryLimits::kExportArtifactTtlSeconds};
    int64_t maintenance_interval_ms{1000};
};
class HistoryService final: public HistorySvcInterface
{
public:
    using AccessCheck = std::function<bool(kit_muduo::HttpContextPtr,int64_t,bool)>;
    HistoryService(std::shared_ptr<HistoryRepoInterface> repository, HistoryServiceConfig config, AccessCheck check);
    ~HistoryService() override;
    void AttachCaptureSink(std::shared_ptr<HistoryCaptureSink> sink) override;
    HistoryResult<HistorySession> EnsureSession(kit_muduo::HttpContextPtr ctx,
        int64_t project_id, int64_t owner_user_id, uint64_t runtime_generation) override;
    HistoryResult<HistorySession> Pause(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t actor_user_id) override;
    HistoryResult<HistorySession> Resume(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t actor_user_id) override;
    HistoryResult<HistorySession> Seal(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t actor_user_id) override;
    HistoryResult<void> SealByProject(kit_muduo::HttpContextPtr ctx,
        int64_t project_id, uint64_t runtime_generation) override;
    HistoryResult<void> SealAllOnShutdown() override;
    HistoryResult<std::vector<HistorySession>> ListSessions(
        kit_muduo::HttpContextPtr ctx, const HistorySessionListQuery& query) override;
    HistoryResult<HistorySession> GetSession(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id) override;
    HistoryResult<std::vector<HistorySessionGap>> ListGaps(
        kit_muduo::HttpContextPtr ctx, const HistorySessionId& id) override;
    HistoryResult<void> DeleteSession(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id) override;

    HistoryWriteResult AcceptInteraction(HistoryInteraction interaction) override;
    HistoryResult<void> RecordDrop(const HistoryDropBatch& batch) override;
    HistoryResult<HistoryPage> Query(kit_muduo::HttpContextPtr ctx,
        const HistoryQuery& query) override;
    HistoryResult<HistoryDetail> GetDetail(kit_muduo::HttpContextPtr ctx,
        const HistoryRecordId& id) override;
    HistoryResult<std::vector<uint8_t>> ReadPayload(kit_muduo::HttpContextPtr ctx,
        const HistoryPayloadRefId& id, uint64_t max_bytes) override;
    HistoryResult<HistoryContent> OpenRecordContent(kit_muduo::HttpContextPtr ctx,
        const HistoryRecordId& id, HistorySide side) override;
    HistoryResult<HistoryContent> OpenPayloadContent(kit_muduo::HttpContextPtr ctx,
        const HistoryPayloadRefId& id) override;

    HistoryResult<HistoryExportJob> CreateExport(kit_muduo::HttpContextPtr ctx,
        const CreateExportRequest& request) override;
    HistoryResult<std::vector<HistoryExportJob>> ListExportJobs(
        kit_muduo::HttpContextPtr ctx, const HistoryExportListQuery& query) override;
    HistoryResult<HistoryExportJob> GetExportJob(kit_muduo::HttpContextPtr ctx,
        const HistoryExportJobId& id) override;
    HistoryResult<HistoryContent> OpenArtifact(kit_muduo::HttpContextPtr ctx,
        const HistoryExportJobId& id) override;
    HistoryResult<void> DeleteArtifact(kit_muduo::HttpContextPtr ctx,
        const HistoryExportJobId& id) override;
    HistoryResult<HistoryCapacity> GetCapacity(kit_muduo::HttpContextPtr ctx) override;
    HistoryResult<NotificationSummary> GetNotificationSummary(
        kit_muduo::HttpContextPtr ctx, int64_t current_user_id, int64_t after_event_id) override;
    HistoryResult<void> ForceSeal(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t admin_user_id) override;
    HistoryResult<void> ForceDelete(kit_muduo::HttpContextPtr ctx,
        const HistorySessionId& id, int64_t admin_user_id) override;
    HistoryResult<void> Start() override;
    HistoryResult<void> Shutdown() override;
    HistoryResult<HistoryMetrics> GetMetrics(kit_muduo::HttpContextPtr ctx) override;
    bool degraded() const;
    void setProjectNameResolver(std::function<std::string(kit_muduo::HttpContextPtr,int64_t)> resolver);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace kit_domain
#endif
