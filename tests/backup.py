#!/usr/bin/env python3
"""Offline backup, corruption detection and restored HTTP behavior."""
import fcntl
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sqlite3
import sys
import tempfile
import time
import unittest
from unittest import mock

binary = sys.argv.pop(1)
CHECKER = str(Path(sys.argv.pop(1)).resolve())
sys.argv.insert(1, binary)
import integration as harness
from integration import BINARY, FIELDS, Service

TOOL = Path(__file__).resolve().parents[1] / 'tools/xs-backup.py'


class OfflineBackup(unittest.TestCase):
    base = '/api/v1/projects/demo'
    status = harness.Integration.status
    wait = harness.Integration.wait
    put = harness.Integration.put
    query = harness.Integration.query

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-backup-')
        self.addCleanup(self.temp.cleanup)
        self.parent = Path(self.temp.name)
        self.root = self.parent / 'data'; self.root.mkdir()
        self.archive = self.parent / 'saved'
        self.restored = self.parent / 'restored'
        self.service = Service(self.root, '--import-idle-ms', '0', '--archive-documents', '0', '--archive-bytes', '0')
        self.addCleanup(lambda: self.service.stop())
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.wait()

    def tool(self, command, expected=0, **paths):
        args = [sys.executable, str(TOOL), command, '--xapian-check', CHECKER]
        for key, value in paths.items():args += ['--' + key, str(value)]
        result = subprocess.run(args, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def backup(self):
        self.service.stop()
        self.tool('backup', data=self.root, output=self.archive)
        self.tool('verify', backup=self.archive)

    def test_running_service_and_orphan_importer_locks_are_rejected(self):
        self.assertIn('in use', self.tool('backup', expected=1, data=self.root, output=self.archive))
        self.assertFalse(self.archive.exists())
        self.service.stop()
        for path in [self.root / 'coordinator.lock', self.root / 'projects/demo/db.import.lock', self.root / 'projects/demo/publish.lock']:
            with path.open('a+b') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                self.assertIn('in use', self.tool('backup', expected=1, data=self.root, output=self.archive))
                self.assertFalse(self.archive.exists())
        self.tool('backup', data=self.root, output=self.archive)

    def test_restores_archived_data_queued_documents_metadata_and_log(self):
        self.service.request('PUT', self.base + '/dictionary', {'text': '星际蓝鲸号 1000000 nz\n'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.put('archived', {'title': '星际蓝鲸号 alpha'}); self.wait()
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['alpha']}}, 202); self.wait()
        self.query('alpha')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            if self.service.request('POST', self.base + '/hot', {})['items']:break
            time.sleep(.05)
        else:self.fail('Search log did not flush')
        self.service.stop()
        self.service = Service(self.root, '--archive-documents', '1', '--archive-bytes', '0')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            if self.status()['archive']['count'] >= 1 and self.status()['mode'] == 'normal':break
            time.sleep(.05)
        else:self.fail('Archive did not complete')
        self.service.stop()
        self.service = Service(self.root, '--import-idle-ms', '60000', '--import-max-wait-ms', '60000', '--archive-documents', '0', '--archive-bytes', '0')
        self.put('queued', {'title': 'beta'})
        self.assertGreater(self.status()['accepted'], self.status()['applied'])
        fields = self.service.request('GET', self.base)['fields']
        self.service.request('PUT', self.base, {'password': 'project-secret'})
        self.backup()
        self.assertTrue((self.archive / 'projects/demo/db_a/iamglass').exists())
        self.assertTrue((self.archive / 'projects/demo/dict.txt').exists())
        self.assertFalse((self.archive / 'server.log').exists())
        self.tool('restore', backup=self.archive, data=self.restored)
        connection = sqlite3.connect(self.restored / 'projects/demo/metadata.sqlite3')
        try:self.assertGreater(connection.execute('SELECT count(*) FROM queue').fetchone()[0], 0)
        finally:connection.close()
        self.service = Service(self.restored, '--import-idle-ms', '0')
        auth = {'Authorization': 'Basic ZGVtbzpwcm9qZWN0LXNlY3JldA=='}
        self.service.request('GET', self.base, expected=401)
        project = self.service.request('GET', self.base, headers=auth)
        self.assertEqual(project['fields'], fields)
        until = time.monotonic() + 15
        while time.monotonic() < until:
            state = self.service.request('GET', self.base + '/status', headers=auth)
            if state['applied'] >= state['accepted']:break
            time.sleep(.05)
        else:self.fail(str(state))
        result = self.service.request('POST', self.base + '/search', {'query': ''}, headers=auth)
        self.assertEqual({h['fields']['id'] for h in result['hits']}, {'archived', 'queued'})
        synonym = self.service.request('POST', self.base + '/search', {'query': 'phone'}, headers=auth)
        self.assertEqual([h['fields']['id'] for h in synonym['hits']], ['archived'])
        self.assertEqual(self.service.request('POST', self.base + '/hot', {}, headers=auth)['items'][0], {'text': 'alpha', 'count': 1})
        self.tool('verify', backup=self.archive)  # starting the restore never modifies the saved copy

    def test_online_rebuild_resumes_from_restored_directory(self):
        self.put('old', {'title': 'old'}); self.wait()
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202); self.wait(mode='rebuilding')
        self.put('new', {'title': 'new'}); self.wait(mode='rebuilding')
        self.backup()
        self.tool('restore', backup=self.archive, data=self.restored)
        self.service = Service(self.restored, '--import-idle-ms', '0')
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['old'])
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202); self.wait(mode='normal')
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['new'])

    def test_source_missing_required_project_files_is_rejected(self):
        self.service.request('PUT', self.base + '/dictionary', {'text': '星际蓝鲸号 1000000 nz\n'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.wait(mode='rebuilding')
        self.service.stop()
        project = self.root / 'projects/demo'
        for path in (project / 'metadata.sqlite3', project / 'db', project / 'db_re',
                     next(project.glob('.dict-*.txt'))):
            with self.subTest(path=path.name):
                moved = self.parent / path.name
                path.rename(moved)
                try:
                    self.assertIn('Missing', self.tool('backup', expected=1, data=self.root, output=self.archive))
                    self.assertFalse(self.archive.exists())
                finally:
                    moved.rename(path)

    def test_tampering_missing_extra_symlink_and_traversal_are_rejected(self):
        self.backup()
        manifest_path = self.archive / 'backup-manifest.json'
        original = manifest_path.read_text()
        metadata = self.archive / 'projects/demo/metadata.sqlite3'
        saved = metadata.read_bytes()
        for change in ('modified', 'missing', 'extra', 'symlink', 'traversal'):
            with self.subTest(change=change):
                if change == 'modified':metadata.write_bytes(saved + b'x')
                elif change == 'missing':metadata.unlink()
                elif change == 'extra':(self.archive / 'extra').write_text('x')
                elif change == 'symlink':(self.archive / 'extra').symlink_to(self.root)
                else:
                    manifest = json.loads(original); manifest['files']['../escape'] = {'size': 0, 'sha256': ''}
                    manifest_path.write_text(json.dumps(manifest))
                self.tool('restore', expected=1, backup=self.archive, data=self.restored)
                self.assertFalse(self.restored.exists())
                if not metadata.exists() or metadata.read_bytes() != saved:metadata.write_bytes(saved)
                extra = self.archive / 'extra'
                if extra.exists() or extra.is_symlink():extra.unlink()
                manifest_path.write_text(original)
        self.tool('verify', backup=self.archive)

    def test_existing_paths_nested_outputs_and_incomplete_startup(self):
        self.service.stop()
        self.tool('backup', expected=1, data=self.root, output=self.root / 'saved')
        self.assertFalse((self.root / 'saved').exists())
        self.tool('backup', data=self.root, output=self.archive)
        self.tool('backup', expected=1, data=self.root, output=self.archive)
        self.tool('restore', expected=1, backup=self.archive, data=self.root)
        self.restored.mkdir()
        self.tool('restore', expected=1, backup=self.archive, data=self.restored)
        (self.root / '.restore-incomplete').write_text('interrupted')
        with self.assertRaisesRegex(AssertionError, 'restore is incomplete'):Service(self.root)
        with self.assertRaisesRegex(AssertionError, 'This is a backup'):Service(self.archive)

    def test_semantic_corruption_is_rejected_even_with_matching_checksums(self):
        self.put('one', {'title': 'alpha'}); self.wait()
        self.backup()
        manifest_path = self.archive / 'backup-manifest.json'
        original = manifest_path.read_text()
        for relative in ('projects/demo/metadata.sqlite3', 'projects/demo/db/postlist.glass'):
            with self.subTest(path=relative):
                path = self.archive / relative
                saved = {path: path.read_bytes()}
                wal = Path(str(path) + '-wal')
                # A valid WAL can repair a damaged main database. Corrupt both
                # inputs so this checks semantic failure rather than recovery.
                if wal.exists():saved[wal] = wal.read_bytes()
                try:
                    manifest = json.loads(original)
                    for target in saved:
                        target.write_bytes(b'invalid database')
                        name = target.relative_to(self.archive).as_posix()
                        manifest['files'][name] = {'size': target.stat().st_size, 'sha256': hashlib.sha256(target.read_bytes()).hexdigest()}
                    manifest_path.write_text(json.dumps(manifest))
                    result = self.tool('verify', expected=1, backup=self.archive)
                    self.assertNotIn('checksum mismatch', result)
                finally:
                    for target, contents in saved.items():target.write_bytes(contents)
                    manifest_path.write_text(original)
        self.tool('verify', backup=self.archive)

    def test_copy_failure_keeps_restore_marker_and_blocks_server(self):
        self.backup()
        spec = importlib.util.spec_from_file_location('xs_backup', TOOL)
        module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
        def interrupted(source, target, contents, **options):
            (target / 'projects').mkdir()
            raise OSError('injected copy failure')
        with mock.patch.object(module, 'copy_inventory', interrupted):
            with self.assertRaisesRegex(OSError, 'injected copy failure'):
                module.restore(self.archive, self.restored, CHECKER)
        self.assertTrue((self.restored / '.restore-incomplete').is_file())
        with self.assertRaisesRegex(AssertionError, 'restore is incomplete'):Service(self.restored)
        self.tool('verify', backup=self.archive)


if __name__ == '__main__':
    unittest.main()
