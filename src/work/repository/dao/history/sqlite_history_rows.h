// Explicit typed mapping for the versioned history schema. Never use SELECT *.
#ifndef __KIT_SQLITE_HISTORY_ROWS_H__
#define __KIT_SQLITE_HISTORY_ROWS_H__
#include "sqlite_history_detail.h"
namespace kit_dao::history_sql {
template<> struct Row<HistorySession>
{
    static constexpr const char* table = "interaction_sessions";
    static constexpr const char* columns = "id,project_id,owner_user_id,state,quota_bytes,quota_records,used_bytes,used_records,evicted_records,evicted_bytes,started_at_ms,sealed_at_ms,sealed_by_user_id,last_activity_ms";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.project_id, value.owner_user_id, value.state, value.quota_bytes, value.quota_records, value.used_bytes, value.used_records, value.evicted_records, value.evicted_bytes, value.started_at_ms, value.sealed_at_ms, value.sealed_by_user_id, value.last_activity_ms);
    }
};
template<> struct Row<HistoryObject>
{
    static constexpr const char* table = "interaction_objects";
    static constexpr const char* columns = "id,object_kind,storage_location_id,object_key,expected_size_bytes,expected_sha256,export_job_id,size_bytes,sha256,state,failure_reason,retry_count,created_at_ms,updated_at_ms";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.object_kind, value.storage_location_id, value.object_key, value.expected_size_bytes, value.expected_sha256, value.export_job_id, value.size_bytes, value.sha256, value.state, value.failure_reason, value.retry_count, value.created_at_ms, value.updated_at_ms);
    }
};
template<> struct Row<HistoryInteraction>
{
    static constexpr const char* table = "interaction_records";
    static constexpr const char* columns = "id,session_id,project_id,protocol_id,scope,protocol_type,result,state,request_received_ms,response_queued_ms,duration_ms,peer_ip,peer_port,wire_object_id,request_offset,request_length,response_offset,response_length,bundle_size_bytes,error_message,protocol_meta_json,persisted_at_ms,created_at_ms";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.session_id, value.project_id, value.protocol_id, value.scope, value.protocol_type, value.result, value.state, value.request_received_ms, value.response_queued_ms, value.duration_ms, value.peer_ip, value.peer_port, value.wire_object_id, value.request_offset, value.request_length, value.response_offset, value.response_length, value.bundle_size_bytes, value.error_message, value.protocol_meta_json, value.persisted_at_ms, value.created_at_ms);
    }
};
template<> struct Row<HistoryPayloadRef>
{
    static constexpr const char* table = "interaction_payload_refs";
    static constexpr const char* columns = "id,record_id,source_object_id,side,ref_kind,part_index,ranges_json,size_bytes,content_kind,source_meta_json,parse_state,parse_error";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.record_id, value.source_object_id, value.side, value.ref_kind, value.part_index, value.ranges_json, value.size_bytes, value.content_kind, value.source_meta_json, value.parse_state, value.parse_error);
    }
};
template<> struct Row<HistoryGap>
{
    static constexpr const char* table = "interaction_session_gaps";
    static constexpr const char* columns = "id,session_id,reason,from_ms,to_ms,dropped_records,dropped_bytes";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.session_id, value.reason, value.from_ms, value.to_ms, value.dropped_records, value.dropped_bytes);
    }
};
template<> struct Row<HistorySessionAudit>
{
    static constexpr const char* table = "interaction_session_audits";
    static constexpr const char* columns = "id,session_id,action,actor_user_id,detail,created_at_ms";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.session_id, value.action, value.actor_user_id, value.detail, value.created_at_ms);
    }
};
template<> struct Row<HistoryExportJob>
{
    static constexpr const char* table = "interaction_export_jobs";
    static constexpr const char* columns = "id,session_id,source_session_id,project_id,created_by,state,selection_mode,filter_json,archive_snapshot_json,record_count,logical_size_bytes,artifact_object_id,error_message,retry_count,created_at_ms,started_at_ms,completed_at_ms,expires_at_ms";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.session_id, value.source_session_id, value.project_id, value.created_by, value.state, value.selection_mode, value.filter_json, value.archive_snapshot_json, value.record_count, value.logical_size_bytes, value.artifact_object_id, value.error_message, value.retry_count, value.created_at_ms, value.started_at_ms, value.completed_at_ms, value.expires_at_ms);
    }
};
template<> struct Row<HistoryExportJobRecord>
{
    static constexpr const char* table = "interaction_export_job_records";
    static constexpr const char* columns = "job_id,record_id,ordinal";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.job_id, value.record_id, value.ordinal);
    }
};
template<> struct Row<HistoryNotification>
{
    static constexpr const char* table = "interaction_notification_events";
    static constexpr const char* columns = "id,target_user_id,kind,severity,payload_json,created_at_ms";
    template<class T> static auto Fields(T& value)
    {
        return std::tie(value.id, value.target_user_id, value.kind, value.severity, value.payload_json, value.created_at_ms);
    }
};
} // namespace kit_dao::history_sql
#endif
