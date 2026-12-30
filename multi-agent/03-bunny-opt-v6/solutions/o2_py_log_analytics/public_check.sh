#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PY_BIN="${PY_BIN:-python3}"

"${PY_BIN}" - "${SCRIPT_DIR}" <<'PY'
import random
import sys
import time

sys.path.insert(0, sys.argv[1])
from solution import analyze_log_stream

# 1. Deterministic hand-verified correctness test (comments, blanks, jitter, boundaries)
raw_small = (
    b"# header comment\n"
    b"\n"
    b"   # indented comment\r\n"
    b"ts=1000|svc=auth|reg=us-east|uid=7|lat=120|st=500|sz=512\n"
    b"ts=1050|svc=auth|reg=us-east|uid=7|lat=300|st=200|sz=1024\n"
    b"ts=1020|svc=billing|reg=eu-west|uid=7|lat=250|st=503|sz=256\r\n"
    b"ts=1100|svc=auth|reg=eu-west|uid=7|lat=500|st=502|sz=128\n"
    b"ts=1101|svc=auth|reg=us-east|uid=7|lat=90|st=500|sz=64\n"
    b"ts=1200|svc=billing|reg=us-east|uid=9|lat=400|st=499|sz=2048\n"
    b"# trailing comment without newline"
)
queries_small = [
    (1000, 1100, "auth", "us-east"),  # ts=1000, 1050
    (1000, 1100, "auth", ""),         # ts=1000, 1050, 1100
    (1000, 1100, "", "eu-west"),      # ts=1020, 1100
    (1000, 1200, "", ""),             # all 6
    (1150, 1100, "", ""),             # reversed bounds -> empty
    (1000, 1200, "missing", ""),      # unknown service -> empty
]
res_small = analyze_log_stream(raw_small, queries_small, burst_threshold=3, burst_window_ms=100)
assert res_small["valid_lines"] == 6, res_small
assert res_small["query_results"] == [
    (2, 1, 1536, 420, 300),
    (3, 2, 1664, 920, 500),
    (2, 2, 384, 750, 500),
    (6, 4, 4032, 1660, 500),
    (0, 0, 0, 0, 0),
    (0, 0, 0, 0, 0),
], res_small["query_results"]
# uid=7 error timestamps sorted: [1000, 1020, 1100, 1101].
# Window 100: [1000..1100] has 3, [1020..1101] has 3 -> max 3.
assert res_small["burst_users"] == [(7, 3)], res_small["burst_users"]

# Empty input check
res_empty = analyze_log_stream(b"# only comments\n\n", [(0, 10, "", "")], 1, 10)
assert res_empty == {"query_results": [(0, 0, 0, 0, 0)], "burst_users": [], "valid_lines": 0}

# 2. Small smoke timing test (3,000 lines x 60 queries)
rng = random.Random(42)
svcs = ["auth", "billing", "search", "feed"]
regs = ["us-east", "eu-west", "ap-south"]
base_ts = 1700000000000
lines = ["# smoke"]
for i in range(3000):
    ts = base_ts + i * 25 + rng.randint(-500, 500)
    is_err = rng.random() < 0.12
    uid = rng.randint(1, 10) if is_err else rng.randint(1, 500)
    st = 502 if is_err else 200
    lines.append(
        f"ts={ts}|svc={svcs[i % 4]}|reg={regs[i % 3]}|uid={uid}|lat={rng.randint(100, 10000)}|st={st}|sz={rng.randint(64, 8192)}"
    )
raw_smoke = ("\n".join(lines) + "\n").encode("utf-8")
qs_smoke = [
    (
        base_ts + rng.randint(0, 60000),
        base_ts + rng.randint(60000, 75000),
        "" if i % 3 == 0 else svcs[i % 4],
        "" if i % 4 == 0 else regs[i % 3],
    )
    for i in range(60)
]
t0 = time.perf_counter()
out = analyze_log_stream(raw_smoke, qs_smoke, burst_threshold=5, burst_window_ms=10000)
dt_ms = (time.perf_counter() - t0) * 1000.0
assert out["valid_lines"] == 3000
assert len(out["query_results"]) == 60
print(f"smoke_ms={dt_ms:.2f} valid_lines={out['valid_lines']} burst_users={len(out['burst_users'])}")
print("PUBLIC_CHECK_OK")
PY
