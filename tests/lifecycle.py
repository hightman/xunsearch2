#!/usr/bin/env python3
"""Project identity and publication/candidate fault-window checks."""
import concurrent.futures
from contextlib import closing
import fcntl
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import tempfile
import time
import unittest
from integration import Service, FIELDS, BINARY


class Lifecycle(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-life-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.service = Service(self.root, '--workers', '2', '--import-idle-ms', '0',
                               '--archive-documents', '0', '--archive-bytes', '0')
        self.addCleanup(lambda: self.service.stop())
        self.base = '/api/v1/projects/demo'
        self.project = self.root / 'projects/demo'
        self.create()
        self.service.request('PUT', '/api/v1/projects/healthy', {'fields': FIELDS}, 201)

    def create(self): self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
    def status(self): return self.service.request('GET', self.base + '/status')
    def eventually(self, call, predicate, timeout=20):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            value = call()
            if predicate(value): return value
            time.sleep(.03)
        self.fail('Condition did not settle: ' + str(value))
    def wait(self):
        return self.eventually(self.status, lambda s: not s['error'] and s['mode'] == 'normal' and s['accepted'] == s['applied'])
    def put(self, id, title): return self.service.request('PUT', self.base + '/documents/' + id, {'title': title}, 202)
    def native(self, verb, library='db'):
        return json.loads(subprocess.check_output([str(Path(BINARY).parent / 'index_fixture'), verb, str(self.project / library)]))
    def identity(self, path=None):
        with closing(sqlite3.connect('file:' + str((path or self.project) / 'metadata.sqlite3') + '?mode=ro', uri=True)) as db:
            return db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
    def actor(self, kind=None):
        def current():
            return self.service.request('GET', self.base + '/diagnostics')['active_importers']['items']
        items = self.eventually(current, lambda items: any(kind is None or x['kind'] == kind for x in items))
        return next(x['pid'] for x in items if kind is None or x['kind'] == kind)
    def signal(self, pid, value):
        try: os.kill(pid, value)
        except ProcessLookupError: pass
    def stopped(self, pid):
        result = subprocess.run(['ps', '-p', str(pid), '-o', 'stat='], capture_output=True, text=True)
        return result.returncode != 0 or not result.stdout.strip() or result.stdout.strip().startswith('Z')
    def assert_new_project(self, old_identity):
        self.assertNotEqual(self.identity(), old_identity)
        self.put('fresh', 'fresh-only'); self.wait()
        result = self.service.request('POST', self.base + '/search', {'limit': 100})
        self.assertEqual([x['fields']['id'] for x in result['hits']], ['fresh'])
        self.service.request('GET', self.base + '/documents/old', expected=404)
        self.assertFalse(self.status()['error'])

    def test_removed_dictionary_templates_are_reclaimed_without_more_project_queries(self):
        word = '星际蓝鲸号'
        self.service.request('PUT', self.base + '/dictionary', {'text': word + ' 1000000 nz\n'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        for _ in range(16):
            self.service.request('POST', self.base + '/tokenize', {'text': word})
        counts = lambda: [w['dictionary_templates'] for w in self.service.request('GET', '/status')['workers']]
        self.eventually(counts, lambda values: bool(values) and sum(values) > 0)
        self.project.rename(self.root / 'removed-dictionary')
        # Only service status is requested: maintenance must reclaim an idle
        # project's template without another query using that dictionary.
        self.eventually(counts, lambda values: len(values) == 2 and sum(values) == 0)
        self.assertFalse(self.project.exists())

    def test_captured_import_cannot_write_to_immediate_same_name_replacement(self):
        old = self.identity()
        with (self.project / 'publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_SH)
            self.put('old', 'must-not-enter-replacement')
            self.eventually(lambda: self.native('locked'), lambda s: s['locked'])
            pid = self.actor('index'); self.signal(pid, signal.SIGSTOP)
            self.addCleanup(lambda: self.signal(pid, signal.SIGCONT))
            moved = self.root / 'moved-demo'; self.project.rename(moved)
            self.create()
            self.eventually(lambda: self.stopped(pid), bool, timeout=5)
            self.assert_new_project(old)
            self.signal(pid, signal.SIGCONT)
        self.eventually(lambda: self.stopped(pid), bool)
        self.assert_new_project(old)
        self.assertFalse((self.project / 'db_re').exists())

    def publication_replacement(self, mode):
        self.put('old', 'old-view'); self.wait()
        old = self.identity()
        if mode == 'rebuild':
            self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
            self.put('building', 'unpublished-view')
            self.eventually(self.status, lambda s: s['mode'] == 'rebuilding' and s['accepted'] == s['applied'])
        else:
            archive_lock = (self.project / 'db.import.lock').open('r+b')
            self.addCleanup(archive_lock.close)
            fcntl.flock(archive_lock, fcntl.LOCK_EX)
            self.service.stop()
            self.service = Service(self.root, '--import-idle-ms', '0', '--archive-documents', '1', '--archive-bytes', '0')
        with (self.project / 'publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_SH)
            if mode == 'archive': fcntl.flock(archive_lock, fcntl.LOCK_UN)
            if mode == 'rebuild': self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
            self.eventually(self.status, lambda s: s['mode'] == 'publishing')
            pid = self.actor('archive' if mode == 'archive' else 'index')
            self.signal(pid, signal.SIGSTOP)
            self.addCleanup(lambda: self.signal(pid, signal.SIGCONT))
            moved = self.root / ('moved-' + mode); self.project.rename(moved)
            self.create()
            self.eventually(lambda: self.stopped(pid), bool, timeout=5)
            self.assert_new_project(old)
            self.signal(pid, signal.SIGCONT)
        self.eventually(lambda: self.stopped(pid), bool)
        self.assert_new_project(old)
        # The old persistent plan must not complete its renames in the moved unit.
        self.assertTrue((moved / 'db').is_dir())
        self.assertFalse((self.project / 'db_re').exists())

    def test_archive_publication_cannot_enter_replacement(self): self.publication_replacement('archive')
    def test_rebuild_publication_cannot_enter_replacement(self): self.publication_replacement('rebuild')

    def test_large_import_removal_does_not_recreate_project_or_block_healthy(self):
        with (self.project / 'publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_SH)
            docs = [{'id': str(i), 'title': '南京长江大桥' * 50} for i in range(400)]
            self.service.request('POST', self.base + '/documents', docs, 202)
            self.eventually(lambda: self.native('locked'), lambda s: s['locked'])
            pid = self.actor('index')
            self.project.rename(self.root / 'removed')
        self.eventually(lambda: self.stopped(pid), bool)
        self.service.request('GET', self.base, expected=404)
        self.assertFalse(self.project.exists())
        healthy = '/api/v1/projects/healthy'
        self.service.request('POST', healthy + '/documents', {'id': 'survivor', 'title': 'healthy'}, 202)
        self.eventually(lambda: self.service.request('GET', healthy + '/status'), lambda s: s['accepted'] == s['applied'])
        self.assertEqual(self.service.request('GET', healthy + '/documents/survivor')['id'], 'survivor')

    def test_candidate_full_reset_preserves_meta_and_prevents_old_candidates(self):
        word = '星际蓝鲸号'
        self.service.request('PUT', self.base + '/dictionary', {'text': word + ' 1000000 nz\n'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.service.request('PUT', self.base + '/synonyms/phone', {'synonyms': ['mobile']}, 202)
        self.put('old', 'obsoleteuniquetoken'); self.wait()
        state = lambda: self.service.request('GET', self.base + '/candidates/status')
        self.eventually(state, lambda s: s['ready'] and s['job'] is None)
        with (self.project / 'publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_SH)
            self.service.request('POST', self.base + '/candidates/refresh', {'kind': 'full'}, 202)
            pid = self.actor('candidate_full'); self.signal(pid, signal.SIGSTOP)
            self.addCleanup(lambda: self.signal(pid, signal.SIGCONT))
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                future = pool.submit(self.service.request, 'POST', self.base + '/rebuild', {'action': 'reset'})
                time.sleep(.1)
                fcntl.flock(gate, fcntl.LOCK_UN)
                self.assertEqual(future.result(timeout=10)['result'], 'reset')
        self.eventually(lambda: self.stopped(pid), bool)
        self.put('fresh', 'freshuniquetoken'); self.wait()
        self.service.request('POST', self.base + '/candidates/refresh', {'kind': 'full'}, 202)
        self.eventually(state, lambda s: s['ready'] and s['job'] is None and not s['full_pending'] and not s['incremental_pending'])
        entries = self.native('candidates', 'log')
        self.assertNotIn('obsoleteuniquetoken', entries)
        self.assertEqual(entries['freshuniquetoken']['business_count'], 1)
        self.assertEqual(self.service.request('GET', self.base + '/dictionary/active')['text'], word + ' 1000000 nz\n')
        self.assertEqual(self.service.request('GET', self.base + '/synonyms/phone')['synonyms'], ['mobile'])
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])


if __name__ == '__main__': unittest.main(verbosity=2)
