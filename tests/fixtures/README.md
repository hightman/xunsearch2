# scws2 clone fixture

`scws2-clone.tsv` contains one synthetic word authored for this test. `scws2-clone.xdb.gz` is its XDB2 schema 4 dictionary, produced with scws2 0.1.3 `tools/scws2-dict.c`, then compressed with Python `gzip.compress(..., mtime=0)`.

The compiled fixture is included so normal builds/tests do not need the scws2 source tree or dictionary compiler. The test unpacks it into a temporary directory, removes the loaded source file, and checks that concurrent clones and surviving consumers retain the dictionary in mmap and memory modes.
