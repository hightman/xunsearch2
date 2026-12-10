#!/usr/bin/env python3
"""Release selection and publication are validated without external writes."""
import importlib.util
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
            with mock.patch.object(release, 'ROOT', repo), mock.patch.dict(os.environ,
                    {'PATH': str(binary) + os.pathsep + os.environ['PATH'], 'XS2_TEST_GH_LOG': str(log)}):
                release.publish('0.1.2', '0.1.3', 'v0.1.2', [asset, checksums], notes)
            self.assertEqual(git('show', 'v0.1.2:VERSION'), '0.1.2')
            self.assertEqual(git('cat-file', '-t', 'v0.1.2'), 'tag')
            self.assertEqual((repo / 'VERSION').read_text(), '0.1.3\n')
            self.assertEqual(git('rev-parse', 'HEAD'), git('rev-parse', 'refs/heads/main', cwd=remote))
            self.assertEqual(git('status', '--porcelain'), '')
            self.assertIn('--verify-tag', log.read_text())


if __name__ == '__main__':
    unittest.main()
