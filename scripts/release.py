#!/usr/bin/env python3
"""Prepare verified source assets; only --publish commits, tags and publishes."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from urllib.request import urlopen
from version import development, parse, select

ROOT = Path(__file__).resolve().parents[1]


def run(*args, cwd=None, capture=False):
    result = subprocess.run(list(map(str, args)), cwd=ROOT if cwd is None else cwd,
                            check=True, stdout=subprocess.PIPE if capture else None, text=capture)
    return result.stdout.strip() if capture else None


def extract_source(exported, work):
    work = work.resolve()
    with tarfile.open(fileobj=io.BytesIO(exported)) as archive:
        for member in archive.getmembers():
            destination = (work / member.name).resolve()
            if work not in destination.parents or not (member.isdir() or member.isfile()):
                raise ValueError('unsafe source archive entry: ' + member.name)
        archive.extractall(work, **({'filter': 'data'} if hasattr(tarfile, 'data_filter') else {}))


def release_dockerfile(template):
    pins = {}
    for key, repo in [('SCWS2', 'scws2'), ('XAPIAN', 'xapian-scws2')]:
        with urlopen(f'https://api.github.com/repos/hightman/{repo}/releases/latest', timeout=30) as response:
            info = json.load(response)
        version = info.get('tag_name', '').removeprefix('v')
        upstream = parse(version)
        if info['tag_name'] != 'v' + version or (key == 'SCWS2' and upstream[2] % 2):
            raise ValueError(f'Unexpected {repo} release tag: {info["tag_name"]}')
        current = re.findall(rf'^ARG {key}_VERSION=(.*)$', template, re.M)
        if len(current) != 1:
            raise ValueError(f'Expected exactly one Dockerfile ARG {key}_VERSION')
        if upstream <= parse(current[0]):
            continue
        print(f'Dockerfile: {repo} {current[0]} -> {version}', flush=True)
        name = f'{repo}-{version}.tar.gz'
        digest = next((asset.get('digest') for asset in info.get('assets', [])
                       if asset.get('name') == name), None)
        if not re.fullmatch(r'sha256:[a-fA-F0-9]{64}', digest or ''):
            raise ValueError(f'Missing source archive or SHA-256: {name}')
        pins[key + '_VERSION'] = version
        pins[key + '_SHA256'] = digest.split(':')[1]
    for key, value in pins.items():
        template, count = re.subn(rf'^ARG {key}=.*$', f'ARG {key}={value}', template, flags=re.M)
        if count != 1:
            raise ValueError(f'Expected exactly one Dockerfile ARG {key}')
    return template


def publish(target, following, tag, assets, notes, dockerfile):
    (ROOT / 'VERSION').write_text(target + '\n')
    (ROOT / 'Dockerfile').write_text(dockerfile)
    run('git', 'add', 'VERSION', 'Dockerfile')
    run('git', 'commit', '-m', 'Release ' + target)
    run('git', 'tag', '-a', tag, '-m', 'xunsearch2 ' + target)
    run('git', 'push', '--atomic', 'origin', 'main', 'refs/tags/' + tag)
    # Failure preserves the release commit/tag/assets; never rewrite published history.
    run('gh', 'release', 'create', tag, '--verify-tag', '--title', 'xunsearch2 ' + target,
        '--notes-file', notes, *assets)
    (ROOT / 'VERSION').write_text(following + '\n')
    run('git', 'add', 'VERSION')
    run('git', 'commit', '-m', 'Start development ' + following)
    run('git', 'push', 'origin', 'main')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('version', nargs='?')
    parser.add_argument('--publish', action='store_true', help='publish even version and advance development')
    parser.add_argument('--dry-run', action='store_true', help='check selection without building or publishing')
    parser.add_argument('--output', type=Path, default=ROOT / 'dist')
    parser.add_argument('--xapian-config', type=Path,
                        default=os.environ.get('XAPIAN_CONFIG') or shutil.which('xapian-config') or '/usr/local/xapian2/bin/xapian-config')
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    if not 1 <= args.jobs <= 64:
        raise ValueError('--jobs must be 1..64')
    target = select((ROOT / 'VERSION').read_text().strip(), args.version)
    following = development(target)
    tag = 'v' + target
    print(f'Development -> {target} ({tag}) -> {following}', flush=True)
    if run('git', 'status', '--porcelain', capture=True):
        raise ValueError('working tree must be clean, including untracked files')
    if subprocess.run(['git', 'rev-parse', '--verify', '--quiet', 'refs/tags/' + tag], cwd=ROOT,
                      stdout=subprocess.DEVNULL).returncode == 0:
        raise ValueError('tag already exists: ' + tag)
    if args.dry_run:
        return
    config = args.xapian_config.resolve()
    if not config.is_file():
        raise ValueError('xapian-config is missing: ' + str(config))
    if args.publish:
        if run('git', 'branch', '--show-current', capture=True) != 'main':
            raise ValueError('--publish requires main')
        run('gh', 'auth', 'status')
        run('git', 'fetch', 'origin', '--tags')
        if subprocess.run(['git', 'rev-parse', '--verify', '--quiet', 'refs/tags/' + tag], cwd=ROOT,
                          stdout=subprocess.DEVNULL).returncode == 0:
            raise ValueError('tag exists after fetching: ' + tag)
        remote = run('git', 'ls-remote', '--heads', 'origin', 'main', capture=True)
        if remote and run('git', 'rev-list', '--count', 'HEAD..origin/main', capture=True) != '0':
            raise ValueError('main is behind or diverges from origin/main')
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source_commit = run('git', 'rev-parse', 'HEAD', capture=True)
    with tempfile.TemporaryDirectory(prefix='xunsearch2-release-', dir='/tmp') as temporary:
        work = Path(temporary)
        exported = subprocess.check_output(['git', 'archive', '--format=tar', 'HEAD'], cwd=ROOT)
        extract_source(exported, work)
        (work / 'VERSION').write_text(target + '\n')
        dockerfile = release_dockerfile((work / 'Dockerfile').read_text())
        (work / 'Dockerfile').write_text(dockerfile)
        run('sh', 'bootstrap', cwd=work)
        build = work / 'build'; build.mkdir()
        run(work / 'configure', '--prefix=' + str(work / 'installed'),
            'XAPIAN_CONFIG=' + str(config), cwd=build)
        run('make', '-j' + str(args.jobs), 'check', cwd=build)
        # Freeze the candidate before longer checks so platform validation can
        # use these exact bytes. No asset is promoted until every gate succeeds.
        run('make', 'dist', cwd=build)
        package = build / f'xunsearch2-{target}.tar.gz'
        print('Candidate source archive: ' + str(package), flush=True)
        for check in ('check-release', 'check-startup', 'check-http', 'check-controller',
                      'check-diagnostics', 'check-lifecycle', 'check-backup'):
            run('make', check, cwd=build)
        run(sys.executable, work / 'tests/distribution.py', package,
            '--xapian-config=' + str(config), '--controller-tests', cwd=work)
        asset = output / package.name
        shutil.copy2(package, asset)
    checksums = output / 'SHA256SUMS'
    checksums.write_text(hashlib.sha256(asset.read_bytes()).hexdigest() + '  ' + asset.name + '\n')
    notes = output / 'RELEASE.md'
    notes.write_text((ROOT / 'RELEASE.md').read_text().replace('@VERSION@', target))
    (output / 'build.json').write_text(json.dumps({'version': target, 'source_commit': source_commit,
                                                'xapian_config': str(config)}, indent=2) + '\n')
    print('Verified assets: ' + str(output), flush=True)
    if args.publish:
        publish(target, following, tag, [asset, checksums], notes, dockerfile)
    else:
        print('Preparation only: no commits, tags, pushes or GitHub Release were created.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit('ERROR: ' + str(error))
