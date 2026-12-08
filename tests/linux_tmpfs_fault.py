#!/usr/bin/env python3
"""ENOSPC validation on an empty Docker-created /fault tmpfs, never a host disk.

Run in a disposable container with --tmpfs /fault:rw,size=64m,mode=1777.
The wrapper refuses non-container, non-tmpfs, nonempty or oversized mounts.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary')
parser.add_argument('--output', required=True)
parser.add_argument('--xapian-check', required=True)
args = parser.parse_args()
sys.argv = [sys.argv[0]]
mount = Path('/fault')
if platform.system() != 'Linux' or not Path('/.dockerenv').is_file() or not os.path.ismount(mount):
    raise SystemExit('Requires a disposable container with its own /fault tmpfs')
mounts = [line.split(' - ', 1) for line in Path('/proc/self/mountinfo').read_text().splitlines()]
if not any(left.split()[4] == '/fault' and right.split()[0] == 'tmpfs' for left, right in mounts):
    raise SystemExit('/fault is not a private tmpfs; refusing to fill it')
stat = os.statvfs(mount)
if not 32 * 1024**2 <= stat.f_blocks * stat.f_frsize <= 70 * 1024**2 or any(mount.iterdir()):
    raise SystemExit('Requires an empty 32..70 MiB disposable tmpfs')
from storage_fault_case import run_case
with tempfile.TemporaryDirectory(prefix='xs2-enospc-log-') as directory:
    try:
        result = run_case(args.binary, mount, Path(directory), args.xapian_check,
                          'Linux tmpfs 64 MiB in disposable Docker container')
        Path(args.output).write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(json.dumps(result, ensure_ascii=False, indent=2))
    finally:
        shutil.rmtree(mount / 'data', ignore_errors=True)
        (mount / 'filler').unlink(missing_ok=True)
