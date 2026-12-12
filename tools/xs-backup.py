#!/usr/bin/env python3
"""Offline, directory-based xunsearch2 backup and restore (POSIX)."""
import argparse
from contextlib import ExitStack, closing, contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import sqlite3
import stat
import subprocess
import sys
import tempfile

MANIFEST = 'backup-manifest.json'
INCOMPLETE = '.restore-incomplete'
RUNTIME = {'control.sock', 'processes.json', 'processes.json.tmp', 'server.log', 'server.ctl.pid'}


def digest(path):
    result = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            result.update(block)
    return result.hexdigest()


def sync_dir(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


@contextmanager
def lock(path, create=False):
    fd = os.open(path, os.O_RDWR | os.O_NOFOLLOW | (os.O_CREAT if create else 0), 0o600)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise ValueError(f'Not a regular lock file: {path}')
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError(f'Data is in use; stop the service and all importers: {path}')
        yield
    finally:
        os.close(fd)


def inventory(root, data=False):
    files, directories = {}, []
    def inaccessible(error):
        raise error
    for parent, dirs, names in os.walk(root, followlinks=False, onerror=inaccessible):
        for name in sorted(dirs + names):
            path = Path(parent) / name
            relative = path.relative_to(root).as_posix()
            if data and relative in RUNTIME:
                continue
            if not data and relative == MANIFEST:
                continue
            mode = path.lstat().st_mode
            if stat.S_ISDIR(mode):
                directories.append(relative)
            elif stat.S_ISREG(mode):
                files[relative] = {'size': path.stat().st_size, 'sha256': digest(path)}
            else:
                raise ValueError(f'Symlinks and special files are not supported: {path}')
    return {'directories': sorted(directories), 'files': files}


def check_components(project, database):
    row = database.execute("SELECT mode,layout FROM databases WHERE project=? AND role='primary'",
                           (project.name,)).fetchone()
    if not row:
        raise ValueError(f'Missing primary database metadata: {project}')
    mode, encoded = row
    layout = json.loads(encoded)
    if not isinstance(layout, dict) or not layout.get('delta'):
        raise ValueError(f'Invalid primary database layout: {project}')
    for key in (None, 'rebuild', 'publication'):
        component = layout if key is None else layout.get(key, {})
        if not isinstance(component, dict):
            raise ValueError(f'Invalid index component: {project}')
        snapshot = component.get('dictionary')
        if snapshot and (not isinstance(snapshot, str) or not re.fullmatch('[0-9a-f]{32}', snapshot)
                         or not (project / f'.dict-{snapshot}.txt').is_file()):
            raise ValueError(f'Missing or invalid dictionary snapshot: {project}')

    required = []
    # A pending publication may already have moved canonical components.
    # A new rebuild or log may still be waiting for its first import.
    if mode != 'publishing':
        required.append('db')
        if 'archive' in layout:
            required.append('db_a')
        if mode in ('rebuilding', 'finishing') and not database.execute(
                "SELECT 1 FROM queue WHERE db='db' AND kind='init'").fetchone():
            required.append('db_re')
    if database.execute("SELECT 1 FROM databases WHERE role='log' AND applied>0").fetchone():
        required.append('log')
    for name in required:
        if not (project / name).is_dir():
            raise ValueError(f'Missing index component: {project / name}')


def semantic_check(root, checker):
    # Work on disposable SQLite copies: opening WAL databases may rebuild -shm.
    for project in sorted((root / 'projects').iterdir()):
        if not project.is_dir():
            continue
        path = project / 'metadata.sqlite3'
        if not path.is_file():
            if project.name.startswith('.'):
                continue
            raise ValueError(f'Missing project metadata: {path}')
        with tempfile.TemporaryDirectory(prefix='xs-backup-sql-') as temporary:
            target = Path(temporary) / 'metadata.sqlite3'
            shutil.copyfile(path, target)
            wal = Path(str(path) + '-wal')
            if wal.exists():
                shutil.copyfile(wal, Path(str(target) + '-wal'))
            with closing(sqlite3.connect(str(target))) as database:
                if database.execute('PRAGMA quick_check').fetchall() != [('ok',)]:
                    raise ValueError(f'SQLite integrity check failed: {path}')
                tables = {r[0] for r in database.execute("SELECT name FROM sqlite_master WHERE type='table'")}
                if not {'metadata', 'projects', 'databases', 'queue', 'queue_usage'} <= tables:
                    raise ValueError(f'Incomplete project metadata: {path}')
                if not project.name.startswith('.'):
                    check_components(project, database)
    # Incomplete compact/publication artifacts are preserved for startup recovery,
    # rather than treated as live databases. Check the ordinary component paths.
    for project in sorted((root / 'projects').iterdir()):
        if not project.is_dir() or project.name.startswith('.'):
            continue
        for name in ('db', 'db_a', 'db_re', 'log', 'log_a'):
            path = project / name
            if not path.exists():
                continue
            if not (path / 'iamglass').is_file():
                raise ValueError(f'Expected a local glass database: {path}')
            with tempfile.TemporaryFile() as output:
                result = subprocess.run([checker, str(path)], stdout=output, stderr=output)
                if result.returncode:
                    output.seek(0)
                    raise ValueError(f'Xapian check failed: {path}: {output.read(2000).decode(errors="replace")}')


def safe_relative(name):
    if not isinstance(name, str) or not name or '\\' in name:
        raise ValueError('Invalid manifest path')
    path = PurePosixPath(name)
    if path.is_absolute() or path.as_posix() != name or any(p in ('.', '..') for p in path.parts):
        raise ValueError(f'Invalid manifest path: {name}')
    return path


def load_manifest(root):
    path = root / MANIFEST
    if path.is_symlink() or not path.is_file() or path.stat().st_size > 16 * 1024 * 1024:
        raise ValueError('Missing or oversized backup manifest')
    def unique(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError('Duplicate manifest key')
            result[key] = value
        return result
    manifest = json.loads(path.read_text(), object_pairs_hook=unique)
    if not isinstance(manifest, dict) or set(manifest) != {'format', 'directories', 'files'} or type(manifest['format']) is not int or manifest['format'] != 1:
        raise ValueError('Invalid backup manifest')
    if not isinstance(manifest['files'], dict) or not isinstance(manifest['directories'], list):
        raise ValueError('Invalid backup inventory')
    if not all(isinstance(name, str) for name in manifest['directories']):
        raise ValueError('Invalid manifest directory')
    if len(set(manifest['directories'])) != len(manifest['directories']):
        raise ValueError('Duplicate manifest directory')
    for name in list(manifest['files']) + manifest['directories']:
        safe_relative(name)
        if name in (MANIFEST, INCOMPLETE):
            raise ValueError(f'Reserved backup path: {name}')
    if not {'server.lock', 'coordinator.lock'} <= manifest['files'].keys() or 'projects' not in manifest['directories']:
        raise ValueError('Not a complete service backup')
    return manifest


def verify(root, checker):
    manifest = load_manifest(root)
    actual = inventory(root)
    if actual != {k: manifest[k] for k in ('directories', 'files')}:
        raise ValueError('Backup inventory/checksum mismatch (missing, changed or extra files)')
    semantic_check(root, checker)
    # Verify that native inspection did not change the saved files.
    if inventory(root) != actual:
        raise ValueError('Backup changed during verification')
    return manifest


def copy_inventory(source, target, contents, existing=()):
    for name in sorted(contents['directories'], key=lambda p: (p.count('/'), p)):
        (target / name).mkdir(mode=0o700)
    for name in contents['files']:
        destination = target / name
        with (source / name).open('rb') as reader, destination.open('wb' if name in existing else 'xb') as writer:
            os.chmod(destination, 0o600)
            shutil.copyfileobj(reader, writer, 1024 * 1024)
            writer.flush()
            os.fsync(writer.fileno())
    for name in sorted(contents['directories'], key=lambda p: p.count('/'), reverse=True):
        sync_dir(target / name)
    sync_dir(target)


def independent(source, target):
    if source == target or source in target.parents or target in source.parents:
        raise ValueError('Source and destination must be separate directory trees')


def backup(source, target, checker):
    independent(source, target)
    if not (source / 'projects').is_dir() or (source / INCOMPLETE).exists():
        raise ValueError('Expected a complete service data directory')
    with ExitStack() as locks:
        for name in ('server.lock', 'coordinator.lock'):
            locks.enter_context(lock(source / name, create=True))
        for path in sorted((source / 'projects').rglob('*.lock')):
            locks.enter_context(lock(path))
        before = inventory(source, data=True)
        if MANIFEST in before['files']:
            raise ValueError('A backup directory cannot be used as live data')
        target.mkdir(mode=0o700)  # exclusive; never replace an existing backup
        try:
            copy_inventory(source, target, before)
            if inventory(source, data=True) != before or inventory(target) != before:
                raise ValueError('Data changed during backup')
            semantic_check(target, checker)
            manifest = {'format': 1, **before}
            with (target / MANIFEST).open('x') as writer:
                json.dump(manifest, writer, ensure_ascii=False, sort_keys=True, indent=2)
                writer.write('\n'); writer.flush(); os.fsync(writer.fileno())
            verify(target, checker)
            sync_dir(target); sync_dir(target.parent)
        except BaseException:
            shutil.rmtree(target)
            raise


def restore(source, target, checker):
    independent(source, target)
    manifest = verify(source, checker)
    target.mkdir(mode=0o700)  # even an existing empty directory is rejected
    with ExitStack() as locks:
        for name in ('server.lock', 'coordinator.lock'):
            locks.enter_context(lock(target / name, create=True))
        marker = target / INCOMPLETE
        marker.write_text('Restore has not completed. Do not start this data directory.\n')
        with marker.open('rb') as reader:
            os.fsync(reader.fileno())
        sync_dir(target)
        # On failure retain the marker and partial files for diagnosis. The server
        # refuses to start them; remove this new directory before retrying restore.
        copy_inventory(source, target, manifest, existing=('server.lock', 'coordinator.lock'))
        try:
            actual = inventory(target)
            del actual['files'][INCOMPLETE]
            if actual != {k: manifest[k] for k in ('directories', 'files')}:
                raise ValueError('Restored files do not match the backup')
            semantic_check(target, checker)
        except BaseException:
            marker.write_text('Restore verification failed. Do not start this data directory.\n')
            sync_dir(target)
            raise
        marker.unlink()
        sync_dir(target); sync_dir(target.parent)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest='command', required=True)
    for command in ('backup', 'verify', 'restore'):
        sub = subcommands.add_parser(command)
        sub.add_argument('--xapian-check', default='xapian-check', help='matching Xapian xapian-check executable')
        if command != 'verify':
            sub.add_argument('--data', type=Path, required=True)
        sub.add_argument('--output' if command == 'backup' else '--backup', type=Path, required=True)
    args = parser.parse_args()
    try:
        checker = shutil.which(args.xapian_check)
        if not checker:
            raise ValueError('xapian-check not found; use --xapian-check /path/to/xapian-check')
        if args.command == 'backup':
            backup(args.data.resolve(strict=True), args.output.resolve(), checker)
        elif args.command == 'verify':
            verify(args.backup.resolve(strict=True), checker)
        else:
            restore(args.backup.resolve(strict=True), args.data.resolve(), checker)
        print(f'{args.command}: OK')
        return 0
    except (OSError, ValueError, sqlite3.Error, subprocess.SubprocessError) as error:
        print(f'xs-backup: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
