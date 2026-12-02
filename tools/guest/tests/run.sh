#!/bin/sh
# Runs the job spool tests with the standard library's unittest runner.
#   tools/guest/tests/run.sh [-v] [-k PATTERN]...
# JOBSPOOL_TEST_SCALE multiplies waits and deadlines (default 1).
here=$(cd "$(dirname "$0")" && pwd)
python=${PYTHON:-python3}
exec "$python" -I -m unittest discover -s "$here" -t "$here" -p 'test_*.py' "$@"
