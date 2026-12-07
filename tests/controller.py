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
        text = f'DATA_DIR={shlex.quote(str(self.data))}\nHOST=127.0.0.1\nPORT={self.port}\nSTART_TIMEOUT=8\nSTOP_TIMEOUT=30\n'
        if credentials:
            text += "export XS_ADMIN_USER=operator\nexport XS_ADMIN_PASSWORD='test-private-password'\nexport TZ=Asia/Shanghai\n"
        text += f'set -- --workers {workers} --query-threads 1 --control-threads 1'
        if invalid:
            text += ' --unknown-option invalid'
        self.config.write_text(text + '\n')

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
        self.config.write_text(self.config.read_text().replace('STOP_TIMEOUT=30', 'STOP_TIMEOUT=1'))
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
        self.config.write_text(self.config.read_text() + 'PID_FILE=' + shlex.quote(str(invalid)) + '\n')
        self.control('start', 2)
        self.assertFalse((self.data / 'processes.json').exists())

    def test_help_needs_no_configuration_or_data(self):
        env = dict(os.environ, XS_CONFIG=str(self.root / 'absent.conf'))
        result = subprocess.run([CTL, '--help'], env=env, text=True, capture_output=True, check=True)
        self.assertIn('reload', result.stdout)
        self.assertFalse(self.data.exists())


if __name__ == '__main__':
    unittest.main()
