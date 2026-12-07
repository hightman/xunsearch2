#!/usr/bin/env python3
"""macOS ENOSPC recovery on a self-created 64 MiB disposable disk image.

Never accepts an existing volume or writes a filler to the host filesystem.
Requires hdiutil attach privileges. Does not simulate hardware power loss.
"""
import argparse
import errno
import fcntl
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary')
parser.add_argument('--output', required=True)
parser.add_argument('--xapian-check', default=shutil.which('xapian-check') or '/usr/local/xapian2/bin/xapian-check')
args = parser.parse_args()
sys.argv = [sys.argv[0]]
import integration
integration.BINARY = str(Path(args.binary).resolve())
Service = integration.Service
if platform.system() != 'Darwin' or not shutil.which('hdiutil'):
    raise SystemExit('This isolated image test requires macOS hdiutil; no host-volume fallback')
work = Path(tempfile.mkdtemp(prefix='xs2-enospc-', dir='/private/tmp'))
mount = work / 'volume'; mount.mkdir()
image = work / 'volume.dmg'
server = None; mounted = False
try:
    subprocess.run(['hdiutil', 'create', '-size', '64m', '-fs', 'HFS+', '-type', 'UDIF',
                    '-volname', 'xs2-enospc-test', str(image)], check=True, capture_output=True, timeout=60)
    subprocess.run(['hdiutil', 'attach', '-nobrowse', '-mountpoint', str(mount), str(image)],
                   check=True, capture_output=True, timeout=60)
    mounted = True
    # Verify that the filler is constrained to the new mounted filesystem.
    stat = os.statvfs(mount)
    if not os.path.ismount(mount) or mount.stat().st_dev == work.stat().st_dev or not (
            32 * 1024**2 <= stat.f_blocks * stat.f_frsize <= 70 * 1024**2):
        raise AssertionError('Unexpected test filesystem; refusing to fill it')
    root = mount / 'data'; root.mkdir()
    # Keep the bounded test log outside the filled image so the native failure
    # remains inspectable even when the metadata filesystem cannot write.
    (root / 'server.log').symlink_to(work / 'server.log')
    server = Service(root, '--workers', '1', '--import-idle-ms', '0',
                     '--archive-documents', '0', '--archive-bytes', '0')
    base = '/api/v1/projects/demo'
    server.request('PUT', base, {'fields': [{'name': 'id', 'type': 'id'},
                                         {'name': 'title', 'type': 'title'},
                                         {'name': 'body', 'type': 'body'}]}, 201)
    def status(): return server.request('GET', base + '/status')
    def wait():
        until = time.monotonic() + 30
        while time.monotonic() < until:
            s = status()
            if s['error']: raise AssertionError(s)
            if s['accepted'] == s['applied']: return s
            time.sleep(.05)
        raise AssertionError(('Queue did not drain', s))
    server.request('POST', base + '/documents', {'id': 'victim', 'title': 'baseline'}, 202); wait()
    body = ' '.join(f'term{i:010x}' for i in range(16000))
    filler = mount / 'filler'
    with (root / 'projects/demo/publish.lock').open('r+b') as lock:
        fcntl.flock(lock, fcntl.LOCK_SH)
        accepted = server.request('POST', base + '/documents',
                                  {'id': 'large', 'title': 'accepted before full', 'body': body}, 202)
        deletion = server.request('DELETE', base + '/documents/victim', expected=202)
        fixture = str(Path(integration.BINARY).parent / 'index_fixture')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            native = json.loads(subprocess.check_output([fixture, 'locked', str(root / 'projects/demo/db')]))
            if native['locked']: break
            time.sleep(.03)
        else: raise AssertionError('Importer did not reach the native write before filling')
        with filler.open('wb', buffering=0) as output:
            block = bytes(1024 * 1024)
            while True:
                try: output.write(block)
                except OSError as error:
                    if error.errno != errno.ENOSPC: raise
                    break
            os.fsync(output.fileno())
        filled = os.statvfs(mount)
        free_when_full = filled.f_bavail * filled.f_frsize
        if free_when_full > 1024 * 1024: raise AssertionError('Volume did not fill')
    # Allow the scheduled importer to reach a real native write failure.
    until = time.monotonic() + 10; full_state = None
    while time.monotonic() < until:
        live = server.request('GET', '/status')
        full_state = status()
        evidence = (work / 'server.log').read_text()
        if full_state['error'] or 'No space left on device' in evidence or 'database or disk is full' in evidence: break
        time.sleep(.1)
    evidence = (work / 'server.log').read_text()
    if 'No space left on device' not in evidence and 'database or disk is full' not in evidence:
        raise AssertionError(('ENOSPC evidence missing', full_state, evidence[-3000:]))
    if full_state['applied'] >= accepted['sequence']:
        raise AssertionError('Failed native batch was incorrectly acknowledged')
    # Restore space, retain accepted queue records, then explicitly retry.
    filler.unlink()
    # Error persistence can itself fail on a full metadata volume. After space
    # returns, wait for either the pending failure report or successful recovery.
    retried = False
    until = time.monotonic() + 30
    while time.monotonic() < until:
        recovered = status()
        if recovered['error']:
            server.request('POST', base + '/retry', {}, 202); retried = True
        elif recovered['accepted'] == recovered['applied']: break
        time.sleep(.05)
    else: raise AssertionError(('Space restored but queue did not recover', recovered))
    failure = server.request('GET', base + '/diagnostics')['processing']['index']['last_failure']
    if recovered['applied'] < deletion['sequence']: raise AssertionError(recovered)
    server.request('GET', base + '/documents/victim', expected=404)
    document = server.request('GET', base + '/documents/large')
    if document['fields']['body'] != body: raise AssertionError('Accepted original data was lost')
    diagnostic = server.request('GET', base + '/diagnostics')
    if diagnostic['index']['documents'] != 1: raise AssertionError(diagnostic)
    if diagnostic['processing']['index']['operations'] != 3: raise AssertionError(diagnostic)
    server.stop(); server = None
    check = subprocess.run([args.xapian_check, str(root / 'projects/demo/db')],
                           capture_output=True, text=True, timeout=30)
    if check.returncode: raise AssertionError(check.stdout + check.stderr)
    log = (work / 'server.log').read_text()
    if 'No space left on device' not in log and 'database or disk is full' not in log:
        raise AssertionError('Native/metadata ENOSPC evidence missing: ' + log[-3000:])
    report = {'kind': 'isolated_real_ENOSPC_not_power_loss', 'platform': platform.platform(),
              'filesystem': 'HFS+ disposable 64 MiB image', 'available_bytes_when_full': free_when_full,
              'accepted_body_bytes': len(body.encode()), 'accepted_sequence': accepted['sequence'], 'delete_sequence': deletion['sequence'],
              'failed_batch_not_acknowledged': True, 'service_status_readable_when_full': True,
              'failure': failure, 'explicit_retry': retried, 'accepted_original_restored': True, 'queued_delete_preserved': True,
              'diagnostic': diagnostic, 'xapian_check_passed': True, 'failure_log': log[-4000:]}
    Path(args.output).write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n')
    print(json.dumps(report, ensure_ascii=False, indent=2))
finally:
    try:
        if server: server.stop()
    finally:
        if mounted:
            # On detach failure retain the image and mount directory for recovery.
            subprocess.run(['hdiutil', 'detach', str(mount)], check=True, capture_output=True, timeout=30)
        shutil.rmtree(work)
