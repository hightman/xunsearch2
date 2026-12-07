#!/bin/sh
set -eu
if test ! -f "$XS_TEST_PINYIN/table.inc"; then XS_TEST_PINYIN="$XS_TEST_SOURCE/generated/pinyin"; fi
exec "$XS_TEST_PYTHON" "$XS_TEST_SOURCE/tests/pinyin_resources.py" "$XS_TEST_BUILD/pinyin_test" "${XS_TEST_PINYIN:-$XS_TEST_SOURCE/generated/pinyin}"
