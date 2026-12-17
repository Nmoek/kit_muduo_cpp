// Generated once from the reviewed V3 schema; published migration SQL is immutable.
#ifndef __KIT_HISTORY_SCHEMA_H__
#define __KIT_HISTORY_SCHEMA_H__
namespace kit_dao {
inline constexpr char kInitialHistorySchema[] = R"historysql(
-- ---------------------------------------------------------------------------
-- migration 记录
-- ---------------------------------------------------------------------------

-- ---------------------------------------------------------------------------
-- 录制会话
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_sessions (
    id                      TEXT PRIMARY KEY,
    project_id              INTEGER NOT NULL,
    owner_user_id           INTEGER NOT NULL,
    state                   INTEGER NOT NULL CHECK(state IN (1, 2, 3)),
    quota_bytes             INTEGER NOT NULL CHECK(quota_bytes > 0),
    quota_records           INTEGER NOT NULL CHECK(quota_records > 0),
    used_bytes              INTEGER NOT NULL DEFAULT 0 CHECK(used_bytes >= 0),
    used_records            INTEGER NOT NULL DEFAULT 0 CHECK(used_records >= 0),
    evicted_records         INTEGER NOT NULL DEFAULT 0 CHECK(evicted_records >= 0),
    evicted_bytes           INTEGER NOT NULL DEFAULT 0 CHECK(evicted_bytes >= 0),
    started_at_ms           INTEGER NOT NULL,
    sealed_at_ms            INTEGER,
    sealed_by_user_id       INTEGER,
    last_activity_ms        INTEGER NOT NULL,
    CHECK((state = 3 AND sealed_at_ms IS NOT NULL)
       OR (state <> 3 AND sealed_at_ms IS NULL))
);

-- 一个项目同时最多一个非 sealed 会话
CREATE UNIQUE INDEX uq_session_active_project
    ON interaction_sessions(project_id) WHERE state IN (1, 2);

-- ---------------------------------------------------------------------------
-- 对象
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_objects (
    id                      TEXT PRIMARY KEY,
    object_kind             INTEGER NOT NULL CHECK(object_kind IN (1, 2)),
    storage_location_id     TEXT NOT NULL,
    object_key              TEXT NOT NULL,
    expected_size_bytes     INTEGER NOT NULL CHECK(expected_size_bytes >= 0),
    expected_sha256         TEXT NOT NULL CHECK(length(expected_sha256) = 64),
    export_job_id           TEXT,
    size_bytes              INTEGER CHECK(size_bytes IS NULL OR size_bytes >= 0),
    sha256                  TEXT,
    state                   INTEGER NOT NULL CHECK(state IN (1, 2, 3, 4, 5)),
    failure_reason          TEXT NOT NULL DEFAULT '',
    retry_count             INTEGER NOT NULL DEFAULT 0 CHECK(retry_count >= 0),
    created_at_ms           INTEGER NOT NULL,
    updated_at_ms           INTEGER NOT NULL,
    CHECK(sha256 IS NULL OR length(sha256) = 64),
    CHECK((state = 2 AND size_bytes IS NOT NULL AND sha256 IS NOT NULL)
       OR state <> 2),
    UNIQUE(storage_location_id, object_key),
    CHECK((object_kind = 1 AND export_job_id IS NULL)
       OR (object_kind = 2 AND export_job_id IS NOT NULL)),
    CHECK(state <> 2 OR (size_bytes = expected_size_bytes AND sha256 = expected_sha256))
);

-- ---------------------------------------------------------------------------
-- 交互记录
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_records (
    id                      TEXT PRIMARY KEY,
    session_id              TEXT NOT NULL
                              REFERENCES interaction_sessions(id) ON DELETE CASCADE,
    project_id              INTEGER NOT NULL,
    protocol_id             INTEGER NOT NULL DEFAULT 0,
    scope                   INTEGER NOT NULL CHECK(scope IN (1, 2)),
    protocol_type           INTEGER NOT NULL,
    result                  INTEGER NOT NULL,
    state                   INTEGER NOT NULL CHECK(state IN (1, 2, 3)),
    request_received_ms     INTEGER NOT NULL,
    response_queued_ms      INTEGER,
    duration_ms             INTEGER,
    peer_ip                 TEXT NOT NULL DEFAULT '',
    peer_port               INTEGER,
    wire_object_id          TEXT NOT NULL REFERENCES interaction_objects(id),
    request_offset          INTEGER NOT NULL DEFAULT 0 CHECK(request_offset = 0),
    request_length          INTEGER NOT NULL CHECK(request_length >= 0),
    response_offset         INTEGER NOT NULL CHECK(response_offset >= 0),
    response_length         INTEGER NOT NULL CHECK(response_length >= 0),
    bundle_size_bytes       INTEGER NOT NULL CHECK(bundle_size_bytes >= 0),
    error_message           TEXT NOT NULL DEFAULT '',
    protocol_meta_json      TEXT CHECK(protocol_meta_json IS NULL
                                       OR json_valid(protocol_meta_json)),
    persisted_at_ms         INTEGER,
    created_at_ms           INTEGER NOT NULL,
    CHECK(response_offset = request_offset + request_length),
    CHECK(bundle_size_bytes = request_length + response_length),
    CHECK((scope = 1 AND protocol_id > 0)
       OR (scope = 2 AND protocol_id = 0)),
    CHECK(peer_port IS NULL OR (peer_port >= 0 AND peer_port <= 65535))
);

-- ---------------------------------------------------------------------------
-- payload 引用
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_payload_refs (
    id                      TEXT PRIMARY KEY,
    record_id               TEXT NOT NULL
                              REFERENCES interaction_records(id) ON DELETE CASCADE,
    source_object_id        TEXT NOT NULL REFERENCES interaction_objects(id),
    side                    INTEGER NOT NULL CHECK(side IN (1, 2, 3)),
    ref_kind                INTEGER NOT NULL CHECK(ref_kind IN (1, 2)),
    part_index              INTEGER,
    ranges_json             TEXT NOT NULL CHECK(json_valid(ranges_json)),
    size_bytes              INTEGER NOT NULL CHECK(size_bytes >= 0),
    content_kind            INTEGER NOT NULL CHECK(content_kind BETWEEN 0 AND 11),
    source_meta_json        TEXT CHECK(source_meta_json IS NULL
                                       OR json_valid(source_meta_json)),
    parse_state             INTEGER NOT NULL CHECK(parse_state IN (1, 2, 3, 4)),
    parse_error             TEXT NOT NULL DEFAULT '',
    CHECK(part_index IS NULL OR part_index >= 0)
);

-- ---------------------------------------------------------------------------
-- 会话不连续区间
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_session_gaps (
    id                      TEXT PRIMARY KEY,
    session_id              TEXT NOT NULL
                              REFERENCES interaction_sessions(id) ON DELETE CASCADE,
    reason                  INTEGER NOT NULL CHECK(reason IN (1, 2, 3, 4, 5)),
    from_ms                 INTEGER NOT NULL,
    to_ms                   INTEGER,
    dropped_records         INTEGER NOT NULL DEFAULT 0 CHECK(dropped_records >= 0),
    dropped_bytes           INTEGER NOT NULL DEFAULT 0 CHECK(dropped_bytes >= 0),
    CHECK(to_ms IS NULL OR to_ms >= from_ms)
);

-- 同一会话同一成因最多一个未闭合区间
CREATE UNIQUE INDEX uq_session_gap_open
    ON interaction_session_gaps(session_id, reason) WHERE to_ms IS NULL;

-- ---------------------------------------------------------------------------
-- 会话操作审计
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_session_audits (
    id                      TEXT PRIMARY KEY,
    session_id              TEXT NOT NULL,
    action                  INTEGER NOT NULL,
    actor_user_id           INTEGER,
    detail                  TEXT NOT NULL DEFAULT '',
    created_at_ms           INTEGER NOT NULL
);

-- ---------------------------------------------------------------------------
-- 导出任务
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_export_jobs (
    id                      TEXT PRIMARY KEY,
    session_id              TEXT REFERENCES interaction_sessions(id) ON DELETE SET NULL,
    source_session_id       TEXT NOT NULL,
    project_id              INTEGER NOT NULL,
    created_by              INTEGER NOT NULL,
    state                   INTEGER NOT NULL CHECK(state IN (1, 2, 3, 4, 5)),
    selection_mode          INTEGER NOT NULL CHECK(selection_mode IN (1, 2)),
    filter_json             TEXT CHECK(filter_json IS NULL OR json_valid(filter_json)),
    record_count            INTEGER NOT NULL DEFAULT 0 CHECK(record_count >= 0),
    logical_size_bytes      INTEGER NOT NULL DEFAULT 0 CHECK(logical_size_bytes >= 0),
    artifact_object_id      TEXT REFERENCES interaction_objects(id),
    error_message           TEXT NOT NULL DEFAULT '',
    retry_count             INTEGER NOT NULL DEFAULT 0 CHECK(retry_count >= 0),
    created_at_ms           INTEGER NOT NULL,
    started_at_ms           INTEGER,
    completed_at_ms         INTEGER,
    expires_at_ms           INTEGER
);

CREATE TABLE interaction_export_job_records (
    job_id                  TEXT NOT NULL
                              REFERENCES interaction_export_jobs(id) ON DELETE CASCADE,
    record_id               TEXT NOT NULL
                              REFERENCES interaction_records(id) ON DELETE RESTRICT,
    ordinal                 INTEGER NOT NULL CHECK(ordinal >= 0),
    PRIMARY KEY(job_id, record_id),
    UNIQUE(job_id, ordinal)
);

-- ---------------------------------------------------------------------------
-- 通知事件
-- ---------------------------------------------------------------------------
CREATE TABLE interaction_notification_events (
    id                      INTEGER PRIMARY KEY AUTOINCREMENT,
    target_user_id          INTEGER NOT NULL,
    kind                    TEXT NOT NULL,
    severity                INTEGER NOT NULL CHECK(severity IN (1, 2, 3)),
    payload_json            TEXT NOT NULL CHECK(json_valid(payload_json)),
    created_at_ms           INTEGER NOT NULL
);

CREATE INDEX idx_record_session_time
    ON interaction_records(session_id, request_received_ms DESC, id DESC);
CREATE INDEX idx_record_session_protocol_time
    ON interaction_records(session_id, protocol_id, request_received_ms DESC, id DESC);
CREATE INDEX idx_record_session_result_time
    ON interaction_records(session_id, result, request_received_ms DESC, id DESC);
CREATE INDEX idx_record_session_peer_time
    ON interaction_records(session_id, peer_ip, request_received_ms DESC, id DESC);
-- 环形覆盖按最旧顺序取
CREATE INDEX idx_record_session_oldest
    ON interaction_records(session_id, request_received_ms ASC, id ASC);
CREATE INDEX idx_record_state_created
    ON interaction_records(state, created_at_ms);
CREATE INDEX idx_record_object
    ON interaction_records(wire_object_id);

CREATE INDEX idx_payload_record
    ON interaction_payload_refs(record_id, side, part_index);
CREATE INDEX idx_payload_object
    ON interaction_payload_refs(source_object_id);

CREATE UNIQUE INDEX uq_export_object_job
    ON interaction_objects(export_job_id) WHERE object_kind = 2;

CREATE INDEX idx_object_state_updated
    ON interaction_objects(state, updated_at_ms);

CREATE INDEX idx_session_owner_state
    ON interaction_sessions(owner_user_id, state, started_at_ms DESC);
CREATE INDEX idx_session_project_state
    ON interaction_sessions(project_id, state, started_at_ms DESC);

CREATE INDEX idx_gap_session_time
    ON interaction_session_gaps(session_id, from_ms DESC);

CREATE INDEX idx_audit_session_time
    ON interaction_session_audits(session_id, created_at_ms DESC);

CREATE INDEX idx_export_owner_created
    ON interaction_export_jobs(created_by, created_at_ms DESC);
CREATE INDEX idx_export_state_created
    ON interaction_export_jobs(state, created_at_ms);
CREATE INDEX idx_export_expiry
    ON interaction_export_jobs(state, expires_at_ms);
CREATE INDEX idx_export_record
    ON interaction_export_job_records(record_id, job_id);

CREATE INDEX idx_notify_user_id
    ON interaction_notification_events(target_user_id, id DESC);
)historysql";
} // namespace kit_dao
#endif
