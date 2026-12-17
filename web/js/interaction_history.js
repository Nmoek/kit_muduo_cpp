(function initInteractionHistory(global) {
    const KitProxy = global.KitProxy;
    const api = KitProxy.api.history;
    const state = { projectId: 0, session: null, sessions: [], sessionCursor: null, cursor: null, records: [], gaps: [], selected: new Set(), filter: {}, generation: 0, previewUrl: null, previewAbort: null, draining: false };
    const sessionLabels = { recording: '录制中', paused: '已暂停', sealed: '已封存' };
    const gapLabels = { manual_pause: '手动暂停', queue_full: '队列满丢弃', persist_failed: '持久化失败', capacity_auto_pause: '容量不足自动暂停', shutdown_drop: '停机丢弃' };
    const el = id => document.getElementById(id);

    function node(tag, text, className) {
        const value = document.createElement(tag);
        if (text !== undefined) value.textContent = String(text);
        if (className) value.className = className;
        return value;
    }
    function size(bytes) { return `${(Number(bytes || 0) / 1024 / 1024).toFixed(2)} MiB`; }
    function date(time) { return time == null ? '未结束' : new Date(time).toLocaleString(); }
    function errorMessage(error) { el('history-error').textContent = error.message || '历史操作失败'; el('history-error').hidden = false; }
    async function attempt(task) {
        el('history-error').hidden = true;
        try { return await task(); } catch (error) { errorMessage(error); return undefined; }
    }
    function action(text, handler) {
        const button = node('button', text);
        button.type = 'button';
        button.addEventListener('click', () => attempt(async () => {
            button.disabled = true;
            try { await handler(); } finally { if (button.isConnected) button.disabled = false; }
        }));
        return button;
    }
    function downloadLink(path, text) {
        const link = node('a', text);
        link.href = api.contentUrl(path);
        link.setAttribute('download', '');
        return link;
    }

    /** 复合游标随筛选重置，避免把上一会话的延迟响应展示给当前会话。 */
    async function loadSessions(more = false) {
        const project = Number(el('history-project-id').value);
        if (!Number.isSafeInteger(project) || project <= 0) throw new Error('请输入有效的测试服务 ID');
        const generation = ++state.generation;
        state.projectId = project;
        if (!more) {
            closePreview();
            state.session = null;
            state.selected.clear();
            state.sessions = [];
            state.sessionCursor = null;
            el('history-session').hidden = true;
        }
        const data = await api.query(`/api/projects/${project}/interaction-sessions`, { limit: 20, ...(more ? state.sessionCursor : {}) });
        if (generation !== state.generation) return;
        state.sessions.push(...data.sessions);
        state.sessionCursor = data.next_cursor;
        renderSessions();
        el('history-more-sessions').hidden = !state.sessionCursor;
        if (!more) {
            const requested = new URLSearchParams(global.location.search).get('sessionId');
            const initial = state.sessions.find(item => item.session_id === requested) || state.sessions[0];
            if (initial) await selectSession(initial);
        }
    }
    function renderSessions() {
        const host = el('history-sessions');
        host.replaceChildren();
        if (!state.sessions.length) host.appendChild(node('p', '暂无历史会话。启动测试服务后收到首条交互会开始录制。'));
        state.sessions.forEach(session => {
            const card = action('', () => selectSession(session));
            card.className = 'history-session-card';
            card.setAttribute('aria-pressed', String(session.session_id === state.session?.session_id));
            card.append(node('strong', `${sessionLabels[session.state]} · ${date(session.started_at_ms)}`), node('small', session.session_id));
            const progress = node('progress');
            progress.max = 100;
            progress.value = Math.max(session.quota_bytes ? session.used_bytes / session.quota_bytes : 0, session.quota_records ? session.used_records / session.quota_records : 0) * 100;
            card.append(progress, node('span', `${size(session.used_bytes)} / ${size(session.quota_bytes)} · ${session.used_records} / ${session.quota_records} 条`), node('span', `已覆盖 ${session.evicted_records} 条 · 结束 ${date(session.sealed_at_ms)}`));
            host.appendChild(card);
        });
    }
    async function selectSession(session) {
        const generation = ++state.generation;
        closePreview();
        state.session = session;
        state.selected.clear();
        state.cursor = null;
        state.draining = false;
        renderSessions();
        const [fresh, gaps] = await Promise.all([
            api.request(`/api/interaction-sessions/${session.session_id}`),
            api.request(`/api/interaction-sessions/${session.session_id}/gaps`),
        ]);
        if (generation !== state.generation) return;
        state.session = fresh;
        state.gaps = gaps.gaps;
        renderSession();
        await loadRecords();
    }
    function renderSession() {
        const session = state.session;
        if (!session) return;
        el('history-session').hidden = false;
        el('history-session-title').textContent = `${sessionLabels[session.state]} · ${session.session_id}`;
        el('history-session-usage').textContent = `${size(session.used_bytes)} / ${size(session.quota_bytes)} · ${session.used_records} / ${session.quota_records} 条${state.draining ? ' · 正在排空' : ''}`;
        el('history-overwrite').textContent = session.evicted_records ? `头部已有 ${session.evicted_records} 条被环形覆盖（${size(session.evicted_bytes)}），本会话并非完整记录。` : '尚无环形覆盖；暂停和丢弃记录见下方空洞提示。';
        el('history-pause').disabled = session.state !== 'recording' || state.draining;
        el('history-resume').disabled = session.state !== 'paused' || state.draining;
        el('history-seal').disabled = session.state === 'sealed' || state.draining;
        el('history-delete').disabled = session.state !== 'sealed' || state.draining;
        el('history-export-filter').disabled = session.state === 'recording' || state.draining;
        el('history-export-selected').disabled = session.state === 'recording' || state.draining || !state.selected.size;
        el('history-export-hint').textContent = session.state === 'recording' ? '暂停并排空后可导出' : `${state.selected.size} 条已选择；归档任务执行期间会保护源会话`;
        el('history-gaps').replaceChildren(...state.gaps.map(gap => node('p', gapText(gap), 'history-gap')));
    }
    function gapText(gap) { return `录制空洞 · ${gapLabels[gap.reason] || gap.reason} · ${date(gap.from_ms)} 至 ${date(gap.to_ms)} · 丢弃 ${gap.dropped_records} 条 / ${size(gap.dropped_bytes)}`; }
    function readFilter() {
        const values = {};
        const form = el('history-filter');
        for (const input of form.elements) {
            if (!input.name || !input.value) continue;
            const value = input.type === 'datetime-local' ? new Date(input.value).getTime() : input.type === 'number' ? Number(input.value) : input.value;
            if (typeof value === 'number' && !Number.isFinite(value)) throw new Error('筛选参数无效');
            values[input.name] = value;
        }
        if (values.received_from_ms > values.received_to_ms) throw new Error('开始时间不能晚于结束时间');
        return values;
    }
    async function loadRecords(more = false) {
        if (!state.session) return;
        const generation = ++state.generation;
        const sessionId = state.session.session_id;
        const data = await api.query(`/api/interaction-sessions/${sessionId}/records`, {
            ...state.filter, limit: 50,
            ...(more && state.cursor ? { cursor_time: state.cursor.request_received_ms, cursor_id: state.cursor.record_id } : {}),
        });
        if (generation !== state.generation) return;
        state.records = data.records;
        state.cursor = data.next_cursor;
        el('history-more-records').hidden = !data.has_more;
        renderRecords();
    }
    function renderRecords() {
        const host = el('history-records');
        host.replaceChildren();
        const gaps = state.gaps.slice().sort((a, b) => b.from_ms - a.from_ms);
        let previous = Infinity;
        state.records.forEach(record => {
            gaps.filter(gap => gap.from_ms <= previous && gap.from_ms >= record.request_received_ms).forEach(gap => {
                const row = node('tr'); const cell = node('td', gapText(gap), 'history-gap'); cell.colSpan = 7; row.append(cell); host.append(row);
            });
            previous = record.request_received_ms - 1;
            const row = node('tr');
            const checkCell = node('td'); const checkbox = node('input'); checkbox.type = 'checkbox'; checkbox.checked = state.selected.has(record.record_id); checkbox.setAttribute('aria-label', `选择 ${record.record_id}`);
            checkbox.addEventListener('change', () => { if (checkbox.checked) state.selected.add(record.record_id); else state.selected.delete(record.record_id); renderSession(); });
            checkCell.append(checkbox); row.append(checkCell);
            const time = node('td', date(record.request_received_ms)); time.appendChild(node('small', record.record_id)); row.append(time);
            row.append(node('td', `${record.protocol_id || '—'} / ${record.scope}`), node('td', `${record.result} / ${record.duration_ms ?? '—'} ms`), node('td', `${record.peer_ip || '—'}:${record.peer_port ?? '—'}`), node('td', `${size(record.request_length)} / ${size(record.response_length)}`));
            const details = node('td'); details.append(action('详情', () => showDetail(record))); row.append(details); host.appendChild(row);
        });
        if (!state.records.length) { const row = node('tr'); const cell = node('td', '没有匹配的历史记录'); cell.colSpan = 7; row.append(cell); host.append(row); }
    }
    async function changeSession(command) {
        const id = state.session.session_id;
        const fresh = await api.command(`/api/interaction-sessions/${id}/${command}`);
        if (state.session?.session_id !== id) return;
        state.sessions = state.sessions.map(item => item.session_id === id ? fresh : item);
        await selectSession(fresh);
    }
    async function createExport(selected) {
        if (!state.session || state.session.state === 'recording' || state.draining) throw new Error('请先暂停并完成排空');
        if (selected && !state.selected.size) throw new Error('请先选择记录');
        const selection = selected ? { mode: 'record_ids', record_ids: Array.from(state.selected) } : { mode: 'filter', filter: state.filter };
        await api.command(`/api/interaction-sessions/${state.session.session_id}/exports`, { selection });
        await loadJobs();
    }
    async function loadJobs() {
        const data = await api.request('/api/interaction-export-jobs');
        const host = el('history-jobs'); host.replaceChildren();
        data.jobs.forEach(job => {
            const row = node('div', undefined, 'history-job');
            row.append(node('span', `${job.job_id} · ${job.state} · ${job.record_count} 条 · ${date(job.created_at_ms)}`));
            if (job.error_message) row.append(node('span', job.error_message));
            if (job.state === 'completed') {
                row.append(downloadLink(job.download_url, '下载归档'), action('删除归档', async () => {
                    if (!global.confirm('删除该归档？源历史不受影响。')) return;
                    await api.request(`/api/interaction-export-jobs/${job.job_id}/artifact`, { method: 'DELETE' }); await loadJobs();
                }));
            }
            host.append(row);
        });
        if (!data.jobs.length) host.append(node('p', '暂无导出任务'));
    }
    function closePreview() {
        state.previewAbort?.abort(); state.previewAbort = null;
        if (state.previewUrl) global.URL.revokeObjectURL(state.previewUrl);
        state.previewUrl = null;
        el('history-preview-image').hidden = true;
        el('history-preview-image').removeAttribute('src');
    }
    /** 只允许经 magic 检测的 PNG/JPEG/GIF/WebP 图片，SVG/HTML 等保持下载。 */
    function imageType(bytes) {
        const prefix = Array.from(bytes.subarray(0, 12));
        if ([137, 80, 78, 71, 13, 10, 26, 10].every((value, index) => prefix[index] === value)) return 'image/png';
        if (prefix[0] === 255 && prefix[1] === 216 && prefix[2] === 255) return 'image/jpeg';
        const ascii = new TextDecoder().decode(bytes.subarray(0, 12));
        if (ascii.startsWith('GIF87a') || ascii.startsWith('GIF89a')) return 'image/gif';
        if (ascii.startsWith('RIFF') && ascii.substring(8) === 'WEBP') return 'image/webp';
        return '';
    }
    /** 无论源对象多大，文本和 hex 只读取 64 KiB 前缀；图片上限 8 MiB。 */
    async function preview(path, expectedSize) {
        closePreview();
        const controller = new AbortController(); state.previewAbort = controller;
        const response = await global.fetch(api.contentUrl(path), { credentials: 'same-origin', signal: controller.signal });
        if (!response.ok) throw new Error(`内容读取失败：HTTP ${response.status}`);
        const reader = response.body.getReader();
        const chunks = []; let total = 0; let limit = 64 * 1024; let mime = ''; let ended = false;
        try {
            while (total < limit) {
                const { value, done } = await reader.read();
                if (done) { ended = true; break; }
                if (!total) {
                    mime = imageType(value);
                    if (mime && expectedSize <= 8 * 1024 * 1024) limit = 8 * 1024 * 1024;
                }
                const part = value.subarray(0, limit - total); chunks.push(part); total += part.length;
            }
        } finally { await reader.cancel(); }
        if (state.previewAbort !== controller || controller.signal.aborted) return;
        const bytes = new Uint8Array(total); let offset = 0; chunks.forEach(part => { bytes.set(part, offset); offset += part.length; });
        const complete = ended || total === expectedSize;
        if (mime && complete && expectedSize <= 8 * 1024 * 1024) {
            state.previewUrl = global.URL.createObjectURL(new Blob([bytes], { type: mime }));
            el('history-preview-image').src = state.previewUrl; el('history-preview-image').hidden = false;
            el('history-preview').textContent = `${mime} · ${size(total)}`;
        } else {
            let text;
            try { text = new TextDecoder('utf-8', { fatal: true }).decode(bytes); if (/[\x00-\x08\x0b\x0c\x0e-\x1f]/.test(text)) text = undefined; } catch (error) { text = undefined; }
            el('history-preview').textContent = (text === undefined ? Array.from(bytes.subarray(0, 4096), value => value.toString(16).padStart(2, '0')).join(' ') : text) + (complete ? '' : '\n…仅展示前缀，完整内容请下载');
        }
    }
    async function showDetail(record) {
        closePreview();
        const id = state.session.session_id;
        const detail = await api.request(`/api/interaction-sessions/${id}/records/${record.record_id}`);
        if (state.session?.session_id !== id) return;
        if (detail.content_delivery !== 'proxy') throw new Error('当前版本仅支持 proxy 内容交付');
        el('history-detail-meta').textContent = JSON.stringify(detail, null, 2);
        el('history-preview').textContent = '选择原始消息或 payload 查看预览';
        const host = el('history-detail-content'); host.replaceChildren();
        const add = (label, path, bytes) => host.append(action(`预览 ${label}`, () => preview(path, bytes)), downloadLink(path, `下载 ${label}`));
        add('请求 wire', detail.request_url, detail.request_length); add('响应 wire', detail.response_url, detail.response_length);
        detail.payload_refs.forEach(ref => add(`${ref.side} ${ref.ref_kind}${ref.part_index == null ? '' : ` #${ref.part_index}`} · ${ref.source_meta?.filename || ref.content_kind}`, ref.content_url, ref.size_bytes));
        el('history-detail').showModal();
    }
    async function init() {
        await KitProxy.auth.requireCurrentUser();
        el('history-force-delete').hidden = !KitProxy.auth.isCurrentUserAdmin();
        el('history-project-id').value = new URLSearchParams(global.location.search).get('projectId') || '';
        el('history-project-form').addEventListener('submit', event => { event.preventDefault(); attempt(() => loadSessions()); });
        el('history-more-sessions').addEventListener('click', () => attempt(() => loadSessions(true)));
        el('history-more-records').addEventListener('click', () => attempt(() => loadRecords(true)));
        el('history-filter').addEventListener('submit', event => { event.preventDefault(); attempt(async () => { state.filter = readFilter(); state.cursor = null; state.selected.clear(); renderSession(); await loadRecords(); }); });
        ['pause', 'resume', 'seal'].forEach(command => el(`history-${command}`).addEventListener('click', () => attempt(() => changeSession(command))));
        el('history-delete').addEventListener('click', () => attempt(async () => { if (!global.confirm('删除该封存会话及源记录？已完成归档保留至到期。')) return; await api.request(`/api/interaction-sessions/${state.session.session_id}`, { method: 'DELETE' }); await loadSessions(); }));
        el('history-force-delete').addEventListener('click', () => attempt(async () => { if (!global.confirm('以管理员身份封存并删除此会话？')) return; await api.command(`/api/admin/interaction-sessions/${state.session.session_id}/force-seal`); await api.request(`/api/admin/interaction-sessions/${state.session.session_id}`, { method: 'DELETE' }); await loadSessions(); }));
        el('history-select-page').addEventListener('click', () => { state.records.forEach(record => state.selected.add(record.record_id)); renderRecords(); renderSession(); });
        el('history-export-selected').addEventListener('click', () => attempt(() => createExport(true)));
        el('history-export-filter').addEventListener('click', () => attempt(() => createExport(false)));
        el('history-refresh-jobs').addEventListener('click', () => attempt(loadJobs));
        el('history-detail-close').addEventListener('click', () => el('history-detail').close());
        el('history-detail').addEventListener('close', closePreview);
        global.addEventListener('pagehide', closePreview);
        document.addEventListener('history-summary', event => {
            const view = event.detail.sessions.find(item => item.session_id === state.session?.session_id);
            if (view) { state.session = { ...state.session, ...view }; state.draining = view.draining; renderSession(); }
            if (event.detail.events.some(item => item.kind === 'export_completed' || item.kind === 'export_failed')) attempt(loadJobs);
        });
        await loadJobs();
        if (el('history-project-id').value) await loadSessions();
    }
    KitProxy.interactionHistory = { state, init, readFilter, selectSession, loadRecords, loadSessions, createExport, imageType, preview, closePreview };
    document.addEventListener('DOMContentLoaded', () => attempt(init), { once: true });
})(typeof window !== 'undefined' ? window : globalThis);
