"""Run after the backend build with kit_interaction_tool and zstandard importable.

Every writable artifact is placed in an isolated /tmp directory. The repository
configuration database is opened read-only and copied using SQLite backup.
"""
import hashlib
import http.client
import http.cookiejar
import json
import os
from pathlib import Path
import runpy
import shutil
import signal
import socket
import sqlite3
import subprocess
import tempfile
import time
import unittest
import urllib.error
import urllib.request

from kit_interaction_tool.archive import process

ROOT = Path(__file__).resolve().parents[2]


def free_port():
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        return listener.getsockname()[1]


class HistoryArchiveIntegration(unittest.TestCase):
    # 思路：使用真实应用装配与 HTTP runtime 捕获，再由独立 Python decoder 读取导出。
    # 示例：二进制 GET body -> 原始 wire -> pause/drain -> tar.zst -> validate/extract/preview。
    # 另外检查 artifact 下载在源会话删除后仍有效，SIGTERM 能有序退出且不修改原配置库。
    def test_runtime_capture_export_and_offline_tool(self):
        directory = Path(tempfile.mkdtemp(prefix='kit-history-archive-integration-'))
        application = None
        success = False
        self.addCleanup(lambda: shutil.rmtree(directory) if success else print(f'Failure evidence retained: {directory}'))
        try:
            with sqlite3.connect(f'file:{ROOT / "kit.sqlite"}?mode=ro', uri=True) as source:
                with sqlite3.connect(directory / 'kit.sqlite') as target:
                    source.backup(target)
            http_port, protocol_port = free_port(), free_port()
            password = 'history-ab-isolated-test'
            hash_password = runpy.run_path(str(ROOT / 'tools/password_hash.py'))['hash_password']
            with sqlite3.connect(directory / 'kit.sqlite') as database:
                database.execute('UPDATE users SET password_hash=? WHERE note_name=? AND role=2', (hash_password(password), 'admin'))
                database.execute('UPDATE projects SET runtime_state=0')
                database.execute('UPDATE projects SET listen_port=? WHERE id=2', (protocol_port,))
                database.execute('UPDATE protocols SET req_body_status=0,resp_body_status=0,resp_body_type=0')
            config = directory / 'config.json'
            config.write_text(json.dumps({'system': {'http': {'host': '127.0.0.1', 'port': http_port, 'io_threads': 2, 'static_root_path': str(ROOT / 'web')}}}))
            environment = dict(os.environ, KIT_CONFIG_FILE=str(config), KIT_CONFIG_DB_PATH=str(directory / 'kit.sqlite'), KIT_HISTORY_DB_PATH=str(directory / 'history/history.sqlite'))
            for setting in ['KIT_HTTP_HOST', 'KIT_HTTP_PORT', 'KIT_HTTP_STATIC_ROOT_PATH', 'KIT_DB_PATH', 'KIT_HISTORY_OBJECT_ROOT', 'KIT_HISTORY_EXPORT_ROOT', 'KIT_HISTORY_TEMP_ROOT']:
                environment.pop(setting, None)
            log = (directory / 'backend.log').open('wb')
            self.addCleanup(log.close)
            application = subprocess.Popen([str(ROOT / 'bin/kit_protocol_test_platform')], cwd=directory, env=environment, stdout=log, stderr=log)
            opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))

            def request(path, data=None, method=None, binary=False):
                body = None if data is None else json.dumps(data).encode()
                message = urllib.request.Request(f'http://127.0.0.1:{http_port}{path}', body, {'Content-Type': 'application/json'}, method=method)
                with opener.open(message, timeout=10) as response:
                    result = response.read()
                    if binary:
                        return result
                    result = json.loads(result)
                    if path.startswith('/health/'):
                        return result
                    if result['code']:
                        raise AssertionError(f'API {path} code={result["code"]}')
                    return result['data']

            deadline = time.monotonic() + 15
            while True:
                self.assertIsNone(application.poll(), 'application exited before readiness')
                try:
                    readiness = request('/health/ready')
                    break
                except (urllib.error.URLError, ConnectionError):
                    if time.monotonic() > deadline:
                        raise
                    time.sleep(0.05)
            self.assertFalse(readiness['degraded'])
            request('/auth/login', {'note': 'admin', 'login_type': 'admin', 'password': password})
            request('/projects/2/runtime_state?operation=1', method='POST')
            payload = b'AB\x00\xff-history-body'
            client = http.client.HTTPConnection('127.0.0.1', protocol_port, timeout=10)
            client.request('GET', '/api/test4', body=payload, headers={'Content-Type': 'application/octet-stream'})
            reply = client.getresponse()
            self.assertEqual(reply.status, 200)
            reply.read()
            client.close()
            sessions = request('/api/projects/2/interaction-sessions')['sessions']
            self.assertTrue(sessions)
            session_id = sessions[0]['session_id']
            paused = request(f'/api/interaction-sessions/{session_id}/pause', {})
            self.assertEqual(paused['state'], 'paused')
            page = request(f'/api/interaction-sessions/{session_id}/records')
            self.assertEqual(len(page['records']), 1)
            record = page['records'][0]
            self.assertEqual(record['result'], 'matched')
            record_id = record['record_id']
            wire = request(f'/api/interaction-history/records/{record_id}/request', binary=True)
            self.assertTrue(wire.endswith(payload))
            detail = request(f'/api/interaction-sessions/{session_id}/records/{record_id}')
            refs = [ref for ref in detail['payload_refs'] if ref['side'] == 'request' and ref['ref_kind'] == 'whole_body']
            self.assertEqual(len(refs), 1)
            self.assertEqual(request(refs[0]['content_url'], binary=True), payload)
            job = request(f'/api/interaction-sessions/{session_id}/exports', {'selection': {'mode': 'record_ids', 'record_ids': [record_id]}})
            deadline = time.monotonic() + 20
            while job['state'] in ('pending', 'running'):
                self.assertLess(time.monotonic(), deadline, 'export did not complete')
                time.sleep(0.05)
                job = request(f'/api/interaction-export-jobs/{job["job_id"]}')
            self.assertEqual(job['state'], 'completed', job['error_message'])
            artifact = request(job['download_url'], binary=True)
            archive = directory / f'kit-history-{job["job_id"]}.tar.zst'
            archive.write_bytes(artifact)
            manifest = process(archive)
            self.assertEqual(manifest['selection']['record_count'], 1)
            self.assertEqual(manifest['session']['state'], 'paused')
            process(archive, directory / 'extracted')
            process(archive, directory / 'preview', preview=True)
            self.assertTrue((directory / 'preview/content/index.html').is_file())
            metrics = request('/api/admin/interaction-history/metrics')
            self.assertEqual(metrics['capture']['persisted_total'], 1)
            self.assertEqual(metrics['capture']['queue_bytes'], 0)
            request(f'/api/interaction-sessions/{session_id}/seal', {})
            request(f'/api/interaction-sessions/{session_id}', method='DELETE')
            self.assertEqual(hashlib.sha256(request(job['download_url'], binary=True)).digest(), hashlib.sha256(artifact).digest())
            application.send_signal(signal.SIGTERM)
            self.assertEqual(application.wait(timeout=15), 0)
            success = True
        finally:
            if application and application.poll() is None:
                application.terminate()
                try:
                    application.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    application.kill()
                    application.wait(timeout=5)


if __name__ == '__main__':
    unittest.main(verbosity=2)
