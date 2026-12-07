#!/usr/bin/env python3
"""Verify reproducibility and every supported dictionary key through the C++ lookup."""
import importlib.util
from pathlib import Path
import subprocess
import re
import sys

root = Path(__file__).resolve().parent.parent
subprocess.run([sys.executable, str(root / 'scripts/generate_pinyin.py'), '--output-dir', sys.argv[2], '--check'], check=True)
header = (Path(sys.argv[2]) / 'pinyin_data.hpp').read_text()
recipe = re.search(r'"(pinyin-trie-[a-f0-9]+-[a-f0-9]+)"', header).group(1)
assert subprocess.check_output([sys.argv[1], '--recipe'], text=True).strip() == recipe, 'Binary resource fingerprint differs from generated header'
spec = importlib.util.spec_from_file_location('pinyin_generator', root / 'scripts/generate_pinyin.py')
generator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(generator)


def han(c):
    cp = ord(c)
    return cp == 0x3007 or 0x3400 <= cp <= 0x9fff or 0xf900 <= cp <= 0xfaff or 0x20000 <= cp <= 0x3347f


words = [(key, value.split(' ')[0].split("'")) for key, value in generator.read_words().items()
         if all(han(c) for c in key)]
result = subprocess.run([sys.argv[1], '--probe'], input='\n'.join(key for key, _ in words) + '\n',
                        text=True, capture_output=True, check=True)
actual = result.stdout.splitlines()
assert len(actual) == len(words), (len(actual), len(words))
for (key, parts), line in zip(words, actual):
    expected = ''.join(parts) + '\t' + ''.join(part[0] for part in parts)
    assert line == expected, (key, expected, line)
print(f'{len(words)} supported dictionary keys match C++ full pinyin and initials')
