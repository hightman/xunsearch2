#!/usr/bin/env python3
"""Exercise the installed POSIX controller using disposable service instances."""
import base64
import json
import os
from pathlib import Path
import shlex
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request

CTL = str(Path(sys.argv.pop(1)).resolve())
SERVER = str(Path(sys.argv.pop(1)).resolve())


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


class Controller(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-ctl-', dir='/tmp')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.data = self.root / 'data with spaces'
        self.config = self.root / 'instance.conf'
        self.port = port()
        self.write_config()
        self.addCleanup(self.stop)

    def write_config(self, *, workers=2, credentials=False, invalid=False, new_port=None):
        if new_port:
            self.port = new_port
        text = f'data = "{self.data}"\nhost = 127.0.0.1\nport = {self.port}\nstart-timeout = 8\nstop-timeout = 30\n'
        if credentials:
            text += "admin-user = operator\nadmin-password = 'test-private-password'\ntimezone = Asia/Shanghai\n"
        text += f'workers = {workers}\nquery-threads = 1\ncontrol-threads = 1\n'
        if invalid:
            text += 'unknown-option = invalid\n'
        self.config.write_text(text)

    def control(self, action, expected=0):
        env = {k: v for k, v in os.environ.items() if k not in ('XS_ADMIN_USER', 'XS_ADMIN_PASSWORD')}
        env['XS_SERVER'] = SERVER
        result = subprocess.run([CTL, '-c', str(self.config), action], capture_output=True, text=True,
                                env=env, timeout=45)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return result

    def stop(self):
        # Retain a valid configuration even if a failure case edited startup flags.
        if self.config.exists():
            self.write_config()
            result = self.control('stop')
            self.assertNotIn('Timed out', result.stderr)

    def registry(self):
        return json.loads((self.data / 'processes.json').read_text())

    def request(self, path, body=None, auth=False):
        headers = {}
        if auth:
            headers['Authorization'] = 'Basic ' + base64.b64encode(b'operator:test-private-password').decode()
        if body is not None:
            headers['Content-Type'] = 'application/json'
            body = json.dumps(body).encode()
        req = urllib.request.Request(f'http://127.0.0.1:{self.port}' + path, data=body, headers=headers)
        with urllib.request.urlopen(req, timeout=5) as response:
            return json.load(response)

    def test_start_is_ready_idempotent_and_stop_releases_instance(self):
        self.control('status', 3)
        self.control('start')
        first = self.registry()
        self.assertEqual(len(first['workers']), 2)
        self.assertTrue(self.request('/health/live'))
        self.control('start')
        self.assertEqual(first['master'], self.registry()['master'])
        self.control('status')
        self.control('stop')
        self.control('stop')
        self.control('status', 3)
        self.assertFalse((self.data / 'processes.json').exists())
        self.control('start')
        self.assertNotEqual(self.registry()['master'], first['master'])

    def test_reload_applies_workers_port_and_global_credentials(self):
        self.control('start')
        original = self.registry()['master']
        self.write_config(workers=3, credentials=True, new_port=port())
        self.control('reload')
        current = self.registry()
        self.assertNotEqual(original, current['master'])
        self.assertEqual(len(current['workers']), 3)
        with self.assertRaises(urllib.error.HTTPError) as error:
            self.request('/health/live')
        self.assertEqual(error.exception.code, 401)
        error.exception.close()
        self.assertTrue(self.request('/health/live', auth=True))

    def test_stale_pid_record_does_not_signal_an_unrelated_process(self):
        self.data.mkdir()
        process = subprocess.Popen(['sleep', '60'])
        self.addCleanup(lambda: process.wait(timeout=5))
        self.addCleanup(lambda: process.terminate() if process.poll() is None else None)
        birth = subprocess.check_output(['ps', '-p', str(process.pid), '-o', 'lstart='], text=True, env=dict(os.environ, LC_ALL='C', TZ='UTC0')).strip()
        (self.data / 'server.ctl.pid').write_text(f'{process.pid}\n{birth}\n')
        self.control('status', 3)
        self.control('stop')
        self.assertIsNone(process.poll())
        self.control('start')
        self.assertNotEqual(self.registry()['master'], process.pid)
        self.assertIsNone(process.poll())

    def test_bad_start_and_bad_reload_preserve_correct_status(self):
        self.write_config(invalid=True)
        self.control('start', 1)
        self.control('status', 3)
        self.write_config()
        self.control('start')
        original = self.registry()['master']
        self.write_config(invalid=True)
        self.control('reload', 1)
        self.assertEqual(self.registry()['master'], original)
        self.assertTrue(self.request('/health/live'))

    def test_stop_timeout_leaves_instance_tracked_until_it_can_exit(self):
        self.control('start')
        pid = self.registry()['master']
        self.config.write_text(self.config.read_text().replace('stop-timeout = 30', 'stop-timeout = 1'))
        os.kill(pid, signal.SIGSTOP)
        try:
            result = self.control('stop', 1)
            self.assertIn('Timed out', result.stderr)
            self.assertTrue((self.data / 'server.ctl.pid').exists())
            self.assertEqual(self.registry()['master'], pid)
        finally:
            self.write_config()
            os.kill(pid, signal.SIGCONT)
        self.control('stop')
        self.control('status', 3)

    def test_invalid_pid_destination_does_not_start_an_untracked_master(self):
        invalid = self.data / 'pid-directory'
        invalid.mkdir(parents=True)
        self.config.write_text(self.config.read_text() + 'pid-file = ' + str(invalid) + '\n')
        self.control('start', 2)
        self.assertFalse((self.data / 'processes.json').exists())

    def test_configuration_values_are_never_executed_as_shell(self):
        sentinel = self.root / 'must-not-exist'
        self.config.write_text(self.config.read_text() + f"admin-user=operator\nadmin-password='$(touch {sentinel})'\n")
        self.control('start')
        self.assertFalse(sentinel.exists())
        token = base64.b64encode(f'operator:$(touch {sentinel})'.encode()).decode()
        request = urllib.request.Request(f'http://127.0.0.1:{self.port}/health/live',
                                         headers={'Authorization': 'Basic ' + token})
        with urllib.request.urlopen(request, timeout=5) as response:
            self.assertEqual(response.status, 200)

    def test_help_needs_no_configuration_or_data(self):
        env = dict(os.environ, XS_CONFIG=str(self.root / 'absent.conf'))
        result = subprocess.run([CTL, '--help'], env=env, text=True, capture_output=True, check=True)
        self.assertIn('reload', result.stdout)
        self.assertFalse(self.data.exists())


if __name__ == '__main__':
    unittest.main()
