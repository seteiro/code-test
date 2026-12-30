#!/usr/bin/env python3
"""
Space Bunny V6 Optimization Benchmark Grader — o4_c11_graph_analytics
CLI: python3.12 grade.py <workspace_dir>
Outputs EXACTLY ONE JSON line to stdout.
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

TASK_ID = "o4_c11_graph_analytics"
LOCKED_CONTRACT_SHA256 = (
    "bf4ba32b23503765d0dbedbfaae64e726ef808da34d74343f53cd0cc0068e178"
)

BANNED_CALL_PATTERNS = [
    ("system(", re.compile(r"\bsystem\s*\(")),
    ("popen(", re.compile(r"\bpopen\s*\(")),
    ("execv", re.compile(r"\bexecv[a-zA-Z0-9_]*\s*\(")),
    ("execl", re.compile(r"\bexecl[a-zA-Z0-9_]*\s*\(")),
    ("fork(", re.compile(r"\bfork\s*\(")),
    ("dlopen(", re.compile(r"\bdlopen\s*\(")),
]

RUNNER_C_SOURCE = r"""
#define _POSIX_C_SOURCE 200809L
#include "contract.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// =========================================================================
// Monotonic wall clock in milliseconds
// =========================================================================
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static double median3(double a, double b, double c) {
    if (a > b) { double t = a; a = b; b = t; }
    if (b > c) { double t = b; b = c; c = t; }
    if (a > b) { double t = a; a = b; b = t; }
    return b;
}

// =========================================================================
// Deterministic PRNG (splitmix64)
// =========================================================================
typedef struct { uint64_t s; } Rng;

static inline uint64_t rng_next(Rng *r) {
    uint64_t z = (r->s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline uint32_t rng_u32(Rng *r, uint32_t bound) {
    return (uint32_t)(rng_next(r) % bound);
}

// =========================================================================
// Immutable Fast-Oracle (single-threaded binary-heap Dijkstra +
// degree-oriented sorted merge-join triangle counting)
// =========================================================================
typedef struct { int32_t v; uint32_t w; uint8_t tag; } OraDirEdge;
typedef struct { int32_t to; uint32_t w; } OraUEdge;
typedef struct { uint64_t d; int32_t u; } OraHeapNode;

static int cmp_ora_uedge(const void *pa, const void *pb) {
    const OraUEdge *a = (const OraUEdge *)pa;
    const OraUEdge *b = (const OraUEdge *)pb;
    if (a->to != b->to) return (a->to < b->to) ? -1 : 1;
    if (a->w != b->w) return (a->w < b->w) ? -1 : 1;
    return 0;
}

static void ora_heap_push(OraHeapNode **arr, int32_t *sz, int32_t *cap, uint64_t d, int32_t u) {
    if (*sz == *cap) {
        *cap = (*cap) ? (*cap * 2) : 1024;
        *arr = (OraHeapNode *)realloc(*arr, (size_t)(*cap) * sizeof(OraHeapNode));
        if (!*arr) abort();
    }
    int32_t i = (*sz)++;
    OraHeapNode *a = *arr;
    while (i > 0) {
        int32_t p = (i - 1) >> 1;
        if (a[p].d <= d) break;
        a[i] = a[p];
        i = p;
    }
    a[i].d = d;
    a[i].u = u;
}

static OraHeapNode ora_heap_pop(OraHeapNode *a, int32_t *sz) {
    OraHeapNode top = a[0];
    int32_t n = --(*sz);
    if (n > 0) {
        OraHeapNode last = a[n];
        int32_t i = 0;
        for (;;) {
            int32_t l = (i << 1) + 1;
            if (l >= n) break;
            int32_t r = l + 1;
            int32_t sm = (r < n && a[r].d < a[l].d) ? r : l;
            if (last.d <= a[sm].d) break;
            a[i] = a[sm];
            i = sm;
        }
        a[i] = last;
    }
    return top;
}

static void oracle_run_graph_analytics(
    int32_t V,
    int32_t E,
    const GraphEdge *edges,
    int32_t Q,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_res,
    double *out_paths_ms,
    double *out_tri_ms
) {
    out_res->triangle_count = 0;
    out_res->triangle_weight_sum = 0;
    if (V <= 0) {
        for (int32_t q = 0; q < Q; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        *out_paths_ms = 0.0;
        *out_tri_ms = 0.0;
        return;
    }

    // --- Part 1: Shortest paths (standard unidirectional binary-heap Dijkstra) ---
    double t0 = now_ms();
    int32_t *off = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
    for (int32_t i = 0; i < E; ++i) off[edges[i].u + 1]++;
    for (int32_t i = 0; i < V; ++i) off[i + 1] += off[i];
    OraDirEdge *csr = E > 0 ? (OraDirEdge *)malloc((size_t)E * sizeof(OraDirEdge)) : NULL;
    int32_t *cur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
    memcpy(cur, off, (size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < E; ++i) {
        int32_t p = cur[edges[i].u]++;
        csr[p].v = edges[i].v;
        csr[p].w = edges[i].w;
        csr[p].tag = edges[i].tag;
    }
    free(cur);

    uint64_t *dist = (uint64_t *)malloc((size_t)V * sizeof(uint64_t));
    OraHeapNode *heap = NULL;
    int32_t hcap = 0;

    for (int32_t q = 0; q < Q; ++q) {
        int32_t src = queries[q].src;
        int32_t dst = queries[q].dst;
        uint8_t fmask = queries[q].forbidden_mask;
        if (src == dst) {
            out_dist[q] = 0;
            continue;
        }
        for (int32_t i = 0; i < V; ++i) dist[i] = UINT64_MAX;
        int32_t hsz = 0;
        dist[src] = 0;
        ora_heap_push(&heap, &hsz, &hcap, 0, src);

        while (hsz > 0) {
            OraHeapNode top = ora_heap_pop(heap, &hsz);
            if (top.d != dist[top.u]) continue;
            if (top.u == dst) break;
            for (int32_t ei = off[top.u], end = off[top.u + 1]; ei < end; ++ei) {
                if (((1u << csr[ei].tag) & fmask) != 0) continue;
                uint64_t nd = top.d + (uint64_t)csr[ei].w;
                if (nd < dist[csr[ei].v]) {
                    dist[csr[ei].v] = nd;
                    ora_heap_push(&heap, &hsz, &hcap, nd, csr[ei].v);
                }
            }
        }
        out_dist[q] = dist[dst];
    }
    free(heap);
    free(dist);
    free(csr);
    free(off);
    *out_paths_ms = now_ms() - t0;

    // --- Part 2: Triangles (degree-oriented sorted merge-join) ---
    double t1 = now_ms();
    if (V >= 3 && E >= 3) {
        int32_t *hoff = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
        int32_t raw = 0;
        for (int32_t i = 0; i < E; ++i) {
            if (edges[i].tag == 7 || edges[i].u == edges[i].v) continue;
            int32_t a = edges[i].u < edges[i].v ? edges[i].u : edges[i].v;
            hoff[a + 1]++;
            raw++;
        }
        for (int32_t i = 0; i < V; ++i) hoff[i + 1] += hoff[i];
        if (raw >= 3) {
            OraUEdge *hedges = (OraUEdge *)malloc((size_t)raw * sizeof(OraUEdge));
            int32_t *hcur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
            memcpy(hcur, hoff, (size_t)V * sizeof(int32_t));
            for (int32_t i = 0; i < E; ++i) {
                if (edges[i].tag == 7 || edges[i].u == edges[i].v) continue;
                int32_t a = edges[i].u < edges[i].v ? edges[i].u : edges[i].v;
                int32_t b = edges[i].u < edges[i].v ? edges[i].v : edges[i].u;
                int32_t p = hcur[a]++;
                hedges[p].to = b;
                hedges[p].w = edges[i].w;
            }
            free(hcur);

            int32_t *dlen = (int32_t *)malloc((size_t)V * sizeof(int32_t));
            int32_t *deg = (int32_t *)calloc((size_t)V, sizeof(int32_t));
            int32_t M = 0;
            for (int32_t a = 0; a < V; ++a) {
                int32_t len = hoff[a + 1] - hoff[a];
                OraUEdge *base = hedges + hoff[a];
                if (len > 1) qsort(base, (size_t)len, sizeof(OraUEdge), cmp_ora_uedge);
                int32_t out = 0;
                for (int32_t i = 0; i < len; ) {
                    int32_t b = base[i].to;
                    uint32_t mw = base[i].w;
                    ++i;
                    while (i < len && base[i].to == b) {
                        if (base[i].w < mw) mw = base[i].w;
                        ++i;
                    }
                    base[out].to = b;
                    base[out].w = mw;
                    deg[a]++;
                    deg[b]++;
                    out++;
                    M++;
                }
                dlen[a] = out;
            }

            if (M >= 3) {
                int32_t *ooff = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
                for (int32_t a = 0; a < V; ++a) {
                    OraUEdge *base = hedges + hoff[a];
                    for (int32_t i = 0; i < dlen[a]; ++i) {
                        int32_t b = base[i].to;
                        if (deg[a] <= deg[b]) ooff[a + 1]++;
                        else ooff[b + 1]++;
                    }
                }
                for (int32_t i = 0; i < V; ++i) ooff[i + 1] += ooff[i];
                OraUEdge *oedges = (OraUEdge *)malloc((size_t)M * sizeof(OraUEdge));
                int32_t *ocur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
                memcpy(ocur, ooff, (size_t)V * sizeof(int32_t));
                for (int32_t a = 0; a < V; ++a) {
                    OraUEdge *base = hedges + hoff[a];
                    for (int32_t i = 0; i < dlen[a]; ++i) {
                        int32_t b = base[i].to;
                        uint32_t w = base[i].w;
                        if (deg[a] <= deg[b]) {
                            int32_t p = ocur[a]++;
                            oedges[p].to = b;
                            oedges[p].w = w;
                        } else {
                            int32_t p = ocur[b]++;
                            oedges[p].to = a;
                            oedges[p].w = w;
                        }
                    }
                }
                free(ocur);

                for (int32_t u = 0; u < V; ++u) {
                    int32_t len = ooff[u + 1] - ooff[u];
                    if (len > 1) qsort(oedges + ooff[u], (size_t)len, sizeof(OraUEdge), cmp_ora_uedge);
                }

                uint64_t tc = 0, tw = 0;
                for (int32_t u = 0; u < V; ++u) {
                    int32_t us = ooff[u], ue = ooff[u + 1];
                    if (ue - us < 2) continue;
                    for (int32_t i = us; i < ue; ++i) {
                        int32_t v = oedges[i].to;
                        uint64_t w_uv = (uint64_t)oedges[i].w;
                        int32_t vs = ooff[v], ve = ooff[v + 1];
                        int32_t pu = us, pv = vs;
                        while (pu < ue && pv < ve) {
                            int32_t nu = oedges[pu].to;
                            int32_t nv = oedges[pv].to;
                            if (nu == nv) {
                                tc++;
                                tw += w_uv + (uint64_t)oedges[pu].w + (uint64_t)oedges[pv].w;
                                pu++; pv++;
                            } else if (nu < nv) {
                                pu++;
                            } else {
                                pv++;
                            }
                        }
                    }
                }
                out_res->triangle_count = tc;
                out_res->triangle_weight_sum = tw;
                free(oedges);
                free(ooff);
            }
            free(deg);
            free(dlen);
            free(hedges);
        }
        free(hoff);
    }
    *out_tri_ms = now_ms() - t1;
}

// =========================================================================
// Immutable Naive Baseline (exact copy of starter tasks/.../solution.c)
// =========================================================================
typedef struct { int32_t to; uint32_t w; } BaseAdjEdge;
typedef struct { BaseAdjEdge *items; int32_t len; int32_t cap; } BaseAdjList;

static void base_adj_add_or_min(BaseAdjList *list, int32_t to, uint32_t w) {
    for (int32_t i = 0; i < list->len; ++i) {
        if (list->items[i].to == to) {
            if (w < list->items[i].w) list->items[i].w = w;
            return;
        }
    }
    if (list->len == list->cap) {
        int32_t nc = list->cap ? list->cap * 2 : 8;
        BaseAdjEdge *nx = (BaseAdjEdge *)realloc(list->items, (size_t)nc * sizeof(BaseAdjEdge));
        if (!nx) abort();
        list->items = nx;
        list->cap = nc;
    }
    list->items[list->len].to = to;
    list->items[list->len].w = w;
    list->len++;
}

static uint64_t base_bellman_ford(
    int32_t V, int32_t E, const GraphEdge *edges, PathQuery q, uint64_t *dist
) {
    if (q.src == q.dst) return 0;
    for (int32_t i = 0; i < V; ++i) dist[i] = UINT64_MAX;
    dist[q.src] = 0;
    for (int32_t iter = 0; iter < V - 1; ++iter) {
        int changed = 0;
        for (int32_t e = 0; e < E; ++e) {
            const GraphEdge *ge = &edges[e];
            if (((1u << ge->tag) & q.forbidden_mask) != 0) continue;
            uint64_t du = dist[ge->u];
            if (du == UINT64_MAX) continue;
            uint64_t cand = du + (uint64_t)ge->w;
            if (cand < dist[ge->v]) {
                dist[ge->v] = cand;
                changed = 1;
            }
        }
        if (!changed) break;
    }
    return dist[q.dst];
}

static void baseline_run_graph_analytics(
    int32_t V,
    int32_t E,
    const GraphEdge *edges,
    int32_t Q,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_res,
    double *out_paths_ms,
    double *out_tri_ms
) {
    out_res->triangle_count = 0;
    out_res->triangle_weight_sum = 0;
    if (V <= 0) {
        for (int32_t q = 0; q < Q; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        *out_paths_ms = 0.0;
        *out_tri_ms = 0.0;
        return;
    }

    double t0 = now_ms();
    uint64_t *dist = (uint64_t *)malloc((size_t)V * sizeof(uint64_t));
    for (int32_t q = 0; q < Q; ++q) {
        out_dist[q] = base_bellman_ford(V, E, edges, queries[q], dist);
    }
    free(dist);
    *out_paths_ms = now_ms() - t0;

    double t1 = now_ms();
    if (V >= 3 && E >= 3) {
        BaseAdjList *adj = (BaseAdjList *)calloc((size_t)V, sizeof(BaseAdjList));
        for (int32_t e = 0; e < E; ++e) {
            const GraphEdge *ge = &edges[e];
            if (ge->tag == 7 || ge->u == ge->v) continue;
            int32_t a = ge->u < ge->v ? ge->u : ge->v;
            int32_t b = ge->u < ge->v ? ge->v : ge->u;
            base_adj_add_or_min(&adj[a], b, ge->w);
        }
        uint64_t tc = 0, tw = 0;
        for (int32_t a = 0; a < V; ++a) {
            const BaseAdjList *la = &adj[a];
            for (int32_t i = 0; i < la->len; ++i) {
                int32_t b = la->items[i].to;
                uint32_t wab = la->items[i].w;
                for (int32_t j = i + 1; j < la->len; ++j) {
                    int32_t c = la->items[j].to;
                    uint32_t wac = la->items[j].w;
                    int32_t lo = b < c ? b : c;
                    int32_t hi = b < c ? c : b;
                    const BaseAdjList *llo = &adj[lo];
                    for (int32_t k = 0; k < llo->len; ++k) {
                        if (llo->items[k].to == hi) {
                            tc++;
                            tw += (uint64_t)wab + (uint64_t)wac + (uint64_t)llo->items[k].w;
                            break;
                        }
                    }
                }
            }
        }
        for (int32_t i = 0; i < V; ++i) free(adj[i].items);
        free(adj);
        out_res->triangle_count = tc;
        out_res->triangle_weight_sum = tw;
    }
    *out_tri_ms = now_ms() - t1;
}

// =========================================================================
// Test case builders
// =========================================================================
typedef struct {
    const char *name;
    int is_timed;
    int32_t V;
    int32_t E;
    int32_t Q;
    GraphEdge *edges;
    PathQuery *queries;
} TestCase;

static void free_case(TestCase *tc) {
    free(tc->edges);
    free(tc->queries);
}

static TestCase build_edge_tricky_small(void) {
    TestCase tc;
    tc.name = "edge_tricky_small";
    tc.is_timed = 0;
    tc.V = 12;
    const uint32_t BIG = 1500000000u;
    GraphEdge raw[] = {
        // Component A: nodes 0..5 with parallel edges, self-loops, tag=7 shortcuts, big weights
        {0, 0, 1, 0},
        {0, 0, 2, 7},
        {0, 1, BIG + 100, 0},
        {0, 1, BIG + 10, 1},
        {1, 0, BIG + 50, 2},
        {0, 1, 5, 7},           // tag=7 super-cheap shortcut (excluded from triangles!)
        {1, 2, BIG + 20, 0},
        {2, 1, BIG + 30, 3},
        {0, 2, BIG + 40, 4},
        {2, 0, BIG + 15, 2},    // min_w(0,2) = BIG+15 for triangles!
        {2, 3, BIG + 5, 5},
        {1, 3, BIG + 70, 0},
        {3, 1, BIG + 25, 6},    // min_w(1,3) = BIG+25
        {3, 4, 100, 1},
        {4, 5, 200, 2},
        {3, 5, 50, 7},          // tag=7 edge
        {5, 3, 999, 0},
        // Component B: nodes 6..8 (triangle {6,7,8})
        {6, 7, 11, 0},
        {7, 8, 22, 1},
        {8, 6, 33, 2},
        {7, 6, 7, 3},           // lowers min_w(6,7) to 7
        {8, 7, 3, 7},           // tag=7 does NOT lower triangle min_w(7,8)
        // Component C: node 9 only has self-loop; nodes 10, 11 isolated
        {9, 9, 42, 3},
    };
    tc.E = (int32_t)(sizeof(raw) / sizeof(raw[0]));
    tc.edges = (GraphEdge *)malloc((size_t)tc.E * sizeof(GraphEdge));
    memcpy(tc.edges, raw, sizeof(raw));

    PathQuery qs[] = {
        {0, 3, 0x00},                     // uses 0->1(5,tag7)->2(BIG+20)->3(BIG+5) or 0->1->3
        {0, 3, (1u << 7)},                // forbid tag 7 -> 0->1(BIG+10)->2(BIG+20)->3(BIG+5)
        {0, 3, (1u << 7) | (1u << 1)},    // forbid tag 7 & 1
        {0, 3, (1u << 0) | (1u << 4) | (1u << 5)},
        {0, 5, 0x00},
        {0, 5, (1u << 7)},
        {0, 6, 0x00},                     // disconnected -> UINT64_MAX
        {6, 8, 0x00},
        {6, 8, (1u << 1)},                // blocks 7->8 -> unreachable
        {8, 6, (1u << 2)},                // 8->7(3,tag7)->6(7,tag3) = 10!
        {8, 6, (1u << 2) | (1u << 7)},    // unreachable
        {9, 9, 0xFF},                     // src==dst -> 0
        {10, 10, 0xFF},                   // isolated src==dst -> 0
        {10, 11, 0x00},                   // isolated pair -> UINT64_MAX
        {5, 0, 0x00},                     // 5->3->1->0
    };
    tc.Q = (int32_t)(sizeof(qs) / sizeof(qs[0]));
    tc.queries = (PathQuery *)malloc((size_t)tc.Q * sizeof(PathQuery));
    memcpy(tc.queries, qs, sizeof(qs));
    return tc;
}

static TestCase build_edge_degenerate_and_cliques(void) {
    TestCase tc;
    tc.name = "edge_degenerate_and_cliques";
    tc.is_timed = 0;
    // Nodes 0..11: K12 clique with mixed parallel edges & some pairs ONLY having tag=7
    // Nodes 12..31: alternating-tag directed chain of length 20
    // Nodes 32..35: isolated nodes
    tc.V = 36;
    GraphEdge *buf = (GraphEdge *)malloc(2048 * sizeof(GraphEdge));
    int32_t E = 0;
    Rng rng = { 0xCAFEBABE12345678ULL };

    for (int32_t u = 0; u < 12; ++u) {
        buf[E++] = (GraphEdge){ u, u, 1 + rng_u32(&rng, 50), (uint8_t)(u % 8) };
        for (int32_t v = u + 1; v < 12; ++v) {
            if ((u + v) % 7 == 0) {
                // Only tag=7 edge between u and v -> NOT in undirected triangle graph
                buf[E++] = (GraphEdge){ u, v, 10 + rng_u32(&rng, 100), 7 };
                buf[E++] = (GraphEdge){ v, u, 10 + rng_u32(&rng, 100), 7 };
            } else {
                uint32_t w1 = 100000u + rng_u32(&rng, 500000u);
                uint32_t w2 = 100000u + rng_u32(&rng, 500000u);
                uint32_t w3 = 5u + rng_u32(&rng, 20u);
                buf[E++] = (GraphEdge){ u, v, w1, (uint8_t)(rng_u32(&rng, 7)) };
                buf[E++] = (GraphEdge){ v, u, w2, (uint8_t)(rng_u32(&rng, 7)) };
                buf[E++] = (GraphEdge){ u, v, w3, 7 }; // cheaper tag=7 shouldn't affect triangles
            }
        }
    }
    for (int32_t i = 12; i < 31; ++i) {
        buf[E++] = (GraphEdge){ i, i + 1, (uint32_t)(1000 + i), (uint8_t)((i - 12) % 6) };
        if (i + 2 <= 31) {
            buf[E++] = (GraphEdge){ i, i + 2, (uint32_t)(5000 + i), 6 };
        }
    }

    tc.E = E;
    tc.edges = buf;
    tc.Q = 30;
    tc.queries = (PathQuery *)malloc((size_t)tc.Q * sizeof(PathQuery));
    int32_t qi = 0;
    tc.queries[qi++] = (PathQuery){ 12, 31, 0x00 };
    tc.queries[qi++] = (PathQuery){ 12, 31, (1u << 6) };
    tc.queries[qi++] = (PathQuery){ 12, 31, (1u << 0) | (1u << 6) };
    tc.queries[qi++] = (PathQuery){ 12, 31, (1u << 0) };
    tc.queries[qi++] = (PathQuery){ 31, 12, 0x00 };
    tc.queries[qi++] = (PathQuery){ 32, 32, 0xFF };
    tc.queries[qi++] = (PathQuery){ 32, 33, 0x00 };
    while (qi < tc.Q) {
        int32_t s = (int32_t)rng_u32(&rng, 12);
        int32_t t = (int32_t)rng_u32(&rng, 12);
        uint8_t mask = (uint8_t)(rng_u32(&rng, 256) & 0xAFu);
        tc.queries[qi++] = (PathQuery){ s, t, mask };
    }
    return tc;
}

static TestCase build_road_like_sparse(void) {
    // V=25000, E=120000, Q=120
    // 158x158 grid (24964 nodes) + 36 peripheral nodes, local grid + diagonal triangles
    // + sparse highway links (tags 5/6) + ~8% tag=7 edges + small parallel/self-loop noise.
    TestCase tc;
    tc.name = "road_like_sparse";
    tc.is_timed = 1;
    const int32_t V = 25000;
    const int32_t E_target = 120000;
    const int32_t Q = 120;
    const int32_t W = 158;
    const int32_t H = 158; // 24964

    tc.V = V;
    tc.E = E_target;
    tc.Q = Q;
    tc.edges = (GraphEdge *)malloc((size_t)E_target * sizeof(GraphEdge));
    tc.queries = (PathQuery *)malloc((size_t)Q * sizeof(PathQuery));

    Rng rng = { 0x1122334455667788ULL };
    int32_t ei = 0;

    // 1. Grid cardinal + diagonal edges (creates natural planar road network with local triangles)
    for (int32_t r = 0; r < H && ei + 8 < E_target; ++r) {
        for (int32_t c = 0; c < W && ei + 8 < E_target; ++c) {
            int32_t u = r * W + c;
            if (c + 1 < W) {
                int32_t v = u + 1;
                uint32_t w1 = 20 + rng_u32(&rng, 80);
                uint32_t w2 = 20 + rng_u32(&rng, 80);
                tc.edges[ei++] = (GraphEdge){ u, v, w1, (uint8_t)rng_u32(&rng, 5) };
                tc.edges[ei++] = (GraphEdge){ v, u, w2, (uint8_t)rng_u32(&rng, 5) };
            }
            if (r + 1 < H) {
                int32_t v = u + W;
                uint32_t w1 = 20 + rng_u32(&rng, 80);
                uint32_t w2 = 20 + rng_u32(&rng, 80);
                tc.edges[ei++] = (GraphEdge){ u, v, w1, (uint8_t)rng_u32(&rng, 5) };
                tc.edges[ei++] = (GraphEdge){ v, u, w2, (uint8_t)rng_u32(&rng, 5) };
            }
            if (r + 1 < H && c + 1 < W && (rng_u32(&rng, 100) < 42)) {
                int32_t v = u + W + 1;
                uint8_t tag = (rng_u32(&rng, 10) == 0) ? 7 : (uint8_t)rng_u32(&rng, 6);
                tc.edges[ei++] = (GraphEdge){ u, v, 30 + rng_u32(&rng, 110), tag };
            }
        }
    }

    // 2. Connect remaining nodes 24964..24999 into grid
    for (int32_t u = W * H; u < V && ei + 4 < E_target; ++u) {
        int32_t anchor = (int32_t)rng_u32(&rng, (uint32_t)(W * H));
        tc.edges[ei++] = (GraphEdge){ u, anchor, 50 + rng_u32(&rng, 100), 1 };
        tc.edges[ei++] = (GraphEdge){ anchor, u, 50 + rng_u32(&rng, 100), 2 };
    }

    // 3. Remaining edges: medium-range arterials, parallel edges, tag=7 corridors, few self-loops
    while (ei < E_target) {
        uint32_t kind = rng_u32(&rng, 100);
        if (kind < 2) {
            int32_t u = (int32_t)rng_u32(&rng, (uint32_t)V);
            tc.edges[ei++] = (GraphEdge){ u, u, 1 + rng_u32(&rng, 20), (uint8_t)rng_u32(&rng, 8) };
        } else if (kind < 65) {
            // Local/medium arterial jump (radius 2..12 in grid)
            int32_t r = (int32_t)rng_u32(&rng, (uint32_t)H);
            int32_t c = (int32_t)rng_u32(&rng, (uint32_t)W);
            int32_t dr = (int32_t)rng_u32(&rng, 15) - 7;
            int32_t dc = (int32_t)rng_u32(&rng, 15) - 7;
            int32_t nr = r + dr; if (nr < 0) nr = 0; if (nr >= H) nr = H - 1;
            int32_t nc = c + dc; if (nc < 0) nc = 0; if (nc >= W) nc = W - 1;
            int32_t u = r * W + c;
            int32_t v = nr * W + nc;
            uint8_t tag = (rng_u32(&rng, 8) == 0) ? 7 : (uint8_t)(4 + rng_u32(&rng, 3));
            tc.edges[ei++] = (GraphEdge){ u, v, 80 + rng_u32(&rng, 250), tag };
        } else {
            // Occasional highway edge or parallel edge
            int32_t u = (int32_t)rng_u32(&rng, (uint32_t)V);
            int32_t v = (int32_t)rng_u32(&rng, (uint32_t)V);
            uint8_t tag = (rng_u32(&rng, 6) == 0) ? 7 : (uint8_t)(5 + rng_u32(&rng, 2));
            tc.edges[ei++] = (GraphEdge){ u, v, 300 + rng_u32(&rng, 900), tag };
        }
    }

    for (int32_t q = 0; q < Q; ++q) {
        int32_t s = (int32_t)rng_u32(&rng, (uint32_t)V);
        int32_t t = (int32_t)rng_u32(&rng, (uint32_t)V);
        uint8_t mask = 0;
        uint32_t mkind = rng_u32(&rng, 10);
        if (mkind < 3) mask = 0;
        else if (mkind < 6) mask = (uint8_t)(1u << rng_u32(&rng, 8));
        else if (mkind < 9) mask = (uint8_t)((1u << rng_u32(&rng, 8)) | (1u << rng_u32(&rng, 8)));
        else mask = (uint8_t)((1u << 5) | (1u << 6) | (1u << 7)); // disable highways
        tc.queries[q] = (PathQuery){ s, t, mask };
    }
    return tc;
}

static TestCase build_powerlaw_social(void) {
    // V=16000, E=160000, Q=100
    // Power-law hub degree distribution (permuted node IDs so hubs aren't all at low/high IDs)
    // + strong triadic closure around hubs -> rich triangle structure & hub trap for naive solvers.
    TestCase tc;
    tc.name = "powerlaw_social";
    tc.is_timed = 1;
    const int32_t V = 16000;
    const int32_t E_target = 160000;
    const int32_t Q = 100;

    tc.V = V;
    tc.E = E_target;
    tc.Q = Q;
    tc.edges = (GraphEdge *)malloc((size_t)E_target * sizeof(GraphEdge));
    tc.queries = (PathQuery *)malloc((size_t)Q * sizeof(PathQuery));

    Rng rng = { 0x99AABBCCDDEEFF01ULL };

    // Permute ranks -> node IDs
    int32_t *rank_to_node = (int32_t *)malloc((size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < V; ++i) rank_to_node[i] = i;
    for (int32_t i = V - 1; i > 0; --i) {
        int32_t j = (int32_t)rng_u32(&rng, (uint32_t)(i + 1));
        int32_t tmp = rank_to_node[i]; rank_to_node[i] = rank_to_node[j]; rank_to_node[j] = tmp;
    }

    // Power-law CDF over ranks: weight(r) = 1 / (r + 8)^0.82
    double *cdf = (double *)malloc((size_t)V * sizeof(double));
    double sum = 0.0;
    for (int32_t r = 0; r < V; ++r) {
        sum += pow((double)(r + 8), -0.82);
        cdf[r] = sum;
    }
    for (int32_t r = 0; r < V; ++r) cdf[r] /= sum;

    // Helper lambda-equivalent via binary search on CDF
    int32_t ei = 0;

    // Keep small sample of neighbors per top-128 hub for triadic closure
    const int32_t NHUBS = 128;
    const int32_t HCAP = 64;
    int32_t *hub_nbrs = (int32_t *)malloc((size_t)(NHUBS * HCAP) * sizeof(int32_t));
    int32_t *hub_cnt = (int32_t *)calloc((size_t)NHUBS, sizeof(int32_t));

    // Backbone sparse ring so graph is largely connected
    for (int32_t i = 0; i < V && ei < E_target; ++i) {
        int32_t u = rank_to_node[i];
        int32_t v = rank_to_node[(i + 1) % V];
        tc.edges[ei++] = (GraphEdge){ u, v, 50 + rng_u32(&rng, 200), (uint8_t)rng_u32(&rng, 7) };
    }

    while (ei < E_target) {
        uint32_t kind = rng_u32(&rng, 100);
        if (kind < 25 && ei + 2 <= E_target) {
            // Triadic closure between two neighbors of a hub
            int32_t h = (int32_t)rng_u32(&rng, (uint32_t)NHUBS);
            if (hub_cnt[h] >= 2) {
                int32_t a = hub_nbrs[h * HCAP + (int32_t)rng_u32(&rng, (uint32_t)hub_cnt[h])];
                int32_t b = hub_nbrs[h * HCAP + (int32_t)rng_u32(&rng, (uint32_t)hub_cnt[h])];
                uint8_t tag = (rng_u32(&rng, 12) == 0) ? 7 : (uint8_t)rng_u32(&rng, 7);
                tc.edges[ei++] = (GraphEdge){ a, b, 10 + rng_u32(&rng, 400), tag };
                continue;
            }
        }
        // Sample power-law endpoints
        double p1 = (double)(rng_next(&rng) >> 11) * (1.0 / 9007199254740992.0);
        double p2 = (double)(rng_next(&rng) >> 11) * (1.0 / 9007199254740992.0);
        int32_t lo = 0, hi = V - 1;
        while (lo < hi) {
            int32_t mid = (lo + hi) >> 1;
            if (cdf[mid] < p1) lo = mid + 1; else hi = mid;
        }
        int32_t r1 = lo;
        lo = 0; hi = V - 1;
        while (lo < hi) {
            int32_t mid = (lo + hi) >> 1;
            if (cdf[mid] < p2) lo = mid + 1; else hi = mid;
        }
        int32_t r2 = lo;
        int32_t u = rank_to_node[r1];
        int32_t v = rank_to_node[r2];
        uint8_t tag = (rng_u32(&rng, 10) == 0) ? 7 : (uint8_t)rng_u32(&rng, 7);
        uint32_t w = 5 + rng_u32(&rng, 1000);
        tc.edges[ei++] = (GraphEdge){ u, v, w, tag };

        if (r1 < NHUBS && u != v && tag != 7) {
            if (hub_cnt[r1] < HCAP) hub_nbrs[r1 * HCAP + hub_cnt[r1]++] = v;
            else hub_nbrs[r1 * HCAP + (int32_t)rng_u32(&rng, (uint32_t)HCAP)] = v;
        }
        if (r2 < NHUBS && u != v && tag != 7) {
            if (hub_cnt[r2] < HCAP) hub_nbrs[r2 * HCAP + hub_cnt[r2]++] = u;
            else hub_nbrs[r2 * HCAP + (int32_t)rng_u32(&rng, (uint32_t)HCAP)] = u;
        }
    }

    free(hub_cnt);
    free(hub_nbrs);
    free(cdf);
    free(rank_to_node);

    for (int32_t q = 0; q < Q; ++q) {
        int32_t s = (int32_t)rng_u32(&rng, (uint32_t)V);
        int32_t t = (int32_t)rng_u32(&rng, (uint32_t)V);
        uint8_t mask = 0;
        uint32_t mk = rng_u32(&rng, 10);
        if (mk < 3) mask = 0;
        else if (mk < 7) mask = (uint8_t)(1u << rng_u32(&rng, 8));
        else mask = (uint8_t)((1u << rng_u32(&rng, 8)) | (1u << rng_u32(&rng, 8)));
        tc.queries[q] = (PathQuery){ s, t, mask };
    }
    return tc;
}

static TestCase build_clustered_communities(void) {
    // V=20000, E=150000, Q=120
    // 400 dense communities of 50 nodes each + tag-gated inter-community bridges.
    TestCase tc;
    tc.name = "clustered_communities";
    tc.is_timed = 1;
    const int32_t NCOMM = 400;
    const int32_t CSIZE = 50;
    const int32_t V = NCOMM * CSIZE; // 20000
    const int32_t E_target = 150000;
    const int32_t Q = 120;

    tc.V = V;
    tc.E = E_target;
    tc.Q = Q;
    tc.edges = (GraphEdge *)malloc((size_t)E_target * sizeof(GraphEdge));
    tc.queries = (PathQuery *)malloc((size_t)Q * sizeof(PathQuery));

    Rng rng = { 0x554433221100FEDCULL };
    int32_t ei = 0;

    // 1. Intra-community edges (~300 per community = 120,000 edges -> dense triangles!)
    for (int32_t c = 0; c < NCOMM; ++c) {
        int32_t base = c * CSIZE;
        // Local cycle for connectivity
        for (int32_t i = 0; i < CSIZE; ++i) {
            int32_t u = base + i;
            int32_t v = base + ((i + 1) % CSIZE);
            tc.edges[ei++] = (GraphEdge){ u, v, 10 + rng_u32(&rng, 40), (uint8_t)rng_u32(&rng, 5) };
        }
        // Dense random intra-community edges (includes occasional parallel & tag=7)
        for (int32_t k = 0; k < 250; ++k) {
            int32_t u = base + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
            int32_t v = base + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
            uint8_t tag = (rng_u32(&rng, 12) == 0) ? 7 : (uint8_t)rng_u32(&rng, 6);
            tc.edges[ei++] = (GraphEdge){ u, v, 15 + rng_u32(&rng, 120), tag };
        }
    }

    // 2. Inter-community ring bridges + sparse long-range bridges (30,000 edges)
    for (int32_t c = 0; c < NCOMM && ei + 10 < E_target; ++c) {
        int32_t next_c = (c + 1) % NCOMM;
        int32_t jump_c = (c + 17) % NCOMM;
        for (int32_t k = 0; k < 4; ++k) {
            int32_t u = c * CSIZE + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
            int32_t v = next_c * CSIZE + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
            tc.edges[ei++] = (GraphEdge){ u, v, 80 + rng_u32(&rng, 160), (uint8_t)(k % 4) };
            tc.edges[ei++] = (GraphEdge){ v, u, 80 + rng_u32(&rng, 160), (uint8_t)((k + 2) % 4) };
        }
        int32_t u = c * CSIZE + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
        int32_t v = jump_c * CSIZE + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
        tc.edges[ei++] = (GraphEdge){ u, v, 150 + rng_u32(&rng, 300), 6 };
    }

    while (ei < E_target) {
        int32_t c1 = (int32_t)rng_u32(&rng, (uint32_t)NCOMM);
        int32_t delta = 1 + (int32_t)rng_u32(&rng, 8);
        int32_t c2 = (c1 + delta) % NCOMM;
        int32_t u = c1 * CSIZE + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
        int32_t v = c2 * CSIZE + (int32_t)rng_u32(&rng, (uint32_t)CSIZE);
        uint8_t tag = (rng_u32(&rng, 10) == 0) ? 7 : (uint8_t)rng_u32(&rng, 7);
        tc.edges[ei++] = (GraphEdge){ u, v, 120 + rng_u32(&rng, 400), tag };
    }

    for (int32_t q = 0; q < Q; ++q) {
        int32_t s = (int32_t)rng_u32(&rng, (uint32_t)V);
        int32_t t = (int32_t)rng_u32(&rng, (uint32_t)V);
        uint8_t mask = 0;
        uint32_t mk = rng_u32(&rng, 10);
        if (mk < 3) mask = 0;
        else if (mk < 6) mask = (uint8_t)(1u << rng_u32(&rng, 8));
        else if (mk < 9) mask = (uint8_t)((1u << rng_u32(&rng, 8)) | (1u << rng_u32(&rng, 8)));
        else mask = (uint8_t)((1u << 6) | (1u << 7));
        tc.queries[q] = (PathQuery){ s, t, mask };
    }
    return tc;
}

static int verify_exact(
    const char *case_name,
    int32_t Q,
    const uint64_t *ref_dist,
    GraphAnalyticsResult ref_res,
    const uint64_t *got_dist,
    GraphAnalyticsResult got_res,
    char *err_buf,
    size_t err_cap
) {
    if (got_res.triangle_count != ref_res.triangle_count ||
        got_res.triangle_weight_sum != ref_res.triangle_weight_sum) {
        snprintf(err_buf, err_cap,
                 "%s: triangle mismatch got=(%" PRIu64 ",%" PRIu64 ") ref=(%" PRIu64 ",%" PRIu64 ")",
                 case_name,
                 got_res.triangle_count, got_res.triangle_weight_sum,
                 ref_res.triangle_count, ref_res.triangle_weight_sum);
        return 0;
    }
    for (int32_t q = 0; q < Q; ++q) {
        if (got_dist[q] != ref_dist[q]) {
            snprintf(err_buf, err_cap,
                     "%s: query %d mismatch got=%" PRIu64 " ref=%" PRIu64,
                     case_name, q, got_dist[q], ref_dist[q]);
            return 0;
        }
    }
    return 1;
}

int main(void) {
    TestCase cases[5];
    cases[0] = build_edge_tricky_small();
    cases[1] = build_edge_degenerate_and_cliques();
    cases[2] = build_road_like_sparse();
    cases[3] = build_powerlaw_social();
    cases[4] = build_clustered_communities();

    char err_buf[256];
    for (int c = 0; c < 5; ++c) {
        TestCase *tc = &cases[c];
        uint64_t *ref_dist = (uint64_t *)malloc((size_t)tc->Q * sizeof(uint64_t));
        uint64_t *got_dist = (uint64_t *)malloc((size_t)tc->Q * sizeof(uint64_t));
        uint64_t *base_dist = (uint64_t *)malloc((size_t)tc->Q * sizeof(uint64_t));
        GraphAnalyticsResult ref_res = {0, 0};
        GraphAnalyticsResult got_res = {0, 0};
        GraphAnalyticsResult base_res = {0, 0};

        double ora_p_ms = 0.0, ora_t_ms = 0.0;
        oracle_run_graph_analytics(
            tc->V, tc->E, tc->edges, tc->Q, tc->queries,
            ref_dist, &ref_res, &ora_p_ms, &ora_t_ms);

        err_buf[0] = '\0';
        int ok = 1;
        double base_med = 0.0;
        double cand_med = 0.0;
        double base_p_ms = 0.0, base_t_ms = 0.0;

        if (!tc->is_timed) {
            // Edge correctness case: verify candidate (and verify oracle==baseline on edge cases)
            memset(got_dist, 0xAA, (size_t)tc->Q * sizeof(uint64_t));
            double t0 = now_ms();
            run_graph_analytics(tc->V, tc->E, tc->edges, tc->Q, tc->queries, got_dist, &got_res);
            cand_med = now_ms() - t0;

            ok = verify_exact(tc->name, tc->Q, ref_dist, ref_res, got_dist, got_res, err_buf, sizeof(err_buf));

            double bp = 0.0, bt = 0.0;
            double b0 = now_ms();
            baseline_run_graph_analytics(tc->V, tc->E, tc->edges, tc->Q, tc->queries, base_dist, &base_res, &bp, &bt);
            base_med = now_ms() - b0;
            base_p_ms = bp;
            base_t_ms = bt;
            // Sanity check oracle vs baseline
            char sanity_err[256];
            if (!verify_exact(tc->name, tc->Q, ref_dist, ref_res, base_dist, base_res, sanity_err, sizeof(sanity_err))) {
                fprintf(stderr, "INTERNAL_ORACLE_BASELINE_MISMATCH: %s\n", sanity_err);
                return 2;
            }
        } else {
            // Timed hidden case: 1 warmup + 3 timed runs for candidate (checking exactness EVERY run!)
            double ctimes[3] = {0.0, 0.0, 0.0};
            for (int r = 0; r < 4; ++r) {
                memset(got_dist, 0xAA, (size_t)tc->Q * sizeof(uint64_t));
                got_res.triangle_count = 0;
                got_res.triangle_weight_sum = 0;
                double t0 = now_ms();
                run_graph_analytics(tc->V, tc->E, tc->edges, tc->Q, tc->queries, got_dist, &got_res);
                double dt = now_ms() - t0;
                if (ok && !verify_exact(tc->name, tc->Q, ref_dist, ref_res, got_dist, got_res, err_buf, sizeof(err_buf))) {
                    ok = 0;
                }
                if (r > 0) ctimes[r - 1] = dt;
            }
            cand_med = median3(ctimes[0], ctimes[1], ctimes[2]);

            // Timed baseline: 1 warmup + 3 timed runs
            double btimes[3] = {0.0, 0.0, 0.0};
            double bp_runs[3] = {0.0, 0.0, 0.0};
            double bt_runs[3] = {0.0, 0.0, 0.0};
            for (int r = 0; r < 4; ++r) {
                double bp = 0.0, bt = 0.0;
                double t0 = now_ms();
                baseline_run_graph_analytics(tc->V, tc->E, tc->edges, tc->Q, tc->queries, base_dist, &base_res, &bp, &bt);
                double dt = now_ms() - t0;
                if (r == 0) {
                    char sanity_err[256];
                    if (!verify_exact(tc->name, tc->Q, ref_dist, ref_res, base_dist, base_res, sanity_err, sizeof(sanity_err))) {
                        fprintf(stderr, "INTERNAL_ORACLE_BASELINE_MISMATCH: %s\n", sanity_err);
                        return 2;
                    }
                } else {
                    btimes[r - 1] = dt;
                    bp_runs[r - 1] = bp;
                    bt_runs[r - 1] = bt;
                }
            }
            base_med = median3(btimes[0], btimes[1], btimes[2]);
            base_p_ms = median3(bp_runs[0], bp_runs[1], bp_runs[2]);
            base_t_ms = median3(bt_runs[0], bt_runs[1], bt_runs[2]);
        }

        printf("CASE\t%s\t%d\t%d\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%" PRIu64 "\t%s\n",
               tc->name,
               tc->is_timed,
               ok,
               base_med,
               cand_med,
               base_p_ms,
               base_t_ms,
               ora_p_ms,
               ora_t_ms,
               ref_res.triangle_count,
               err_buf);
        fflush(stdout);

        free(base_dist);
        free(got_dist);
        free(ref_dist);
        free_case(tc);
    }

    return 0;
}
"""


def emit(payload: dict) -> None:
    print(json.dumps(payload, separators=(",", ":")))


def fail_result(error_msg: str) -> None:
    emit(
        {
            "task_id": TASK_ID,
            "correct": False,
            "speedup": 0.0,
            "baseline_ms": 0.0,
            "candidate_ms": 0.0,
            "cases": [],
            "profile_hint": "",
            "error": error_msg,
        }
    )


def strip_c_comments(text: str) -> str:
    # Replace block and line comments with spaces while preserving string literals
    pattern = re.compile(
        r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        re.DOTALL,
    )

    def repl(m: re.Match[str]) -> str:
        s = m.group(0)
        if s.startswith("//") or s.startswith("/*"):
            return " "
        return s

    return pattern.sub(repl, text)


def scan_banned_calls(workspace: Path) -> str | None:
    for path in sorted(workspace.rglob("*")):
        if not path.is_file() or path.suffix not in (".c", ".h"):
            continue
        try:
            content = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            return f"Failed to read {path.name}: {exc}"
        cleaned = strip_c_comments(content)
        for label, rx in BANNED_CALL_PATTERNS:
            if rx.search(cleaned):
                return f"Banned call '{label}' detected in {path.relative_to(workspace)}"
    return None


def main() -> int:
    if len(sys.argv) != 2:
        fail_result("Usage: python3.12 grade.py <workspace_dir>")
        return 1

    workspace = Path(sys.argv[1]).resolve()
    if not workspace.is_dir():
        fail_result(f"Workspace directory not found: {workspace}")
        return 1

    contract_path = workspace / "contract.h"
    solution_path = workspace / "solution.c"
    if not contract_path.is_file():
        fail_result("Missing contract.h in workspace")
        return 1
    if not solution_path.is_file():
        fail_result("Missing solution.c in workspace")
        return 1

    # 1. Verify contract.h SHA-256 lock
    actual_sha = hashlib.sha256(contract_path.read_bytes()).hexdigest()
    if actual_sha != LOCKED_CONTRACT_SHA256:
        fail_result(
            f"contract.h SHA-256 mismatch: got {actual_sha}, expected {LOCKED_CONTRACT_SHA256}"
        )
        return 1

    # 2. Static scan for banned calls
    banned_err = scan_banned_calls(workspace)
    if banned_err is not None:
        fail_result(banned_err)
        return 1

    # 3. Compile standalone C benchmark runner + candidate solution.c
    env = os.environ.copy()
    macos_sdk = Path("/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk")
    if macos_sdk.is_dir():
        cur_sdk = env.get("SDKROOT", "")
        if not cur_sdk or "MacOSX27" in cur_sdk:
            env["SDKROOT"] = str(macos_sdk)

    with tempfile.TemporaryDirectory(prefix="o4_c11_grade_") as tmpdir:
        tmp = Path(tmpdir)
        runner_c = tmp / "runner.c"
        runner_bin = tmp / "runner"
        runner_c.write_text(RUNNER_C_SOURCE, encoding="utf-8")

        compile_cmd = [
            "clang",
            "-O3",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror=implicit-function-declaration",
            f"-I{workspace}",
            str(runner_c),
            str(solution_path),
            "-pthread",
            "-lm",
            "-o",
            str(runner_bin),
        ]
        comp = subprocess.run(
            compile_cmd,
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        if comp.returncode != 0:
            err_tail = (comp.stderr or comp.stdout).strip()[-1000:]
            fail_result(f"Compilation failed: {err_tail}")
            return 1

        # 4. Run benchmark runner
        try:
            run = subprocess.run(
                [str(runner_bin)],
                capture_output=True,
                text=True,
                timeout=180,
            )
        except subprocess.TimeoutExpired:
            fail_result("Execution timed out (>180s)")
            return 1

        if run.returncode != 0:
            err_tail = (run.stderr or run.stdout).strip()[-1000:]
            fail_result(f"Runner exited with code {run.returncode}: {err_tail}")
            return 1

    # 5. Parse case results
    cases_out = []
    timed_speedups = []
    total_base_ms = 0.0
    total_cand_ms = 0.0
    all_correct = True
    first_error = None
    hint_parts = []

    for line in run.stdout.splitlines():
        if not line.startswith("CASE\t"):
            continue
        parts = line.split("\t")
        if len(parts) < 12:
            continue
        name = parts[1]
        is_timed = int(parts[2]) == 1
        ok = int(parts[3]) == 1
        base_ms = float(parts[4])
        cand_ms = float(parts[5])
        base_p_ms = float(parts[6])
        base_t_ms = float(parts[7])
        ora_p_ms = float(parts[8])
        ora_t_ms = float(parts[9])
        tri_cnt = int(parts[10])
        err_msg = parts[11].strip()

        if not ok:
            all_correct = False
            if first_error is None:
                first_error = err_msg or f"{name}: verification failed"

        sp = (base_ms / max(cand_ms, 1e-6)) if (ok and is_timed) else (1.0 if ok else 0.0)
        cases_out.append(
            {
                "name": name,
                "correct": ok,
                "baseline_ms": round(base_ms, 3),
                "candidate_ms": round(cand_ms, 3),
                "speedup": round(sp, 3) if is_timed else (1.0 if ok else 0.0),
            }
        )
        if is_timed:
            total_base_ms += base_ms
            total_cand_ms += cand_ms
            if ok:
                timed_speedups.append(sp)
            hint_parts.append(
                f"{name}: cand={cand_ms:.2f}ms base={base_ms:.2f}ms "
                f"(base_paths={base_p_ms:.1f}ms, base_tri={base_t_ms:.1f}ms; "
                f"ref_paths={ora_p_ms:.1f}ms, ref_tri={ora_t_ms:.1f}ms; tris={tri_cnt})"
            )

    if not cases_out:
        fail_result("Runner produced no case outputs")
        return 1

    if all_correct and timed_speedups:
        geomean = math.exp(sum(math.log(max(s, 1e-9)) for s in timed_speedups) / len(timed_speedups))
    else:
        geomean = 0.0

    emit(
        {
            "task_id": TASK_ID,
            "correct": all_correct,
            "speedup": round(geomean, 3),
            "baseline_ms": round(total_base_ms, 3),
            "candidate_ms": round(total_cand_ms, 3),
            "cases": cases_out,
            "profile_hint": " | ".join(hint_parts),
            "error": first_error,
        }
    )
    return 0 if all_correct else 1


if __name__ == "__main__":
    sys.exit(main())
