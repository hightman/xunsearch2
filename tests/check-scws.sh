#!/bin/sh
set -eu
exec "$XS_TEST_PYTHON" "$XS_TEST_SOURCE/tests/scws_context.py" "$XS_TEST_BUILD/scws_context_test"
