#!/bin/sh
set -eu
exec "$XS_TEST_BUILD/pinyin_test" "$XS_TEST_SOURCE/tests/data/pinyin-cases.tsv"
