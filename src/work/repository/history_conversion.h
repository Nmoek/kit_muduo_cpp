/** @brief Repository 内部行映射，不向 Service 暴露存储字段。 */
#ifndef __KIT_HISTORY_CONVERSION_H__
#define __KIT_HISTORY_CONVERSION_H__
#include "repository/history_repository.h"
#include "base/util.h"
namespace kit_domain::history_repo {
using Json = nlohmann::json;
inline HistorySession FromRow(const kit_dao::HistorySession& row)
{
    HistorySession result;
    result.id = row.id;
    result.project_id = row.project_id;
    result.owner_user_id = row.owner_user_id;
    result.state = static_cast<HistorySessionState>(row.state);
    result.quota_bytes = row.quota_bytes;
    result.quota_records = row.quota_records;
    result.used_bytes = row.used_bytes;
    result.used_records = row.used_records;
    result.evicted_records = row.evicted_records;
    result.evicted_bytes = row.evicted_bytes;
    result.started_at_ms = row.started_at_ms;
    result.sealed_at_ms = row.sealed_at_ms;
    result.sealed_by_user_id = row.sealed_by_user_id;
    result.last_activity_ms = row.last_activity_ms;
    return result;
}
inline kit_dao::HistorySession ToRow(const HistorySession& row)
{
    kit_dao::HistorySession result;
    result.id = row.id;
    result.project_id = row.project_id;
    result.owner_user_id = row.owner_user_id;
    result.state = static_cast<int32_t>(row.state);
    result.quota_bytes = row.quota_bytes;
    result.quota_records = row.quota_records;
    result.used_bytes = row.used_bytes;
    result.used_records = row.used_records;
    result.evicted_records = row.evicted_records;
    result.evicted_bytes = row.evicted_bytes;
    result.started_at_ms = row.started_at_ms;
    result.sealed_at_ms = row.sealed_at_ms;
    result.sealed_by_user_id = row.sealed_by_user_id;
    result.last_activity_ms = row.last_activity_ms;
    return result;
}
inline HistoryPayloadRef FromRow(const kit_dao::HistoryPayloadRef& row)
{
    HistoryPayloadRef result;
    result.id = row.id;
    result.record_id = row.record_id;
    result.source_object_id = row.source_object_id;
    result.side = static_cast<HistorySide>(row.side);
    result.ref_kind = static_cast<HistoryPayloadRefKind>(row.ref_kind);
    result.part_index = row.part_index;
    result.size_bytes = row.size_bytes;
    result.content_kind = static_cast<InteractionPayloadKind>(row.content_kind);
    result.parse_state = static_cast<HistoryPayloadParseState>(row.parse_state);
    result.parse_error = row.parse_error;
    result.ranges = Json::parse(row.ranges_json).get<std::vector<PayloadByteRange>>();
    if(row.source_meta_json) { result.source_meta = Json::parse(*row.source_meta_json).get<HistoryPayloadSourceMeta>(); }
    return result;
}
inline kit_dao::HistoryPayloadRef ToRow(const HistoryPayloadRef& row)
{
    kit_dao::HistoryPayloadRef result;
    result.id = row.id;
    result.record_id = row.record_id;
    result.source_object_id = row.source_object_id;
    result.side = static_cast<int32_t>(row.side);
    result.ref_kind = static_cast<int32_t>(row.ref_kind);
    result.part_index = row.part_index;
    result.size_bytes = row.size_bytes;
    result.content_kind = static_cast<int32_t>(row.content_kind);
    result.parse_state = static_cast<int32_t>(row.parse_state);
    result.parse_error = row.parse_error;
    result.ranges_json = Json(row.ranges).dump();
    if(row.source_meta) { result.source_meta_json = Json(*row.source_meta).dump(); }
    return result;
}
inline HistorySessionGap FromRow(const kit_dao::HistoryGap& row)
{
    HistorySessionGap result;
    result.id = row.id;
    result.session_id = row.session_id;
    result.reason = static_cast<HistorySessionGapReason>(row.reason);
    result.from_ms = row.from_ms;
    result.to_ms = row.to_ms;
    result.dropped_records = row.dropped_records;
    result.dropped_bytes = row.dropped_bytes;
    return result;
}
inline kit_dao::HistoryGap ToRow(const HistorySessionGap& row)
{
    kit_dao::HistoryGap result;
    result.id = row.id;
    result.session_id = row.session_id;
    result.reason = static_cast<int32_t>(row.reason);
    result.from_ms = row.from_ms;
    result.to_ms = row.to_ms;
    result.dropped_records = row.dropped_records;
    result.dropped_bytes = row.dropped_bytes;
    return result;
}
inline HistoryExportJob FromRow(const kit_dao::HistoryExportJob& row)
{
    HistoryExportJob result;
    result.id = row.id;
    result.session_id = row.source_session_id;
    result.project_id = row.project_id;
    result.created_by = row.created_by;
    result.state = static_cast<HistoryExportJobState>(row.state);
    result.selection_mode = static_cast<HistoryExportSelectionMode>(row.selection_mode);
    result.record_count = row.record_count;
    result.logical_size_bytes = row.logical_size_bytes;
    result.artifact_object_id = row.artifact_object_id;
    result.error_message = row.error_message;
    result.created_at_ms = row.created_at_ms;
    result.started_at_ms = row.started_at_ms;
    result.completed_at_ms = row.completed_at_ms;
    result.expires_at_ms = row.expires_at_ms;
    if(row.filter_json) { result.filter = Json::parse(*row.filter_json); }
    return result;
}
inline HistoryCapacity FromRow(const kit_dao::HistoryCapacity& row)
{
    HistoryCapacity result;
    result.recording_bytes = row.recording_bytes;
    result.paused_bytes = row.paused_bytes;
    result.sealed_bytes = row.sealed_bytes;
    result.pending_delete_bytes = row.pending_delete_bytes;
    result.artifact_bytes = row.artifact_bytes;
    result.total_bytes = row.total_bytes;
    result.session_count = row.session_count;
    return result;
}
inline HistoryNotification FromRow(const kit_dao::HistoryNotification& row)
{
    HistoryNotification result;
    result.id = row.id;
    result.target_user_id = row.target_user_id;
    result.kind = row.kind;
    result.severity = row.severity;
    result.created_at_ms = row.created_at_ms;
    result.payload = Json::parse(row.payload_json);
    return result;
}
inline kit_dao::HistoryNotification ToRow(const HistoryNotification& row)
{
    kit_dao::HistoryNotification result;
    result.id = row.id;
    result.target_user_id = row.target_user_id;
    result.kind = row.kind;
    result.severity = row.severity;
    result.created_at_ms = row.created_at_ms;
    result.payload_json = row.payload.dump();
    return result;
}
inline HistoryRecordSummary FromRow(const kit_dao::HistoryInteraction& row)
{
    HistoryRecordSummary result;
    result.id = row.id;
    result.session_id = row.session_id;
    result.project_id = row.project_id;
    result.protocol_id = row.protocol_id;
    result.scope = static_cast<InteractionScope>(row.scope);
    result.protocol_type = static_cast<ProtocolType>(row.protocol_type);
    result.result = static_cast<InteractionResult>(row.result);
    result.request_received_ms = row.request_received_ms;
    result.duration_ms = row.duration_ms;
    result.peer_ip = row.peer_ip;
    result.peer_port = row.peer_port;
    result.request_length = row.request_length;
    result.response_length = row.response_length;
    result.error_message = row.error_message;
    return result;
}
inline kit_dao::HistoryRecordQuery ToRow(const HistoryQuery& query)
{
    kit_dao::HistoryRecordQuery row;
    row.session_id = query.session_id;
    row.received_from_ms = query.received_from_ms; row.received_to_ms = query.received_to_ms;
    if(query.scope) { row.scope = static_cast<int32_t>(*query.scope); }
    row.protocol_id = query.protocol_id;
    if(query.result) { row.result = static_cast<int32_t>(*query.result); }
    row.peer_ip = query.peer_ip;
    if(query.cursor) { row.cursor_time = query.cursor->request_received_ms; row.cursor_id = query.cursor->record_id; }
    return row;
}
inline kit_dao::HistorySessionListQuery ToRow(const HistorySessionListQuery& query)
{
    kit_dao::HistorySessionListQuery row;
    row.project_id = query.project_id; row.owner_user_id = query.owner_user_id;
    if(query.state) { row.state = static_cast<int32_t>(*query.state); }
    row.before_started_at_ms = query.before_started_at_ms; row.before_id = query.before_id;
    row.limit = query.limit;
    return row;
}
inline kit_dao::HistoryGap DropRow(const HistoryDropBatch& batch)
{
    return {batch.id, batch.session_id, static_cast<int32_t>(batch.reason),
        batch.from_ms, batch.to_ms, batch.dropped_records, static_cast<int64_t>(batch.dropped_bytes)};
}
} // namespace kit_domain::history_repo
#endif
