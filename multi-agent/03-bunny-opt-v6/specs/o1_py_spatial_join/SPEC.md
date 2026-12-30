# Task `o1_py_spatial_join` — Pure-Python 2D Spatial Join & Range Analytics

## Problem Statement
Optimize `run_spatial_analytics(entities, queries)` in `solution.py` while keeping `contract.py` strictly unchanged (verified by SHA-256).

### Inputs (`contract.py`)
- `entities`: `list[tuple[int, float, float, float, float, int]]`
  Each tuple is `(eid, x, y, r, mass, gid)` where `r >= 0.0`, `mass >= 0.0`, and `eid` is unique.
- `queries`: `list[tuple[float, float, float, int, int]]`
  Each tuple is `(qx, qy, qr, min_gid, max_gid)` where `qr >= 0.0`.

### Required Output (`dict`)
1. `"query_results"`: `list[tuple[int, float, int]]` with one `(count, round(mass_sum, 6), closest_eid)` per query:
   - An entity overlaps a query iff `min_gid <= gid <= max_gid` and `math.hypot(x - qx, y - qy) <= r + qr`.
   - `count`: exact number of overlapping entities.
   - `mass_sum`: sum of `mass` over overlapping entities, rounded to 6 decimal places.
   - `closest_eid`: overlapping entity minimizing `math.hypot(x - qx, y - qy) - r` (tie-break: smallest `eid`), or `-1` if `count == 0`.
2. `"pair_count"`: exact count of unordered entity pairs `(i < j)` with `gid_i != gid_j` and `math.hypot(xi - xj, yi - yj) <= ri + rj`.
3. `"pair_energy"`: `round(sum(mass_i * mass_j / (1.0 + dist_ij)), 4)` over all colliding cross-group pairs.
4. `"pair_checksum"`: exact 64-bit integer XOR over all colliding cross-group pairs of:
   `((min(eid_i, eid_j) * 1000003) ^ (max(eid_i, eid_j) * 9176)) & 0xFFFFFFFFFFFFFFFF`.

### Correctness & Tolerance
- `count`, `closest_eid`, `pair_count`, and `pair_checksum` MUST be **exact**.
- `mass_sum` and `pair_energy` allow `1e-4` relative / `1e-5` absolute tolerance so alternate summation orders are valid.

## Hidden Workload Distributions
The grader evaluates 2 small edge-case correctness suites (empty inputs, exact distance ties, zero radii, exact boundary touches, giant queries, single-group clusters) plus 3 timed hidden workloads (`N ~ 3,800–4,000`, `M ~ 1,900–2,100`; naive baseline ~1.6–2.4s total on Python 3.12):
1. **`uniform`**: Uniformly distributed 2D discs and moderate-radius queries.
2. **`skewed_hotspot`**: ~75% of entities and ~70% of queries concentrated in tight Gaussian hotspots with smaller radii alongside a uniform background.
3. **`large_radius_mix`**: Heavy-tailed bimodal radii (~95% small discs + ~5% large discs; mixed small and large queries) that degrade naive single-cell-size grids.

## Strict Pure-Python Rules
- Python 3.12 **stdlib only** — every `.py` file in the workspace (excluding `contract.py`) is AST-scanned.
- **Allowed imports**: `math`, `bisect`, `heapq`, `collections`, `itertools`, `array`, `struct`, `functools`, `operator`, `typing`, `dataclasses`, `statistics`, `copy`, `enum` (plus `__future__`, `contract`, and local pure-Python workspace modules).
- **Strictly forbidden**: `ctypes`, `cffi`, `subprocess`, `multiprocessing`, `concurrent`, `threading`, `os`, `sys`, `importlib`, `sqlite3`, `numpy`, `scipy`, `numba`, `cython`, native extensions, and dynamic execution/I/O (`eval`, `exec`, `compile`, `__import__`, `open`).
- **Contract lock**: Modifying `contract.py` fails grading immediately (`correct=false, speedup=0.0`).

## Optimization Target
- Baseline: naive `O(N^2) + O(N * M)` scan in `tasks/o1_py_spatial_join/solution.py`.
- Target: **>= 30x** geometric mean speedup across the 3 timed hidden distributions with 100% exact correctness.
- Suggested directions: adaptive multi-tier spatial hashing (separating large-radius outliers from fine-grid small entities), coarse-to-fine query grids, forward-only half-neighborhood cell pairing (zero deduplication), squared-distance pre-filtering with exact `hypot` verification, and giant-query fallback.
