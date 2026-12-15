#!/bin/sh
set -eu
exec python3 -u "$(dirname "$0")/run_report.py" "$@"
