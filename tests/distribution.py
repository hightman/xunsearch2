#!/usr/bin/env python3
"""Validate a release archive with developer tools blocked (see --help)."""
import argparse
from pathlib import Path
import os
import subprocess
import sys
import tarfile
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('--controller-tests', action='store_true', help='Also exercise the installed controller (requires local sockets)')
    parser.add_argument('--xapian', default='/usr/local/xapian2')
    parser.add_argument('--xapian-config', help='Use this exact xapian-config instead of --xapian')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='xs2-release-', dir='/tmp') as temp:
        root = Path(temp)
        with tarfile.open(args.archive.resolve()) as archive:
            destination = root / 'source'
            for member in archive.getmembers():
                target = (destination / member.name).resolve()
                if destination.resolve() not in target.parents and target != destination.resolve():
                    raise ValueError('Archive path escapes source directory')
                if not member.isdir() and not member.isfile():
                    raise ValueError('Expected regular release files')
            options = {'filter': 'data'} if hasattr(tarfile, 'data_filter') else {}
            archive.extractall(destination, **options)
        source = next((root / 'source').iterdir())
        required = ['configure', 'Makefile.in', 'build-aux/ltmain.sh', 'generated/resources.hpp',
                    'generated/pinyin/table.inc', 'generated/pinyin/table.json', 'generated/pinyin/pinyin_data.hpp',
                    'generated/http-help.html', 'generated/openapi.json', 'generated/api-ui.html', 'COPYING', 'VERSION']
        for name in required:
            assert (source / name).is_file(), name
        blocked = root / 'blocked'; blocked.mkdir()
        calls = root / 'unexpected-tools.log'
        for name in ['python', 'python3', 'autoconf', 'automake', 'autoreconf', 'aclocal',
                     'autoheader', 'libtoolize', 'glibtoolize']:
            script = blocked / name
            script.write_text(f'#!/bin/sh\nprintf "%s\\n" "$0" >> "{calls}"\nexit 99\n')
            script.chmod(0o755)
        env = dict(os.environ, PATH=str(blocked) + ':' + os.environ['PATH'], PYTHON='no')
        build = root / 'build'; build.mkdir()
        prefix = '/usr/local'
        def run(command):
            result = subprocess.run(command, cwd=build, env=env, capture_output=True, text=True)
            if result.returncode:
                raise RuntimeError(' '.join(map(str, command)) + '\n' + result.stdout[-12000:] + result.stderr[-12000:])
        # New input timestamps must not trigger Python/Autotools in a release build.
        for name in ['configure.ac', 'Makefile.am', 'src/pinyin.cpp', 'docs/http-help.html']:
            os.utime(source / name, None)
        options = [str(source / 'configure'), '--prefix=' + prefix]
        if args.xapian_config:
            env['XAPIAN_CONFIG'] = str(Path(args.xapian_config).resolve())
        else:
            options.append('--with-xapian=' + args.xapian)
        run(options)
        run(['make', '-j4'])
        run(['make', '-j4', 'check'])
        stage = root / 'stage'
        run(['make', 'install', 'DESTDIR=' + str(stage)])
        installed = stage / prefix.lstrip('/')
        for file in ['bin/xunsearch2', 'bin/xunsearch2ctl', 'bin/xs-backup', 'etc/xunsearch2.conf',
                     'share/xunsearch2/openapi.json', 'share/xunsearch2/http-help.html', 'share/xunsearch2/licenses/xunsearch2/COPYING',
                     'share/xunsearch2/swagger-ui/LICENSE', 'share/xunsearch2/licenses/nlohmann/LICENSE.MIT',
                     'share/xunsearch2/licenses/pinyin/pinyin-data.LICENSE']:
            assert (installed / file).is_file(), file
        version = (source / 'VERSION').read_text().strip()
        assert subprocess.check_output([str(installed / 'bin/xunsearch2'), '--version'], text=True).strip() == 'xunsearch2 ' + version
        import json
        assert json.loads((installed / 'share/xunsearch2/openapi.json').read_text())['info']['version'] == version
        assert '@VERSION@' not in (installed / 'share/xunsearch2/http-help.html').read_text()
        config = installed / 'etc/xunsearch2.conf'
        assert config.stat().st_mode & 0o777 == 0o600
        if args.controller_tests:
            run([sys.executable, str(source / 'tests/controller.py'),
                 str(installed / 'bin/xunsearch2ctl'), str(installed / 'bin/xunsearch2')])
        run([str(installed / 'bin/xunsearch2'), '-c', str(config), '--check-config'])
        assert (installed / 'share/xunsearch2/xunsearch2.conf').read_bytes() == config.read_bytes()
        old = config.read_bytes()
        config.write_bytes(old + b'\n# administrator-owned configuration\n')
        run(['make', 'install', 'DESTDIR=' + str(stage)])
        assert config.read_bytes() == old + b'\n# administrator-owned configuration\n'
        # A symlink is administrator-owned too, including a dangling one.
        config.unlink()
        config.symlink_to(installed / 'etc/missing-admin.conf')
        run(['make', 'install', 'DESTDIR=' + str(stage)])
        assert config.is_symlink() and not config.exists()
        assert (installed / 'share/xunsearch2/xunsearch2.conf').read_bytes() == old
        config.unlink()
        # Restore the installed sample to test a complete clean uninstall.
        config.write_bytes(old)
        run(['make', 'uninstall', 'DESTDIR=' + str(stage)])
        assert not any(path.is_file() for path in stage.rglob('*')), list(stage.rglob('*'))
        assert not calls.exists(), calls.read_text() if calls.exists() else ''
        assert not (build / 'generated/resources.hpp').exists(), 'Release build regenerated resources'
        print('Release archive: no Python/Autotools regeneration; build/check/install, config preservation and uninstall OK')


if __name__ == '__main__':
    main()
