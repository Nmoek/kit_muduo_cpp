/**
 * @file history.h
 * @brief 历史 DAO 存储结构；SQL NULL 使用 optional，领域枚举/JSON 不进入此接口
 * @author Kewin Li
 */
#ifndef __KIT_DAO_HISTORY_ROWS_H__
#define __KIT_DAO_HISTORY_ROWS_H__
#include "base/latency_histogram.h"
#include <map>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace kit_dao {

struct HistorySession
{
    std::string id;
    int64_t project_id{0};
    int64_t owner_user_id{0};
    int64_t state{0};
    int64_t quota_bytes{0};
    int64_t quota_records{0};
    int64_t used_bytes{0};
    int64_t used_records{0};
    int64_t evicted_records{0};
    int64_t evicted_bytes{0};
    int64_t started_at_ms{0};
    std::optional<int64_t> sealed_at_ms;
    std::optional<int64_t> sealed_by_user_id;
    int64_t last_activity_ms{0};
};

struct HistoryObject
{
    std::string id;
    int64_t object_kind{0};
    std::string storage_location_id;
    std::string object_key;
    int64_t expected_size_bytes{0};
    std::string expected_sha256;
    std::optional<std::string> export_job_id;
    std::optional<int64_t> size_bytes;
    std::optional<std::string> sha256;
    int64_t state{0};
    std::string failure_reason;
    int64_t retry_count{0};
    int64_t created_at_ms{0};
    int64_t updated_at_ms{0};
};

struct HistoryInteraction
{
    std::string id;
    std::string session_id;
    int64_t project_id{0};
    int64_t protocol_id{0};
    int64_t scope{0};
    int64_t protocol_type{0};
    int64_t result{0};
    int64_t state{0};
    int64_t request_received_ms{0};
    std::optional<int64_t> response_queued_ms;
    std::optional<int64_t> duration_ms;
    std::string peer_ip;
    std::optional<int64_t> peer_port;
    std::string wire_object_id;
    int64_t request_offset{0};
    int64_t request_length{0};
    int64_t response_offset{0};
    int64_t response_length{0};
    int64_t bundle_size_bytes{0};
    std::string error_message;
    std::optional<std::string> protocol_meta_json;
    std::optional<int64_t> persisted_at_ms;
    int64_t created_at_ms{0};
};

struct HistoryPayloadRef
{
    std::string id;
    std::string record_id;
    std::string source_object_id;
    int64_t side{0};
    int64_t ref_kind{0};
    std::optional<int64_t> part_index;
    std::string ranges_json;
    int64_t size_bytes{0};
    int64_t content_kind{0};
    std::optional<std::string> source_meta_json;
    int64_t parse_state{0};
    std::string parse_error;
};

struct HistoryGap
{
    std::string id;
    std::string session_id;
    int64_t reason{0};
    int64_t from_ms{0};
    std::optional<int64_t> to_ms;
    int64_t dropped_records{0};
    int64_t dropped_bytes{0};
};

struct HistorySessionAudit
{
    std::string id;
    std::string session_id;
    int64_t action{0};
    std::optional<int64_t> actor_user_id;
    std::string detail;
    int64_t created_at_ms{0};
};

struct HistoryExportJob
{
    std::string id;
    std::optional<std::string> session_id;
    std::string source_session_id;
    int64_t project_id{0};
    int64_t created_by{0};
    int64_t state{0};
    int64_t selection_mode{0};
    std::optional<std::string> filter_json;
    std::optional<std::string> archive_snapshot_json;
    int64_t record_count{0};
    int64_t logical_size_bytes{0};
    std::optional<std::string> artifact_object_id;
    std::string error_message;
    int64_t retry_count{0};
    int64_t created_at_ms{0};
    std::optional<int64_t> started_at_ms;
    std::optional<int64_t> completed_at_ms;
    std::optional<int64_t> expires_at_ms;
};

struct HistoryExportJobRecord
{
    std::string job_id;
    std::string record_id;
    int64_t ordinal{0};
};

struct HistoryNotification
{
    int64_t id{0};
    int64_t target_user_id{0};
    std::string kind;
    int64_t severity{0};
    std::string payload_json;
    int64_t created_at_ms{0};
};

struct HistoryRecordQuery
{
    std::string session_id;
    std::optional<int64_t> received_from_ms;
    std::optional<int64_t> received_to_ms;
    std::optional<int64_t> scope;
    std::optional<int64_t> protocol_id;
    std::optional<int64_t> result;
    std::optional<std::string> peer_ip;
    std::optional<int64_t> cursor_time;
    std::optional<std::string> cursor_id;
};

struct HistorySessionListQuery
{
    std::optional<int64_t> project_id;
    std::optional<int64_t> owner_user_id;
    std::optional<int64_t> state;
    std::optional<int64_t> before_started_at_ms;
    std::optional<std::string> before_id;
    int32_t limit{50};
};

struct HistoryExportListQuery
{
    std::optional<int64_t> created_by;
    int32_t limit{50};
};

struct HistorySessionUsage
{
    std::string session_id;
    int64_t used_bytes{0};
};
struct HistoryStatistics
{
    int64_t pending_records{0};
    int64_t pending_oldest_age_ms{0};
    std::map<int32_t,int64_t> sessions_by_state;
    std::map<int32_t,int64_t> gaps_by_reason;
    std::map<int32_t,int64_t> exports_by_state;
    std::vector<HistorySessionUsage> session_usage;
    uint64_t evicted_records_total{0};
    uint64_t evicted_bytes_total{0};
    kit_muduo::LatencySnapshot sqlite_transactions;
};
struct HistoryCapacity
{
    int64_t recording_bytes{0};
    int64_t paused_bytes{0};
    int64_t sealed_bytes{0};
    int64_t pending_delete_bytes{0};
    int64_t artifact_bytes{0};
    int64_t total_bytes{0};
    int64_t session_count{0};
};

} // namespace kit_dao
#endif // __KIT_DAO_HISTORY_ROWS_H__
