import { afterEach, describe, expect, it, vi } from 'vitest';
import { createDomContext, loadCoreScripts, readRepoFile, runScript, flushPromises } from './helpers/browser_context.js';

const SESSION = '0194a501-0000-7000-8000-000000000001';
const RECORD = '0194a501-0000-7000-8000-000000000002';
const PAYLOAD = '0194a501-0000-7000-8000-000000000003';
const contexts = [];
afterEach(() => contexts.splice(0).forEach(context => context.close()));

async function page() {
    const context = createDomContext(readRepoFile('html/interaction_history.html'), 'http://localhost/html/interaction_history.html?projectId=7&apiMode=mock');
    contexts.push(context);
    loadCoreScripts(context);
    context.KitProxy.auth = { requireCurrentUser: vi.fn().mockResolvedValue({ id: 1 }), isCurrentUserAdmin: () => false };
    const session = { session_id: SESSION, project_id: 7, state: 'recording', started_at_ms: 1000, used_bytes: 8, quota_bytes: 100, used_records: 1, quota_records: 10, evicted_records: 2, evicted_bytes: 4 };
    const record = { record_id: RECORD, session_id: SESSION, request_received_ms: 2000, result: 'matched', scope: 'protocol', protocol_id: 12, request_length: 8, response_length: 0 };
    const request = vi.fn(async (path, options) => {
        if (path === '/api/interaction-export-jobs') return { jobs: [] };
        if (path.startsWith('/api/projects/7/interaction-sessions?')) return { sessions: [{ ...session }], next_cursor: null };
        if (path === `/api/interaction-sessions/${SESSION}`) return { ...session };
        if (path.endsWith('/gaps')) return { gaps: [{ reason: 'manual_pause', from_ms: 1500, to_ms: 1700, dropped_records: 0, dropped_bytes: 0 }] };
        if (path.includes('/records?')) return { records: [record], has_more: true, next_cursor: { request_received_ms: 2000, record_id: RECORD } };
        if (path.endsWith('/pause')) { session.state = 'paused'; return { ...session }; }
        if (path.endsWith('/exports')) return { state: 'pending' };
        if (path.endsWith(`/records/${RECORD}`)) return { ...record, content_delivery: 'proxy', request_url: `/api/interaction-history/records/${RECORD}/request`, response_url: `/api/interaction-history/records/${RECORD}/response`, payload_refs: [{ side: 'request', ref_kind: 'multipart_part', part_index: 0, size_bytes: 8, source_meta: { filename: '<img src=x onerror=alert(1)>' }, content_url: `/api/interaction-payloads/${PAYLOAD}/content` }] };
        throw new Error(`Unhandled ${path} ${options?.method}`);
    });
    context.KitProxy.api.history.request = request;
    context.document.getElementById('history-detail').showModal = vi.fn();
    runScript(context, 'js/interaction_history.js');
    await new Promise(resolve => setTimeout(resolve, 25));
    return { context, request, session, ui: context.KitProxy.interactionHistory };
}

describe('服务端交互历史页面', () => {
    // 思路：录制期间禁止导出；排空并暂停后才可提交所选 ID，验证真实请求体而非按钮文字。
    // 示例：recording -> pause -> select RECORD -> selection={mode:record_ids,record_ids:[RECORD]}。
    it('pauses before exporting selected records and shows explicit gaps and overwrites', async () => {
        const { context, request } = await page();
        const byId = id => context.document.getElementById(id);
        expect(byId('history-export-filter').disabled).toBe(true);
        expect(byId('history-overwrite').textContent).toContain('2 条被环形覆盖');
        expect(byId('history-gaps').textContent).toContain('手动暂停');
        byId('history-pause').click(); await flushPromises(15);
        byId('history-select-page').click();
        expect(byId('history-export-selected').disabled).toBe(false);
        byId('history-export-selected').click(); await flushPromises(15);
        const exportCall = request.mock.calls.find(([path]) => path.endsWith('/exports'));
        expect(JSON.parse(exportCall[1].body)).toEqual({ selection: { mode: 'record_ids', record_ids: [RECORD] } });
    });

    // 思路：同毫秒的记录必须同时携带时间和 UUID；应用筛选后下一页游标应清空。
    // 示例：cursor_time=2000&cursor_id=RECORD；filter 导出只携带 protocol_id，不带 cursor。
    it('uses the complete record cursor and exports filters without pagination', async () => {
        const { context, request, ui, session } = await page();
        await ui.loadRecords(true);
        expect(request.mock.calls.some(([path]) => path.includes(`cursor_time=2000&cursor_id=${RECORD}`))).toBe(true);
        session.state = 'paused'; ui.state.session.state = 'paused';
        context.document.querySelector('[name="protocol_id"]').value = '12';
        context.document.getElementById('history-filter').dispatchEvent(new context.Event('submit', { cancelable: true }));
        await flushPromises(15);
        await ui.createExport(false);
        const call = request.mock.calls.find(([path]) => path.endsWith('/exports'));
        expect(JSON.parse(call[1].body)).toEqual({ selection: { mode: 'filter', filter: { protocol_id: 12 } } });
    });

    // 思路：源元数据和内容是非可信输入；危险 filename/SVG 只作文本，禁止任意远程 URL。
    // 示例：filename=<img onerror=...> 不创建图片节点，https://evil 被拒绝。
    it('renders payload metadata as text and restricts proxy content paths', async () => {
        const { context, ui } = await page();
        context.document.querySelector('#history-records button').click(); await flushPromises(15);
        expect(context.document.getElementById('history-detail-content').textContent).toContain('<img src=x');
        expect(context.document.querySelector('#history-detail-content img')).toBeNull();
        expect(() => context.KitProxy.api.history.contentUrl('https://evil.example/content')).toThrow();
        expect(ui.imageType(new TextEncoder().encode('<svg onload="alert(1)">'))).toBe('');
        expect(ui.imageType(new Uint8Array([137, 80, 78, 71, 13, 10, 26, 10]))).toBe('image/png');
    });

    // 思路：一个大文本对象只能读前缀，并主动取消流；文本含标签仍不能成为 DOM。
    // 示例：1 MiB body 的首块 70 KiB -> 64 KiB 上限，reader.cancel() 一次。
    it('bounds preview reads and cancels the stream after the prefix', async () => {
        const { context, ui } = await page();
        context.AbortController = AbortController;
        const bytes = new TextEncoder().encode('<script>alert(1)</script>' + 'x'.repeat(70 * 1024));
        const reader = { read: vi.fn().mockResolvedValue({ value: bytes, done: false }), cancel: vi.fn().mockResolvedValue() };
        context.fetch.mockResolvedValue({ ok: true, body: { getReader: () => reader } });
        await ui.preview(`/api/interaction-history/records/${RECORD}/request`, 1024 * 1024);
        expect(reader.read).toHaveBeenCalledTimes(1); expect(reader.cancel).toHaveBeenCalledTimes(1);
        expect(context.document.getElementById('history-preview').textContent).toContain('仅展示前缀');
        expect(context.document.querySelector('#history-preview script')).toBeNull();
    });

    // 思路：切换会话后旧请求即使最后返回也不得写入当前页。
    // 示例：loadRecords 等待期间 generation 变化 -> 不接受 stale records。
    it('ignores records returned after the user changed session', async () => {
        const { request, ui } = await page();
        let finish;
        request.mockImplementationOnce(() => new Promise(resolve => { finish = resolve; }));
        const pending = ui.loadRecords();
        ui.state.generation += 1;
        finish({ records: [{ record_id: 'stale' }], has_more: false }); await pending;
        expect(ui.state.records[0].record_id).toBe(RECORD);
    });
});

describe('历史通知轮询', () => {
    // 思路：只使用接口实际返回的事件游标，页面隐藏后不再发请求。
    // 示例：summary.last_event_id=8，下一轮 after_event_id=8，hidden 时计数不变。
    it('advances the returned cursor and suspends polling while hidden', async () => {
        const context = createDomContext('<div class="header-action-bar"></div>', 'http://localhost/html/main.html');
        contexts.push(context); loadCoreScripts(context);
        Object.defineProperty(context.document, 'hidden', { configurable: true, value: false });
        context.setTimeout = vi.fn(); context.clearTimeout = vi.fn();
        context.KitProxy.api.history.query = vi.fn().mockResolvedValue({ sessions: [], events: [{ id: 8, kind: 'export_completed', at_ms: 1 }], last_event_id: 8, capacity: {} });
        runScript(context, 'js/history_notifications.js');
        context.KitProxy.historyNotifications.start(); await flushPromises(10);
        await context.KitProxy.historyNotifications.poll();
        expect(context.KitProxy.api.history.query.mock.calls[1][1].after_event_id).toBe(8);
        Object.defineProperty(context.document, 'hidden', { value: true });
        await context.KitProxy.historyNotifications.poll();
        expect(context.KitProxy.api.history.query).toHaveBeenCalledTimes(2);
        expect(context.document.querySelector('[data-history-notices]').textContent).toContain('归档已生成');
        context.KitProxy.historyNotifications.stop();
    });
});
