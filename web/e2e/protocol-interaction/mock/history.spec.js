import { test, expect } from '@playwright/test';
import { loginAsNormal } from '../../helpers/auth.js';

const SESSION = '0194a501-0000-7000-8000-000000000001';
const RECORD = '0194a501-0000-7000-8000-000000000002';
const JOB = '0194a501-0000-7000-8000-000000000003';

async function installHistory(context) {
    await context.addInitScript(({ sessionId, recordId, jobId }) => {
        document.addEventListener('DOMContentLoaded', () => {
            const session = { session_id: sessionId, project_id: 7, state: 'recording', started_at_ms: 1000, used_bytes: 8, quota_bytes: 100, used_records: 1, quota_records: 10, evicted_records: 2, evicted_bytes: 4 };
            const record = { record_id: recordId, session_id: sessionId, request_received_ms: 2000, result: 'matched', scope: 'protocol', protocol_id: 12, request_length: 8, response_length: 0 };
            let job = null;
            window.KitProxy.mocks.historyRequest = async (path, options = {}) => {
                if (path.startsWith('/api/notifications/summary')) return { sessions: [], events: [], last_event_id: 0, capacity: {} };
                if (path.startsWith('/api/projects/7/interaction-sessions?')) return { sessions: [session], next_cursor: null };
                if (path === `/api/interaction-sessions/${sessionId}`) return session;
                if (path.endsWith('/gaps')) return { gaps: [{ reason: 'queue_full', from_ms: 1500, to_ms: 1700, dropped_records: 3, dropped_bytes: 10 }] };
                if (path.includes('/records?')) return { records: [record], has_more: false, next_cursor: null };
                if (path.endsWith('/pause')) { session.state = 'paused'; return session; }
                if (path.endsWith('/exports')) {
                    window.historyExportSelection = JSON.parse(options.body).selection;
                    job = { job_id: jobId, state: 'completed', record_count: 1, created_at_ms: 3000, download_url: `/api/interaction-export-jobs/${jobId}/download` };
                    return job;
                }
                if (path === '/api/interaction-export-jobs') return { jobs: job ? [job] : [] };
                if (path.endsWith(`/records/${recordId}`)) return { ...record, content_delivery: 'proxy', request_url: `/api/interaction-history/records/${recordId}/request`, response_url: `/api/interaction-history/records/${recordId}/response`, payload_refs: [] };
                throw new Error(`Unexpected ${path}`);
            };
        });
    }, { sessionId: SESSION, recordId: RECORD, jobId: JOB });
}

/**
 * 思路：真实浏览器登录后从历史页完成 pause -> select -> export，并检查不连续提示。
 * 示例：recording 禁止导出；暂停后创建任务并提供固定路由的 tar.zst 下载。
 */
test('历史会话暂停后导出，并始终展示覆盖和丢弃提示', async ({ page, context }) => {
    await installHistory(context);
    await loginAsNormal(page, context, '/html/interaction_history.html?apiMode=mock&projectId=7');
    await expect(page.locator('#history-export-filter')).toBeDisabled();
    await expect(page.locator('#history-overwrite')).toContainText('2 条被环形覆盖');
    await expect(page.locator('#history-gaps')).toContainText('队列满丢弃');
    await page.getByRole('button', { name: '暂停录制', exact: true }).click();
    await page.getByRole('button', { name: '选择当前页', exact: true }).click();
    await page.getByRole('button', { name: '导出所选记录', exact: true }).click();
    await expect(page.getByRole('link', { name: '下载归档' })).toHaveAttribute('href', `/api/interaction-export-jobs/${JOB}/download`);
    expect(await page.evaluate(() => window.historyExportSelection)).toEqual({ mode: 'record_ids', record_ids: [RECORD] });
    await expect(page.locator('#history-error')).toBeHidden();
});

/**
 * 思路：详情内的原始内容只进入 pre 文本节点；浏览器不能执行源报文标签。
 * 示例：wire="<img src=x onerror=...>" -> 文字可见，脚本标记未设置。
 */
test('历史详情预览将 HTML 报文作为文本展示', async ({ page, context }) => {
    await installHistory(context);
    await page.route(`**/api/interaction-history/records/${RECORD}/request`, route => route.fulfill({
        contentType: 'application/octet-stream', body: '<img src=x onerror="window.historyXss=true">',
    }));
    await loginAsNormal(page, context, '/html/interaction_history.html?apiMode=mock&projectId=7');
    await page.locator('#history-records').getByRole('button', { name: '详情', exact: true }).click();
    await expect(page.locator('#history-detail')).toBeVisible();
    await page.getByRole('button', { name: '预览 请求 wire', exact: true }).click();
    await expect(page.locator('#history-preview')).toContainText('<img src=x');
    await expect(page.locator('#history-preview img')).toHaveCount(0);
    expect(await page.evaluate(() => window.historyXss)).toBeUndefined();
    await page.getByRole('button', { name: '关闭详情' }).click();
    await expect(page.locator('#history-detail')).not.toBeVisible();
});
