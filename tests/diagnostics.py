#!/usr/bin/env python3
"""Operational diagnostics under normal load, saturation and process failure."""
import base64
import concurrent.futures
import fcntl
import json
from pathlib import Path
import os
import signal
import sys
import tempfile
import time
import unittest

# integration consumes the binary argument and leaves unittest selectors intact.
from integration import Service, FIELDS


class Diagnostics(unittest.TestCase):
    def start(self, *options, auth=None):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-diag-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.service = Service(self.root, '--workers', '1', '--query-threads', '1',
                               '--import-idle-ms', '0', '--archive-documents', '0',
                               '--archive-bytes', '0', *options, auth=auth)
        self.addCleanup(lambda: self.service.stop())
        self.base = '/api/v1/projects/demo'

    def eventually(self, call, predicate, timeout=15):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            value = call()
            if predicate(value): return value
            time.sleep(.04)
        self.fail('Did not settle: ' + str(value))

    def create(self):
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)

    def diag(self): return self.service.request('GET', self.base + '/diagnostics')
    def status(self): return self.service.request('GET', '/status')
    def wait(self):
        return self.eventually(self.diag, lambda d: not d['status']['error'] and
                               d['status']['accepted'] == d['status']['applied'])

    def test_capacity_timings_and_reset_lifetimes(self):
        self.start(); self.create()
        before = self.eventually(self.status, lambda s: len(s['workers']) == 1 and s['coordinator'])
        documents = [{'id': str(i), 'title': 'private-query-marker alpha', 'price': i} for i in range(25)]
        self.service.request('POST', self.base + '/documents', documents, 202)
        d = self.wait()
        self.assertTrue(d['index']['available']); self.assertEqual(d['index']['documents'], 25)
        self.assertGreater(d['index']['bytes'], 0); self.assertTrue(d['index']['bytes_complete'])
        self.assertTrue(d['filesystem']['available'])
        processing = d['processing']['index']
        self.assertEqual(processing['operations'], 1)
        self.assertEqual(processing['document_operations'], 25)
        self.assertGreaterEqual(processing['last_batch']['elapsed_ms'], 0)
        self.service.request('POST', self.base + '/search', {'query': 'private-query-marker alpha', 'limit': 0})
        self.service.request('GET', '/not-found', expected=400)
        after = self.eventually(self.status, lambda s: s['workers'][0]['query_pool']['completed'] >= 2)
        self.assertEqual(before['session'], after['session'])
        self.assertGreater(after['http']['received'], before['http']['received'])
        self.assertGreaterEqual(after['http']['responses_4xx'], 1)
        for stage in ['http_ipc', 'coordinator_http', 'metadata_open', 'metadata_close', 'transaction_begin', 'transaction_commit']:
            value = after['write_stages_ms'][stage]
            self.assertGreaterEqual(value['count'], 1, stage)
            self.assertEqual(sum(bucket['count'] for bucket in value['histogram']), value['count'])
        self.assertNotIn('private-query-marker', json.dumps(after))
        pool = after['workers'][0]['query_pool']
        self.assertEqual(len(pool['execution_ms']['histogram']), 15)
        self.assertIsNone(pool['execution_ms']['histogram'][-1]['upper_ms'])
        self.assertGreaterEqual(pool['execution_ms']['count'], 2)
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        d = self.wait()
        self.assertEqual(d['index']['documents'], 0)
        self.assertEqual(d['processing']['index']['document_operations'], 25)
        self.service.request('DELETE', self.base)
        self.create()
        self.assertEqual(self.wait()['processing']['index']['operations'], 0)

    def test_service_probe_bypasses_full_query_pool_and_counts_timeouts(self):
        self.start('--queue-capacity', '1', '--query-timeout-ms', '1000'); self.create()
        self.eventually(self.status, lambda s: bool(s['workers']))
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            with (self.root / 'projects/demo/publish.lock').open('r+b') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                a = pool.submit(self.service.request, 'POST', self.base + '/search', {}, 504)
                time.sleep(.1)
                b = pool.submit(self.service.request, 'POST', self.base + '/search', {}, 504)
                time.sleep(.1)
                self.service.request('POST', self.base + '/search', {}, 503)
                began = time.monotonic(); state = self.status()
                self.assertLess(time.monotonic() - began, .5)
                self.assertEqual(len(state['workers']), 1)
                a.result(timeout=5); b.result(timeout=5)
        state = self.eventually(self.status, lambda s: s['http']['timeouts'] >= 2)
        self.assertEqual(state['process_events']['worker_restarts'], 0)
        self.assertEqual(state['process_events']['worker_retirements'], 0)

    def test_native_failure_retains_queue_and_failure_after_retry(self):
        self.start(); self.create(); self.wait()
        marker = self.root / 'projects/demo/db/iamglass'
        original = marker.read_bytes(); marker.write_bytes(b'broken database\n')
        self.service.request('POST', self.base + '/documents', {'id': 'one', 'title': 'alpha'}, 202)
        d = self.eventually(self.diag, lambda d: bool(d['status']['error']))
        self.assertFalse(d['index']['available']); self.assertIn('error', d['index'])
        self.assertEqual(d['processing']['index']['failures'], 1)
        self.assertTrue(d['processing']['index']['last_failure']['message'])
        self.assertEqual(d['processing']['index']['operations'], 0)
        marker.write_bytes(original)
        self.service.request('POST', self.base + '/retry', {}, 202)
        d = self.wait()
        self.assertEqual(d['index']['documents'], 1)
        self.assertEqual(d['processing']['index']['operations'], 1)
        self.assertEqual(d['processing']['index']['failures'], 1)
        self.assertIsNotNone(d['processing']['index']['last_failure'])

    def test_worker_and_coordinator_replacement_keep_service_counters(self):
        self.start(); self.create()
        before = self.eventually(self.status, lambda s: bool(s['workers']) and s['coordinator'])
        registry = json.loads((self.root / 'processes.json').read_text())
        self.service.expected_worker_exits += 1
        os.kill(registry['workers'][0], signal.SIGKILL)
        state = self.eventually(self.status, lambda s: bool(s['workers']) and
                                s['workers'][0]['pid'] != before['workers'][0]['pid'])
        self.assertEqual(state['process_events']['worker_restarts'], 1)
        self.service.expected_coordinator_exits += 1
        os.kill(before['coordinator']['pid'], signal.SIGKILL)
        state = self.eventually(self.status, lambda s: s['coordinator'] and
                                s['coordinator']['pid'] != before['coordinator']['pid'])
        self.assertEqual(state['process_events']['coordinator_restarts'], 1)
        self.assertEqual(state['session'], before['session'])
        self.assertGreater(state['http']['received'], before['http']['received'])
        self.service.request('POST', self.base + '/documents', {'id': 'after', 'title': 'alpha'}, 202)
        self.assertEqual(self.wait()['index']['documents'], 1)

    def test_ipc_timeout_is_logged_without_payload_and_control_pool_recovers(self):
        self.start(); self.create(); self.wait()
        pid = json.loads((self.root / 'processes.json').read_text())['coordinator']
        os.kill(pid, signal.SIGSTOP)
        try:
            result = self.service.request('POST', self.base + '/documents',
                                          {'id': 'unknown', 'title': 'private-ipc-payload-marker'}, 503)
            self.assertEqual(result['error']['code'], 'coordinator_unavailable')
            log = (self.root / 'server.log').read_text()
            self.assertIn('coordinator IPC [', log)
            self.assertIn('IPC deadline expired', log)
            self.assertNotIn('private-ipc-payload-marker', log)
        finally:
            os.kill(pid, signal.SIGCONT)
        # The timed-out write may have been accepted. Never replay it here.
        self.service.request('POST', self.base + '/documents', {'id': 'probe', 'title': 'healthy'}, 202)
        state = self.wait()
        self.assertIn(state['index']['documents'], (1, 2))
        self.assertEqual(self.service.request('GET', self.base + '/documents/probe')['id'], 'probe')

    def test_native_replay_after_lost_ack_does_not_double_count(self):
        import shutil
        import sqlite3
        from contextlib import closing
        self.start(); self.create(); self.wait()
        project = self.root / 'projects/demo'; saved = self.root / 'unacknowledged.sqlite3'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.service.request('POST', self.base + '/documents', {'id': 'one', 'title': 'alpha'}, 202)
            self.service.request('DELETE', self.base + '/documents/one', expected=202)
            with closing(sqlite3.connect(f'file:{project / "metadata.sqlite3"}?mode=ro', uri=True)) as source, closing(sqlite3.connect(saved)) as target:
                source.backup(target)
        self.assertEqual(self.wait()['processing']['index']['operations'], 2)
        self.service.stop()
        shutil.copyfile(saved, project / 'metadata.sqlite3')
        for suffix in ['-wal', '-shm']: (project / ('metadata.sqlite3' + suffix)).unlink(missing_ok=True)
        self.service = Service(self.root, '--import-idle-ms', '0', '--archive-documents', '0', '--archive-bytes', '0')
        d = self.wait()
        self.assertEqual(d['index']['documents'], 0)
        self.assertEqual(d['processing']['index']['operations'], 2)
        self.service.request('GET', self.base + '/documents/one', expected=404)

    def test_active_importer_scope_and_signal_failure(self):
        self.start(); self.create(); self.wait()
        other = '/api/v1/projects/other'
        self.service.request('PUT', other, {'fields': FIELDS}, 201)
        with (self.root / 'projects/demo/publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_SH)
            self.service.request('POST', self.base + '/documents', {'id': 'one', 'title': 'alpha'}, 202)
            d = self.eventually(self.diag, lambda d: bool(d['active_importers']['items']))
            actor = d['active_importers']['items'][0]
            self.assertEqual(actor['kind'], 'index')
            other_diag = self.service.request('GET', other + '/diagnostics')
            self.assertNotIn(actor['pid'], [x['pid'] for x in other_diag['active_importers']['items']])
            os.kill(actor['pid'], signal.SIGKILL)
            d = self.eventually(self.diag, lambda d: bool(d['status']['error']))
            failure = d['processing']['index']['last_failure']
            self.assertEqual(failure['kind'], 'process_exit')
            self.assertIn('signal', failure['message'])
            self.assertEqual(d['processing']['index']['operations'], 0)
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.assertEqual(self.wait()['processing']['index']['operations'], 1)

    def test_global_and_project_authorization(self):
        self.start(auth=('admin', 'root-secret'))
        headers = lambda user, password: {'Authorization': 'Basic ' + base64.b64encode(
            (user + ':' + password).encode()).decode()}
        admin = headers('admin', 'root-secret'); project = headers('demo', 'project-secret')
        self.service.request('PUT', self.base, {'fields': FIELDS, 'password': 'project-secret'}, 201, admin)
        for bad in [None, project]: self.service.request('GET', '/status', expected=401, headers=bad)
        self.service.request('GET', '/status', headers=admin)
        self.service.request('GET', self.base + '/diagnostics', expected=401)
        self.service.request('GET', self.base + '/diagnostics', headers=project)
        self.service.request('GET', self.base + '/diagnostics', headers=admin)


if __name__ == '__main__': unittest.main(verbosity=2)
