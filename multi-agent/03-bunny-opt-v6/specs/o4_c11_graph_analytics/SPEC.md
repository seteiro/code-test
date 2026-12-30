# Task `o4_c11_graph_analytics` — Batch Shortest-Path & Triangle Motif Analytics (C11)

## Objective
Optimize `run_graph_analytics()` in `solution.c` for maximum throughput on **Apple M5 (10-core arm64)** while preserving **100% exact `uint64_t` integer outputs**.

## Locked ABI (`contract.h` — SHA-256 locked, DO NOT MODIFY)
```c
void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
);
```

## Exact Semantics
Given a directed weighted multigraph `G = (V, E)` with `V = num_nodes`, `E = num_edges`, edge weights `w > 0`, and edge tags `tag` in `0..7`:

1. **Batch Directed Shortest-Path Queries (`out_dist[0..num_queries-1]`)**:
   - For query `q = (src, dst, forbidden_mask)`:
     - A directed edge `e = (u -> v, w, tag)` is usable iff `((1u << e.tag) & forbidden_mask) == 0`.
     - Note: edges with `tag == 7` ARE usable for path queries unless bit 7 (`0x80`) is set in `forbidden_mask`.
     - Parallel directed edges `(u -> v)` are permitted; shortest paths naturally use the minimum-weight allowed edge.
     - If `src == dst`, distance is always `0` (even when `forbidden_mask == 0xFF` or node has no edges).
     - If `dst` is unreachable from `src` under `forbidden_mask`, output `UINT64_MAX`.
   - Distances are exact 64-bit unsigned sums of positive `uint32_t` weights.

2. **Undirected Simple Triangle Motif Statistics (`*out_result`)**:
   - Filter to active edges with `tag != 7` and `u != v` (ignore self-loops).
   - Project each active edge `(u, v, w)` to unordered pair `{min(u, v), max(u, v)}`.
   - Collapse parallel and antiparallel active edges between the same unordered pair `{x, y}` into one simple undirected edge with weight `min_w(x, y)`.
   - `triangle_count`: exact count of unique unordered triples `{a, b, c}` (`a < b < c`) where `{a, b}`, `{b, c}`, and `{a, c}` all exist in the projected simple graph.
   - `triangle_weight_sum`: exact sum over all unique unordered triangles `{a, b, c}` of `(uint64_t)min_w(a, b) + (uint64_t)min_w(b, c) + (uint64_t)min_w(a, c)`.

## Hidden Benchmark Profile
Evaluation runs 2 correctness edge suites (disconnected graphs, self-loops, parallel edges with mixed tags/weights, `forbidden_mask` traps, 64-bit weight sums, dense cliques) plus 3 timed topologies:
- `road_like_sparse`: ~25k nodes, ~120k edges, ~120 queries (large diameter, local planar triangles + highways).
- `powerlaw_social`: ~16k nodes, ~160k edges, ~100 queries (heavy-tail hub nodes, triadic clustering, short paths).
- `clustered_communities`: ~20k nodes, ~150k edges, ~120 queries (dense communities + tag-gated inter-cluster bridges).

## Target, Build & Rules
- Target: Apple M5 arm64 (10 cores: 4P + 6E).
- Build: `clang -O3 -std=c11 -pthread -lm` (pure C11, POSIX `pthread`, Apple/ARM NEON intrinsics `<arm_neon.h>` allowed).
- Forbidden: modifying `contract.h`, external processes/libraries (`system`, `popen`, `exec*`, `fork`, `dlopen`), or hardcoding inputs.
- Verify locally with `./public_check.sh` (must print `PUBLIC_CHECK_OK`).
