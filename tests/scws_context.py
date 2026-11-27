"""Run native context sharing checks with an unpacked, disposable XDB2 dictionary."""
import gzip
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix='xs2-scws-context-') as root:
    dictionary = Path(root) / 'fixture.xdb'
    fixture = Path(__file__).parent / 'fixtures/scws2-clone.xdb.gz'
    dictionary.write_bytes(gzip.decompress(fixture.read_bytes()))
    subprocess.run([sys.argv[1], str(dictionary)], check=True)
