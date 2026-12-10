#!/usr/bin/env python3
"""Exercise an existing image on a local Docker daemon or an SSH host."""
import argparse
import base64
from contextlib import contextmanager
import json
import shlex
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request
import uuid

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('image')
parser.add_argument('--ssh', help='Use sudo -n docker on this SSH host')
parser.add_argument('--legacy-seccomp', action='store_true', help='Isolated test only: old Docker/host seccomp compatibility')
args = parser.parse_args()
prefix = 'xs2-docker-' + uuid.uuid4().hex[:10]
containers = set()
volumes = set()
remote_temp = None


def host(command):
    if args.ssh:
        command = ['ssh', '-o', 'BatchMode=yes', args.ssh, shlex.join(command)]
    return subprocess.run(command, capture_output=True, text=True, timeout=150)


def docker(*command, check=True):
    if command and command[0] == 'run' and args.legacy_seccomp and '--security-opt' not in command:
        command = ('run', '--security-opt', 'seccomp=unconfined', *command[1:])
    result = host((['sudo', '-n'] if args.ssh else []) + ['docker', *map(str, command)])
    if check and result.returncode:
        raise RuntimeError(shlex.join(command) + '\n' + result.stdout + result.stderr)
    return result.stdout.strip() if check else result


def request(base, method, path, body=None, auth=None, expected=200):
    headers = {'Content-Type': 'application/json'}
    if auth:
        headers['Authorization'] = 'Basic ' + base64.b64encode((auth[0] + ':' + auth[1]).encode()).decode()
    r = urllib.request.Request(base + path, data=None if body is None else json.dumps(body).encode(), method=method, headers=headers)
    try:
        response = urllib.request.urlopen(r, timeout=8)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        raw = response.read()
        assert response.status == expected, (response.status, raw[:800])
        return json.loads(raw) if 'json' in response.headers.get('Content-Type', '') else raw.decode()


@contextmanager
def started(suffix, mount, user=None, options=(), auth=None):
    name = prefix + '-' + suffix
    command = ['run', '-d', '--name', name, '-p', '127.0.0.1::8380', '-v', mount + ':/data']
    if user:command += ['--user', user]
    if args.legacy_seccomp:command += ['--security-opt', 'seccomp=unconfined']
    command += [args.image, *options]
    containers.add(name)
    docker(*command)
    tunnel = None
    try:
        address = docker('port', name, '8380/tcp').splitlines()[0]
        remote_port = int(address.rsplit(':', 1)[1])
        port = remote_port
        if args.ssh:
            with socket.socket() as sock:
                sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
            tunnel = subprocess.Popen(['ssh', '-o', 'BatchMode=yes', '-o', 'ExitOnForwardFailure=yes',
                                       '-N', '-L', f'127.0.0.1:{port}:127.0.0.1:{remote_port}', args.ssh],
                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        base = f'http://127.0.0.1:{port}'
        until = time.monotonic() + 40
        while True:
            if docker('inspect', '-f', '{{.State.Running}}', name) != 'true':
                raise RuntimeError(docker('logs', name))
            try:
                request(base, 'GET', '/health/live', auth=auth)
                break
            except (OSError, AssertionError):
                if time.monotonic() >= until:raise RuntimeError(docker('logs', name))
                time.sleep(.2)
        yield name, base
    finally:
        if tunnel:
            tunnel.terminate(); tunnel.wait(timeout=10)
        docker('stop', '-t', '90', name)
        exit_code = docker('inspect', '-f', '{{.State.ExitCode}}', name)
        assert exit_code == '0', f'{name}: exit {exit_code}\n' + docker('logs', name)
        docker('rm', name); containers.discard(name)


def python(name, code):
    return docker('exec', name, 'python3', '-c', code)


def check_documents(base, auth=None):
    base_path = '/api/v1/projects/container-test'
    request(base, 'PUT', base_path, {'fields': [{'name': 'id', 'type': 'id'}, {'name': 'title', 'type': 'title'}]}, auth, 201)
    accepted = request(base, 'POST', base_path + '/documents', [{'id': 'one', 'title': '南京市长江大桥'}, {'id': 'two', 'title': '杭州西湖'}], auth, 202)
    until = time.monotonic() + 30
    while True:
        status = request(base, 'GET', base_path + '/status', auth=auth)
        assert not status['error'], status
        if status['applied'] >= accepted['sequence']:break
        assert time.monotonic() < until, status
        time.sleep(.2)
    hits = request(base, 'POST', base_path + '/search', {'query': '南京大桥'}, auth)['hits']
    assert [h['fields']['id'] for h in hits] == ['one'], hits
    assert request(base, 'GET', '/openapi.json', auth=auth)['info']['version'].count('.') == 2


try:
    version = docker('run', '--rm', '--read-only', args.image, '--version')
    assert version.startswith('xunsearch2 '), version
    assert docker('inspect', '-f', '{{.Config.User}}', args.image) == '10001:10001'
    sources = '/opt/xunsearch2/share/xunsearch2'
    metadata = docker('run', '--rm', '--read-only', '--entrypoint', 'sh', args.image, '-c',
                      'cat ' + sources + '/image-versions; cd ' + sources + '/sources && sha256sum -c SHA256SUMS')
    assert 'xunsearch2=' + version.split()[1] in metadata, metadata
    assert metadata.count(': OK') == 4, metadata
    print('Version, non-root default and read-only introspection:', version, flush=True)
    volume = prefix + '-data'; docker('volume', 'create', volume); volumes.add(volume)
    auth = ('container-admin', 'container-test-password')
    with started('first', volume, options=('--import-idle-ms', '5000')) as (name, base):
        assert python(name, "import os,json;print(json.load(open('/data/processes.json'))['master'])") == '1'
        assert python(name, "import os;print(os.getuid())") == '10001'
        assert python(name, "import os;print(oct(os.stat('/data/xunsearch2.conf').st_mode & 0o777))") == '0o600'
        check_documents(base)
        python(name, "from pathlib import Path;p=Path('/data/xunsearch2.conf');p.write_text(p.read_text()+'\\nquery-threads = 3\\nadmin-user = container-admin\\nadmin-password = container-test-password\\n# persistent marker\\n')")
        digest = python(name, "import hashlib;print(hashlib.sha256(open('/data/xunsearch2.conf','rb').read()).hexdigest())")
        queued = request(base, 'POST', '/api/v1/projects/container-test/documents', {'id': 'queued', 'title': '待导入文档'}, expected=202)['sequence']
        assert request(base, 'GET', '/api/v1/projects/container-test/status')['applied'] < queued
    with started('override', volume, options=('--query-threads', '1'), auth=auth) as (name, base):
        request(base, 'GET', '/health/live', expected=401)
        assert request(base, 'GET', '/status', auth=auth)['limits']['query_threads_per_worker'] == 1
        assert python(name, "import hashlib;print(hashlib.sha256(open('/data/xunsearch2.conf','rb').read()).hexdigest())") == digest
        assert request(base, 'GET', '/api/v1/projects/container-test/documents/one', auth=auth)['fields']['title'] == '南京市长江大桥'
        until = time.monotonic() + 30
        while request(base, 'GET', '/api/v1/projects/container-test/status', auth=auth)['applied'] < queued:
            assert time.monotonic() < until
            time.sleep(.2)
        assert request(base, 'GET', '/api/v1/projects/container-test/documents/queued', auth=auth)['fields']['title'] == '待导入文档'

    with started('again', volume, auth=auth) as (name, base):
        assert request(base, 'GET', '/status', auth=auth)['limits']['query_threads_per_worker'] == 3
        assert request(base, 'POST', '/api/v1/projects/container-test/search', {'query': '', 'limit': 0}, auth)['total']['estimated'] == 3
    print('Named volume: Chinese indexing, PID 1, graceful stop, config/auth/data persistence and CLI override passed', flush=True)
    if args.ssh:
        result = host(['mktemp', '-d', '/tmp/xs2-docker-bind-XXXXXXXX']); result.check_returncode()
        remote_temp = result.stdout.strip()
        identity = host(['sh', '-c', 'printf "%s:%s" "$(id -u)" "$(id -g)"']); identity.check_returncode()
        user = identity.stdout.strip(); bind = remote_temp
    else:
        local_temp = tempfile.TemporaryDirectory(prefix='xs2-docker-bind-')
        bind = local_temp.name
        import os
        user = f'{os.getuid()}:{os.getgid()}'
    with started('bind', bind, user=user) as (name, base):
        check_documents(base)
        assert python(name, "import os;print(os.stat('/data/xunsearch2.conf').st_uid)") == user.split(':')[0]
        good = python(name, "import base64;print(base64.b64encode(open('/data/xunsearch2.conf','rb').read()).decode())")
        python(name, "from pathlib import Path;Path('/data/xunsearch2.conf').write_text('unknown-setting = 1\\n')")
    bad_name = prefix + '-bad'; containers.add(bad_name)
    extra = ['--security-opt', 'seccomp=unconfined'] if args.legacy_seccomp else []
    result = docker('run', '--name', bad_name, '--user', user, '-v', bind + ':/data', *extra, args.image, check=False)
    assert result.returncode != 0 and 'Unknown option' in result.stderr, result
    helper = docker('run', '--rm', '--user', user, '-v', bind + ':/data', '--entrypoint', 'python3', args.image, '-c',
                    "from pathlib import Path;assert Path('/data/xunsearch2.conf').read_text()=='unknown-setting = 1\\n';import base64;Path('/data/xunsearch2.conf').write_bytes(base64.b64decode(" + repr(good) + "))")
    docker('rm', bad_name); containers.discard(bad_name)
    with started('restored', bind, user=user) as (name, base):
        assert request(base, 'GET', '/api/v1/projects/container-test/documents/one')['fields']['title'] == '南京市长江大桥'
    print('Bind mount: host ownership, invalid-config refusal without overwrite and retained documents passed', flush=True)
    print('DOCKER_VALIDATION_OK', flush=True)
finally:
    for name in list(containers):
        docker('rm', '-f', name, check=False)
    for volume in volumes:
        docker('volume', 'rm', volume, check=False)
    if remote_temp:host(['rm', '-rf', remote_temp])
    if 'local_temp' in globals():local_temp.cleanup()
