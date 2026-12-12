#!/usr/bin/env python3
"""Release selection and publication are validated without external writes."""
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import version
import release


class Versions(unittest.TestCase):
    def test_selection_and_development(self):
        self.assertEqual(version.select('0.1.1'), '0.1.2')
        self.assertEqual(version.select('0.1.1', '0.2.0'), '0.2.0')
        self.assertEqual(version.development('0.1.2'), '0.1.3')

    def test_bad_versions_are_rejected(self):
        for requested in ['0.1.3', '0.1.0', '0.1.1', '01.2.0', 'v0.2.0', '0.2']:
            with self.subTest(requested=requested), self.assertRaises(ValueError):
                version.select('0.1.1', requested)
        with self.assertRaises(ValueError):version.select('0.1.2')

    def test_source_extraction_handles_canonical_tmp_and_rejects_escape(self):
        import io
        import tarfile
        def archive(name):
            output = io.BytesIO()
            with tarfile.open(fileobj=output, mode='w') as tar:
                member = tarfile.TarInfo(name); member.size = 2
                tar.addfile(member, io.BytesIO(b'ok'))
            return output.getvalue()
        with tempfile.TemporaryDirectory(dir='/tmp') as temp:
            work = Path(temp)
            release.extract_source(archive('.clang-format'), work)
            self.assertEqual((work / '.clang-format').read_text(), 'ok')
            for name in ['../escape', '/escape']:
                with self.subTest(name=name), self.assertRaises(ValueError):
                    release.extract_source(archive(name), work)

    template = ('ARG XUNSEARCH2_VERSION=latest\nARG XUNSEARCH2_SHA256=\n'
                'ARG SCWS2_VERSION=0.1.4\nARG SCWS2_SHA256=old\n'
                'ARG XAPIAN_VERSION=2.1.0\nARG XAPIAN_SHA256=old\n')

    def dockerfile(self, digest='a' * 64, scws='0.2.0', xapian='2.2.0'):
        def response(repo, version):
            return io.BytesIO(json.dumps({'tag_name': 'v' + version, 'assets': [
                {'name': f'{repo}-{version}.tar.gz', 'digest': 'sha256:' + digest}]}).encode())
        with mock.patch.object(release, 'urlopen', side_effect=[
                response('scws2', scws), response('xapian-scws2', xapian)]):
            return release.release_dockerfile(self.template)

    def test_only_newer_dependencies_change(self):
        self.assertEqual(self.dockerfile(scws='0.1.4', xapian='2.0.9'), self.template)
        self.assertEqual(self.dockerfile(scws='0.1.10', xapian='2.1.0'),
                         self.template.replace('0.1.4', '0.1.10').replace('SCWS2_SHA256=old', 'SCWS2_SHA256=' + 'a' * 64))

    def test_dependency_pins_require_digest(self):
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            self.dockerfile('bad')

    def test_publication_tags_even_commit_and_advances_main(self):
        with tempfile.TemporaryDirectory(prefix='xs2-publish-', dir='/tmp') as temp:
            root = Path(temp); repo = root / 'repo'; repo.mkdir()
            remote = root / 'remote.git'
            def git(*args, cwd=repo):
                return subprocess.check_output(['git', *map(str, args)], cwd=cwd, stderr=subprocess.STDOUT, text=True).strip()
            git('init', '-q', '-b', 'main')
            git('config', 'user.name', 'Release test'); git('config', 'user.email', 'release@example.invalid')
            git('config', 'commit.gpgsign', 'false'); git('config', 'tag.gpgSign', 'false')
            (repo / 'VERSION').write_text('0.1.1\n')
            git('add', 'VERSION'); git('commit', '-qm', 'Development')
            git('init', '--bare', '-q', remote)
            git('remote', 'add', 'origin', remote)
            # Git commits/tag/push are real but use a temporary local remote.
            # Only GitHub transport is replaced by a local argument-recording stub.
            binary = root / 'bin'; binary.mkdir(); log = root / 'gh-arguments'
            gh = binary / 'gh'
            gh.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$XS2_TEST_GH_LOG"\n')
            gh.chmod(0o755)
            asset = root / 'xunsearch2-0.1.2.tar.gz'; asset.write_bytes(b'fixture')
            checksums = root / 'SHA256SUMS'; checksums.write_text('fixture')
            notes = root / 'RELEASE.md'; notes.write_text('fixture')
            dockerfile = self.dockerfile()
            with mock.patch.object(release, 'ROOT', repo), mock.patch.dict(os.environ,
                    {'PATH': str(binary) + os.pathsep + os.environ['PATH'], 'XS2_TEST_GH_LOG': str(log)}):
                release.publish('0.1.2', '0.1.3', 'v0.1.2', [asset, checksums], notes, dockerfile)
            self.assertEqual(git('show', 'v0.1.2:VERSION'), '0.1.2')
            self.assertEqual(git('show', 'v0.1.2:Dockerfile'), dockerfile.strip())
            self.assertEqual((repo / 'Dockerfile').read_text(), dockerfile)
            for key, value in [('XUNSEARCH2', 'latest'), ('SCWS2', '0.2.0'), ('XAPIAN', '2.2.0')]:
                self.assertIn(f'ARG {key}_VERSION={value}\n', dockerfile)
                if key != 'XUNSEARCH2':
                    self.assertIn(f'ARG {key}_SHA256=' + 'a' * 64, dockerfile)
            self.assertEqual(git('cat-file', '-t', 'v0.1.2'), 'tag')
            self.assertEqual((repo / 'VERSION').read_text(), '0.1.3\n')
            self.assertEqual(git('rev-parse', 'HEAD'), git('rev-parse', 'refs/heads/main', cwd=remote))
            self.assertEqual(git('status', '--porcelain'), '')
            self.assertIn('--verify-tag', log.read_text())


if __name__ == '__main__':
    unittest.main()
