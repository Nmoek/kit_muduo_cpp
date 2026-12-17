(function initHistoryNotifications(global) {
    const KitProxy = global.KitProxy;
    let timer = null;
    let running = false;
    let busy = false;
    let lastEventId = 0;
    let panel = null;
    const events = [];
    const labels = {
        session_paused: '录制已暂停', session_resumed: '录制已恢复', session_sealed: '会话已封存',
        session_eviction_started: '历史开始环形覆盖', session_quota_warning: '录制配额接近上限',
        session_evicted: '封存会话已淘汰', export_completed: '归档已生成', export_failed: '归档失败',
        history_degraded: '历史存储降级',
    };

    /** 使用文本节点展示服务端事件；游标只推进到本页返回的 last_event_id。 */
    function render(summary) {
        if (!panel) return;
        const sessions = summary.sessions || [];
        const title = panel.querySelector('summary');
        title.textContent = `历史通知 · ${sessions.filter(item => item.state === 'recording').length} 个录制中`;
        const content = panel.querySelector('[data-history-notices]');
        content.replaceChildren();
        if (summary.capacity?.degraded) {
            const warning = document.createElement('p');
            warning.textContent = '历史存储已降级，请暂停录制并联系管理员。';
            warning.setAttribute('role', 'alert');
            content.appendChild(warning);
        }
        sessions.forEach(item => {
            const link = document.createElement('a');
            const url = new URL(KitProxy.auth.buildPageUrl('interaction_history.html'), global.location.href);
            url.searchParams.set('projectId', item.project_id);
            url.searchParams.set('sessionId', item.session_id);
            link.href = url.pathname + url.search;
            link.textContent = `${item.project_name || `服务 ${item.project_id}`} · ${item.state}${item.draining ? '（正在排空）' : ''}${item.has_open_gap ? ' · 有未闭合空洞' : ''}`;
            content.appendChild(link);
        });
        events.forEach(item => {
            const line = document.createElement('p');
            line.textContent = `${labels[item.kind] || item.kind}${item.operator_name ? ` · ${item.operator_name}` : ''} · ${new Date(item.at_ms).toLocaleString()}`;
            content.appendChild(line);
        });
        if (!content.childElementCount) content.textContent = '暂无录制会话或新通知';
        document.dispatchEvent(new global.CustomEvent('history-summary', { detail: summary }));
    }

    async function poll() {
        if (!running || busy || document.hidden) return;
        busy = true;
        try {
            const summary = await KitProxy.api.history.query('/api/notifications/summary', { after_event_id: lastEventId });
            if (!running) return;
            events.unshift(...(summary.events || []).slice().reverse());
            events.splice(20);
            lastEventId = summary.last_event_id || lastEventId;
            render(summary);
        } catch (error) {
            if (panel) panel.querySelector('summary').textContent = '历史通知暂不可用';
        } finally {
            busy = false;
            if (running) timer = global.setTimeout(poll, 7500);
        }
    }

    function stop() {
        running = false;
        global.clearTimeout(timer);
        timer = null;
    }

    /** 当前用户确认后开始轮询；隐藏页面暂停，恢复可见时立即同步。 */
    function start() {
        if (running || !KitProxy.api.history) return;
        const host = document.querySelector('.header-action-bar') || document.querySelector('.service-manager-header');
        if (!host) return;
        if (!panel) {
            panel = document.createElement('details');
            panel.className = 'history-notification-panel';
            const title = document.createElement('summary');
            title.textContent = '历史通知';
            const content = document.createElement('div');
            content.dataset.historyNotices = '';
            panel.append(title, content);
            host.prepend(panel);
        }
        running = true;
        poll();
    }
    document.addEventListener('visibilitychange', () => {
        global.clearTimeout(timer);
        if (!document.hidden && running && !busy) poll();
    });
    global.addEventListener('pagehide', stop);
    global.addEventListener('pageshow', () => { if (KitProxy.auth?.getCurrentUser()) start(); });
    KitProxy.historyNotifications = { start, stop, poll };
})(typeof window !== 'undefined' ? window : globalThis);
