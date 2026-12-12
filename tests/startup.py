#!/usr/bin/env python3
"""Native configuration, precedence and startup validation."""
import os
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from integration import BINARY, Service


class Startup(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-config-', dir='/tmp')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.config = self.root / 'server.conf'
        self.env = {k: v for k, v in os.environ.items()
                    if k not in ('XS_ADMIN_USER', 'XS_ADMIN_PASSWORD', 'TZ')}

    def run_options(self, *options, expected=0):
        result = subprocess.run([BINARY, *options], capture_output=True, text=True,
                                env=self.env, timeout=10)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return result

    def test_missing_explicit_file_and_help_without_configuration(self):
        absent = self.root / 'missing.conf'
        self.run_options('-c', str(absent), '--check-config', expected=1)
        self.run_options('-c', str(absent), '--help')
        self.run_options('--version')
        self.run_options('-c', str(self.root), '--check-config', expected=1)
        self.config.symlink_to(absent)
        self.run_options('-c', str(self.config), '--check-config', expected=1)
        self.assertFalse((self.root / 'data').exists())

    def test_comments_quotes_relative_paths_and_literal_values(self):
        sentinel = self.root / 'must-not-exist'
        self.config.write_text('\ufeff# comment\r\ndata = "data # with spaces" # trailing\r\n'
                               'log-file = \'log # literal\'\r\n'
                               f"admin-user = test\nadmin-password = '$(touch {sentinel})'\n")
        self.run_options('-c', str(self.config), '--check-config')
        result = self.run_options('-c', str(self.config), '--controller-settings')
        lines = result.stdout.splitlines()
        self.assertEqual(lines[0], str(self.root / 'data # with spaces'))
        self.assertEqual(lines[1], str(self.root / 'log # literal'))
        self.assertEqual(lines[3:], ['60', '60'])
        self.assertFalse(sentinel.exists())
        self.assertFalse((self.root / 'data # with spaces').exists())

    def test_invalid_values_report_file_line_without_echoing_credentials(self):
        cases = ['workers=0', 'workers=+2', 'workers=1.0', 'workers=2\nworkers=3',
                 'unknown=2', 'export HOST=127.0.0.1', 'data="unterminated',
                 'host=localhost', 'log-timezone=bad', 'port=65536', 'start-timeout=0',
                 'data=', 'admin-password="secret" garbage', 'workers=2\x00',
                 'admin-user=', 'admin-password=', 'admin-user="bad:name"']
        for text in cases:
            with self.subTest(text=text):
                self.config.write_text('# header\n' + text + '\n')
                result = self.run_options('-c', str(self.config), '--check-config', expected=1)
                self.assertIn(str(self.config) + ':', result.stderr)
                self.assertNotIn('secret', result.stderr)
        self.config.write_text('admin-user=admin\n')
        self.run_options('-c', str(self.config), '--check-config', expected=1)

    def test_all_sample_options_are_valid(self):
        sample = Path(BINARY).parent / 'etc/xunsearch2.conf'
        lines = []
        for line in sample.read_text().splitlines():
            if line.startswith('# ') and ' = ' in line:
                lines.append(line[2:])
        self.config.write_text('\n'.join(lines) + '\n')
        self.run_options('-c', str(self.config), '--check-config')

    def test_basic_header_limit(self):
        for length, expected in [(3060, 0), (3061, 1)]:
            self.config.write_text('admin-user=admin\nadmin-password=' + 'x' * length)
            self.run_options('-c', str(self.config), '--check-config', expected=expected)

    def test_config_size_limit(self):
        self.config.write_text(('#' * 4095 + '\n') * 15 + '#' * 4096)
        self.run_options('-c', str(self.config), '--check-config')
        self.config.write_text('#' * 4097)
        self.run_options('-c', str(self.config), '--check-config', expected=1)
        self.config.write_text(('# comment\n' * 8000))
        self.run_options('-c', str(self.config), '--check-config', expected=1)

    def test_cli_overrides_config_before_or_after_config_option(self):
        self.config.write_text('data=unused\nport=8381\nworkers=1\nquery-threads=1\n'
                               'control-threads=1\nqueue-capacity=9\n')
        for options in [('--workers', '3', '-c', str(self.config)),
                        ('--config=' + str(self.config), '--workers=3')]:
            with self.subTest(options=options), tempfile.TemporaryDirectory(dir=self.root) as data:
                service = Service(data, *options)
                try:
                    result = service.request('GET', '/status')
                    self.assertEqual(result['limits']['workers'], 3)
                    self.assertEqual(result['limits']['query_threads_per_worker'], 1)
                    self.assertEqual(result['limits']['queue_capacity_per_pool'], 9)
                    self.assertEqual(len(json.loads((Path(data) / 'processes.json').read_text())['workers']), 3)
                    self.assertNotEqual(service.port, 8381)
                    self.assertTrue((Path(data) / 'processes.json').exists())
                    self.assertFalse((self.root / 'unused').exists())
                finally:
                    service.stop()

    def test_incomplete_or_empty_environment_credentials_are_rejected(self):
        self.config.write_text('admin-user=file-admin\nadmin-password=file-password\n')
        for credentials in [{'XS_ADMIN_USER': 'only'},
                            {'XS_ADMIN_USER': '', 'XS_ADMIN_PASSWORD': ''}]:
            with self.subTest(credentials=credentials):
                self.env.update(credentials)
                self.run_options('-c', str(self.config), '--check-config', expected=1)
                self.env.pop('XS_ADMIN_USER', None)
                self.env.pop('XS_ADMIN_PASSWORD', None)

    def test_environment_credentials_override_configuration_pair(self):
        self.config.write_text('admin-user=file-admin\nadmin-password=file-password\nworkers=1\n')
        with tempfile.TemporaryDirectory(dir=self.root) as data:
            service = Service(data, '-c', str(self.config), auth=('env-admin', 'env-password'))
            try:
                service.request('GET', '/health/live', expected=401)
                import base64
                header = {'Authorization': 'Basic ' + base64.b64encode(b'env-admin:env-password').decode()}
                service.request('GET', '/health/live', headers=header)
            finally:
                service.stop()


if __name__ == '__main__':
    unittest.main()
