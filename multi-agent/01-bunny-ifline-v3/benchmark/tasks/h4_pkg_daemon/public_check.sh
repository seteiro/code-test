#!/usr/bin/env bash
set -euo pipefail
PY_BIN="${PY_BIN:-python3}"
[ -x "$PY_BIN" ] || PY_BIN="python3"
"$PY_BIN" -m unittest discover -s tests -p "test_smoke.py" -v
