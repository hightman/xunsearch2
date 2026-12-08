#!/usr/bin/env python3
"""macOS ENOSPC recovery on a self-created 64 MiB disposable disk image.

Never accepts an existing volume or writes a filler to the host filesystem.
Requires hdiutil attach privileges. Does not simulate hardware power loss.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary')
parser.add_argument('--output', required=True)
parser.add_argument('--xapian-check', default=shutil.which('xapian-check') or '/usr/local/xapian2/bin/xapian-check')
args = parser.parse_args()
sys.argv = [sys.argv[0]]
if platform.system() != 'Darwin' or not shutil.which('hdiutil'):
    raise SystemExit('This isolated image test requires macOS hdiutil; no host-volume fallback')
work = Path(tempfile.mkdtemp(prefix='xs2-enospc-', dir='/private/tmp'))
mount = work / 'volume'; mount.mkdir()
image = work / 'volume.dmg'
mounted = False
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
    from storage_fault_case import run_case
    report = run_case(args.binary, mount, work, args.xapian_check, 'HFS+ disposable 64 MiB image')
    Path(args.output).write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n')
    print(json.dumps(report, ensure_ascii=False, indent=2))

finally:
    if mounted:
        # On detach failure retain the image and mount directory for recovery.
        subprocess.run(['hdiutil', 'detach', str(mount)], check=True, capture_output=True, timeout=30)
    shutil.rmtree(work)
