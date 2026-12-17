#include "web/history_vo.h"
namespace kit_domain {
namespace {
using Json=nlohmann::json;
template<class T> Json Nullable(const std::optional<T>& value) { return value ? Json(*value) : Json(nullptr); }
Json Payload(const HistoryPayloadRef& ref)
{
    return {{"payload_ref_id",ref.id},{"record_id",ref.record_id},
        {"side",ref.side==HistorySide::kResponse ? "response" : "request"},
        {"ref_kind",ref.ref_kind==HistoryPayloadRefKind::kMultipartPart ? "multipart_part" : "whole_body"},
        {"part_index",Nullable(ref.part_index)},{"ranges",ref.ranges},{"size_bytes",ref.size_bytes},
        {"content_kind",ref.content_kind},{"source_meta",Nullable(ref.source_meta)},
        {"parse_state",ref.parse_state==HistoryPayloadParseState::kOk ? "ok" : ref.parse_state==HistoryPayloadParseState::kFailed ? "failed" :
            ref.parse_state==HistoryPayloadParseState::kTruncated ? "truncated" : "not_parsed"},{"parse_error",ref.parse_error},
        {"content_url","/api/interaction-payloads/"+ref.id+"/content"}};
}
}
Json HistoryJson(const HistorySession& value)
{
    return {{"session_id",value.id},{"project_id",value.project_id},{"owner_user_id",value.owner_user_id},{"state",value.state},
        {"quota_bytes",value.quota_bytes},{"quota_records",value.quota_records},{"used_bytes",value.used_bytes},{"used_records",value.used_records},
        {"evicted_records",value.evicted_records},{"evicted_bytes",value.evicted_bytes},{"started_at_ms",value.started_at_ms},
        {"sealed_at_ms",Nullable(value.sealed_at_ms)},{"sealed_by_user_id",Nullable(value.sealed_by_user_id)},{"last_activity_ms",value.last_activity_ms}};
}
Json HistoryJson(const HistorySessionGap& value)
{ return {{"gap_id",value.id},{"session_id",value.session_id},{"reason",value.reason},{"from_ms",value.from_ms},{"to_ms",Nullable(value.to_ms)},
    {"dropped_records",value.dropped_records},{"dropped_bytes",value.dropped_bytes}}; }
Json HistoryJson(const HistoryRecordSummary& value)
{
    return {{"record_id",value.id},{"session_id",value.session_id},{"project_id",value.project_id},{"protocol_id",value.protocol_id},
        {"scope",value.scope},{"protocol_type",value.protocol_type},{"result",value.result},{"request_received_ms",value.request_received_ms},
        {"duration_ms",Nullable(value.duration_ms)},{"peer_ip",value.peer_ip},{"peer_port",Nullable(value.peer_port)},
        {"request_length",value.request_length},{"response_length",value.response_length},{"error_message",value.error_message}};
}
Json HistoryJson(const HistoryDetail& value)
{
    auto json=HistoryJson(value.summary); json["request_offset"]=value.request_offset; json["response_offset"]=value.response_offset;
    json["protocol_meta"]=Nullable(value.protocol_meta); json["payload_refs"]=Json::array();
    for(const auto& ref:value.payload_refs) { json["payload_refs"].push_back(Payload(ref)); }
    json["content_delivery"]="proxy";
    json["request_url"]="/api/interaction-history/records/"+value.summary.id+"/request";
    json["response_url"]="/api/interaction-history/records/"+value.summary.id+"/response";
    return json;
}
Json HistoryJson(const HistoryPage& value)
{
    Json json={{"records",Json::array()},{"next_cursor",Nullable(value.next_cursor)},{"has_more",value.has_more},{"content_delivery","proxy"}};
    for(const auto& record:value.records) { json["records"].push_back(HistoryJson(record)); } return json;
}
Json HistoryJson(const HistoryExportJob& value)
{
    return {{"job_id",value.id},{"session_id",value.session_id},{"project_id",value.project_id},{"created_by",value.created_by},
        {"state",value.state},{"selection_mode",value.selection_mode==HistoryExportSelectionMode::kRecordIds ? "record_ids" : "filter"},
        {"record_count",value.record_count},{"logical_size_bytes",value.logical_size_bytes},{"error_message",value.error_message},
        {"created_at_ms",value.created_at_ms},{"started_at_ms",Nullable(value.started_at_ms)},
        {"completed_at_ms",Nullable(value.completed_at_ms)},{"expires_at_ms",Nullable(value.expires_at_ms)},
        {"download_url","/api/interaction-export-jobs/"+value.id+"/download"},{"content_delivery","proxy"}};
}
Json HistoryJson(const HistoryCapacity& value)
{
    return {{"recording_bytes",value.recording_bytes},{"paused_bytes",value.paused_bytes},{"sealed_bytes",value.sealed_bytes},
        {"pending_delete_bytes",value.pending_delete_bytes},{"artifact_bytes",value.artifact_bytes},{"temporary_bytes",value.temporary_bytes},
        {"used_bytes",value.total_bytes},{"limit_bytes",value.limit_bytes},{"available_bytes",Nullable(value.available_bytes)},
        {"session_count",value.session_count},{"used_percent",value.used_percent},{"degraded",value.degraded}};
}
Json HistoryJson(const NotificationSummary& value)
{
    Json json={{"sessions",Json::array()},{"events",Json::array()},{"capacity",HistoryJson(value.capacity)},{"last_event_id",value.last_event_id}};
    for(const auto& view:value.sessions)
    {
        auto session=HistoryJson(view.session); session["project_name"]=view.project_name;
        session["draining"]=view.draining; session["has_open_gap"]=view.has_open_gap;
        json["sessions"].push_back(std::move(session));
    }
    for(const auto& event:value.events)
    {
        auto item=event.payload; if(!item.is_object()) { item=Json::object(); }
        item["id"]=event.id; item["kind"]=event.kind; item["severity"]=event.severity; item["at_ms"]=event.created_at_ms;
        json["events"].push_back(std::move(item));
    }
    return json;
}
} // namespace kit_domain
