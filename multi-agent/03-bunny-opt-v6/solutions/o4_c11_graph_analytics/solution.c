#include "contract.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Compact 8-byte CSR edge for directed shortest-path queries
// When num_nodes <= 0x00FFFFFF (16.7M), v_mask packs (1u << tag) in bits 24..31
// and vertex id v in bits 0..23 so tag filtering is a single bitwise AND.
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t v_mask;
    uint32_t w;
} DirEdge8;

typedef struct {
    int32_t v;
    uint32_t w;
    uint8_t tag;
} DirEdgeWide;

typedef struct {
    int32_t to;
    uint32_t w;
} UndirEdge;

// 32-byte aligned per-vertex bidirectional Dijkstra state:
// both forward and backward distances, generation stamps, and heap positions
// share ONE single half-cache-line.
typedef struct {
    uint64_t dist_f;
    uint64_t dist_b;
    uint32_t gen_f;
    uint32_t gen_b;
    int32_t pos_f;
    int32_t pos_b;
} BiNode;

typedef struct {
    uint64_t dist;
    int32_t node;
    uint32_t _pad;
} HeapItem;

typedef struct {
    HeapItem *data;
    int32_t size;
    int32_t cap;
} Heap4;

static inline void heap4_init(Heap4 *h, int32_t init_cap) {
    h->data = (HeapItem *)malloc((size_t)init_cap * sizeof(HeapItem));
    if (!h->data) abort();
    h->size = 0;
    h->cap = init_cap;
}

static inline void heap4_free(Heap4 *h) {
    free(h->data);
    h->data = NULL;
    h->size = 0;
    h->cap = 0;
}

static inline void heap4_sift_up_f(Heap4 *h, BiNode *nodes, int32_t i, uint64_t dist, int32_t node) {
    HeapItem *d = h->data;
    while (i > 0) {
        int32_t p = (i - 1) >> 2;
        if (d[p].dist <= dist) break;
        d[i] = d[p];
        nodes[d[i].node].pos_f = i;
        i = p;
    }
    d[i].dist = dist;
    d[i].node = node;
    nodes[node].pos_f = i;
}

static inline void heap4_push_f(Heap4 *h, BiNode *nodes, uint64_t dist, int32_t node) {
    if (__builtin_expect(h->size == h->cap, 0)) {
        int32_t new_cap = h->cap * 2;
        HeapItem *nd = (HeapItem *)realloc(h->data, (size_t)new_cap * sizeof(HeapItem));
        if (!nd) abort();
        h->data = nd;
        h->cap = new_cap;
    }
    int32_t i = h->size++;
    heap4_sift_up_f(h, nodes, i, dist, node);
}

static inline HeapItem heap4_pop_f(Heap4 *h, BiNode *nodes) {
    HeapItem *d = h->data;
    HeapItem top = d[0];
    nodes[top.node].pos_f = -1;
    int32_t n = --h->size;
    if (n > 0) {
        HeapItem last = d[n];
        uint64_t ldist = last.dist;
        int32_t i = 0;
        for (;;) {
            int32_t c = (i << 2) + 1;
            if (c >= n) break;
            int32_t best = c;
            uint64_t bdist = d[c].dist;
            int32_t end = c + 4;
            if (end > n) end = n;
            for (int32_t k = c + 1; k < end; ++k) {
                if (d[k].dist < bdist) {
                    bdist = d[k].dist;
                    best = k;
                }
            }
            if (ldist <= bdist) break;
            d[i] = d[best];
            nodes[d[i].node].pos_f = i;
            i = best;
        }
        d[i] = last;
        nodes[last.node].pos_f = i;
    }
    return top;
}

static inline void heap4_sift_up_b(Heap4 *h, BiNode *nodes, int32_t i, uint64_t dist, int32_t node) {
    HeapItem *d = h->data;
    while (i > 0) {
        int32_t p = (i - 1) >> 2;
        if (d[p].dist <= dist) break;
        d[i] = d[p];
        nodes[d[i].node].pos_b = i;
        i = p;
    }
    d[i].dist = dist;
    d[i].node = node;
    nodes[node].pos_b = i;
}

static inline void heap4_push_b(Heap4 *h, BiNode *nodes, uint64_t dist, int32_t node) {
    if (__builtin_expect(h->size == h->cap, 0)) {
        int32_t new_cap = h->cap * 2;
        HeapItem *nd = (HeapItem *)realloc(h->data, (size_t)new_cap * sizeof(HeapItem));
        if (!nd) abort();
        h->data = nd;
        h->cap = new_cap;
    }
    int32_t i = h->size++;
    heap4_sift_up_b(h, nodes, i, dist, node);
}

static inline HeapItem heap4_pop_b(Heap4 *h, BiNode *nodes) {
    HeapItem *d = h->data;
    HeapItem top = d[0];
    nodes[top.node].pos_b = -1;
    int32_t n = --h->size;
    if (n > 0) {
        HeapItem last = d[n];
        uint64_t ldist = last.dist;
        int32_t i = 0;
        for (;;) {
            int32_t c = (i << 2) + 1;
            if (c >= n) break;
            int32_t best = c;
            uint64_t bdist = d[c].dist;
            int32_t end = c + 4;
            if (end > n) end = n;
            for (int32_t k = c + 1; k < end; ++k) {
                if (d[k].dist < bdist) {
                    bdist = d[k].dist;
                    best = k;
                }
            }
            if (ldist <= bdist) break;
            d[i] = d[best];
            nodes[d[i].node].pos_b = i;
            i = best;
        }
        d[i] = last;
        nodes[last.node].pos_b = i;
    }
    return top;
}

// ---------------------------------------------------------------------------
// Fast hybrid sort for UndirEdge by (to, w) for deduplication
// ---------------------------------------------------------------------------
static inline void sort_undir_insertion(UndirEdge *a, int32_t n) {
    for (int32_t i = 1; i < n; ++i) {
        UndirEdge key = a[i];
        int32_t j = i - 1;
        while (j >= 0 && (a[j].to > key.to || (a[j].to == key.to && a[j].w > key.w))) {
            a[j + 1] = a[j];
            --j;
        }
        a[j + 1] = key;
    }
}

static void sort_undir_qsort(UndirEdge *a, int32_t lo, int32_t hi) {
    while (hi - lo > 24) {
        int32_t mid = lo + ((hi - lo) >> 1);
        // Median-of-three pivot
        if (a[mid].to < a[lo].to) { UndirEdge t = a[lo]; a[lo] = a[mid]; a[mid] = t; }
        if (a[hi].to < a[lo].to)  { UndirEdge t = a[lo]; a[lo] = a[hi];  a[hi] = t; }
        if (a[hi].to < a[mid].to) { UndirEdge t = a[mid]; a[mid] = a[hi]; a[hi] = t; }
        int32_t pivot = a[mid].to;
        int32_t i = lo, j = hi;
        for (;;) {
            while (a[i].to < pivot) ++i;
            while (a[j].to > pivot) --j;
            if (i >= j) break;
            UndirEdge t = a[i]; a[i] = a[j]; a[j] = t;
            ++i; --j;
        }
        if (j - lo < hi - j) {
            sort_undir_qsort(a, lo, j);
            lo = j + 1;
        } else {
            sort_undir_qsort(a, j + 1, hi);
            hi = j;
        }
    }
    if (hi > lo) {
        sort_undir_insertion(a + lo, hi - lo + 1);
    }
}

static inline int32_t dedup_undir_list(UndirEdge *a, int32_t n) {
    if (n <= 1) return n;
    if (n == 2) {
        if (a[0].to == a[1].to) {
            if (a[1].w < a[0].w) a[0].w = a[1].w;
            return 1;
        }
        if (a[0].to > a[1].to) {
            UndirEdge t = a[0]; a[0] = a[1]; a[1] = t;
        }
        return 2;
    }
    if (n <= 24) {
        sort_undir_insertion(a, n);
    } else {
        sort_undir_qsort(a, 0, n - 1);
    }
    int32_t out = 0;
    for (int32_t i = 0; i < n; ) {
        int32_t to = a[i].to;
        uint32_t min_w = a[i].w;
        ++i;
        while (i < n && a[i].to == to) {
            if (a[i].w < min_w) min_w = a[i].w;
            ++i;
        }
        a[out].to = to;
        a[out].w = min_w;
        ++out;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Shared parallel execution context
// ---------------------------------------------------------------------------
typedef struct {
    int32_t num_nodes;
    int32_t num_queries;
    int use_packed8;

    // Directed forward & reverse CSR
    const int32_t *fwd_off;
    const int32_t *rev_off;
    const DirEdge8 *fwd_e8;
    const DirEdge8 *rev_e8;
    const DirEdgeWide *fwd_ew;
    const DirEdgeWide *rev_ew;

    // Oriented simple DAG CSR for triangles
    const int32_t *ooff;
    const UndirEdge *oedges;
    int use_mark_table;

    // Queries & outputs
    const PathQuery *queries;
    uint64_t *out_dist;

    // Atomic work queues (no barrier needed between triangle & query phases!)
    atomic_int next_tri_node;
    atomic_int next_query;

    // Per-thread triangle accumulators (padded to avoid false sharing)
    uint64_t tri_counts[16][8];
    uint64_t tri_wsums[16][8];
} SharedCtx;

typedef struct {
    SharedCtx *ctx;
    int tid;
} WorkerArg;

static inline uint64_t bidir_dijkstra_packed8(
    const SharedCtx *ctx,
    PathQuery q,
    BiNode *nodes,
    uint32_t *gen_ptr,
    Heap4 *hf,
    Heap4 *hb
) {
    int32_t src = q.src;
    int32_t dst = q.dst;
    if (src == dst) return 0;

    const int32_t *fwd_off = ctx->fwd_off;
    const int32_t *rev_off = ctx->rev_off;
    if (fwd_off[src] == fwd_off[src + 1] || rev_off[dst] == rev_off[dst + 1]) {
        return UINT64_MAX;
    }

    const DirEdge8 *fwd_e = ctx->fwd_e8;
    const DirEdge8 *rev_e = ctx->rev_e8;
    uint32_t fmask_hi = ((uint32_t)q.forbidden_mask) << 24;

    uint32_t g = ++(*gen_ptr);
    if (__builtin_expect(g == 0, 0)) {
        memset(nodes, 0, (size_t)ctx->num_nodes * sizeof(BiNode));
        g = 1;
        *gen_ptr = 1;
    }

    hf->size = 0;
    hb->size = 0;

    nodes[src].gen_f = g;
    nodes[src].dist_f = 0;
    heap4_push_f(hf, nodes, 0, src);

    nodes[dst].gen_b = g;
    nodes[dst].dist_b = 0;
    heap4_push_b(hb, nodes, 0, dst);

    uint64_t best = UINT64_MAX;

    while (hf->size > 0 && hb->size > 0) {
        uint64_t top_f = hf->data[0].dist;
        uint64_t top_b = hb->data[0].dist;
        if (top_f >= best || top_b >= best - top_f) {
            break;
        }

        int expand_fwd;
        if (hf->size * 4 < hb->size) {
            expand_fwd = 1;
        } else if (hb->size * 4 < hf->size) {
            expand_fwd = 0;
        } else {
            expand_fwd = (top_f <= top_b);
        }

        if (expand_fwd) {
            HeapItem it = heap4_pop_f(hf, nodes);
            int32_t u = it.node;
            uint64_t d = it.dist;

            int32_t start = fwd_off[u];
            int32_t end = fwd_off[u + 1];
            for (int32_t ei = start; ei < end; ++ei) {
                uint32_t vm = fwd_e[ei].v_mask;
                if (vm & fmask_hi) continue;
                uint64_t nd = d + (uint64_t)fwd_e[ei].w;
                if (nd >= best) continue;
                int32_t v = (int32_t)(vm & 0x00FFFFFFu);
                BiNode *nv = &nodes[v];
                if (nv->gen_f != g) {
                    nv->gen_f = g;
                    nv->dist_f = nd;
                    heap4_push_f(hf, nodes, nd, v);
                    if (nv->gen_b == g) {
                        uint64_t total = nd + nv->dist_b;
                        if (total < best) best = total;
                    }
                } else if (nd < nv->dist_f) {
                    nv->dist_f = nd;
                    heap4_sift_up_f(hf, nodes, nv->pos_f, nd, v);
                    if (nv->gen_b == g) {
                        uint64_t total = nd + nv->dist_b;
                        if (total < best) best = total;
                    }
                }
            }
        } else {
            HeapItem it = heap4_pop_b(hb, nodes);
            int32_t u = it.node;
            uint64_t d = it.dist;

            int32_t start = rev_off[u];
            int32_t end = rev_off[u + 1];
            for (int32_t ei = start; ei < end; ++ei) {
                uint32_t vm = rev_e[ei].v_mask;
                if (vm & fmask_hi) continue;
                uint64_t nd = d + (uint64_t)rev_e[ei].w;
                if (nd >= best) continue;
                int32_t v = (int32_t)(vm & 0x00FFFFFFu);
                BiNode *nv = &nodes[v];
                if (nv->gen_b != g) {
                    nv->gen_b = g;
                    nv->dist_b = nd;
                    heap4_push_b(hb, nodes, nd, v);
                    if (nv->gen_f == g) {
                        uint64_t total = nd + nv->dist_f;
                        if (total < best) best = total;
                    }
                } else if (nd < nv->dist_b) {
                    nv->dist_b = nd;
                    heap4_sift_up_b(hb, nodes, nv->pos_b, nd, v);
                    if (nv->gen_f == g) {
                        uint64_t total = nd + nv->dist_f;
                        if (total < best) best = total;
                    }
                }
            }
        }
    }

    return best;
}

static uint64_t bidir_dijkstra_wide(
    const SharedCtx *ctx,
    PathQuery q,
    BiNode *nodes,
    uint32_t *gen_ptr,
    Heap4 *hf,
    Heap4 *hb
) {
    int32_t src = q.src;
    int32_t dst = q.dst;
    if (src == dst) return 0;

    const int32_t *fwd_off = ctx->fwd_off;
    const int32_t *rev_off = ctx->rev_off;
    if (fwd_off[src] == fwd_off[src + 1] || rev_off[dst] == rev_off[dst + 1]) {
        return UINT64_MAX;
    }

    const DirEdgeWide *fwd_e = ctx->fwd_ew;
    const DirEdgeWide *rev_e = ctx->rev_ew;
    uint8_t fmask = q.forbidden_mask;

    uint32_t g = ++(*gen_ptr);
    if (__builtin_expect(g == 0, 0)) {
        memset(nodes, 0, (size_t)ctx->num_nodes * sizeof(BiNode));
        g = 1;
        *gen_ptr = 1;
    }

    hf->size = 0;
    hb->size = 0;

    nodes[src].gen_f = g;
    nodes[src].dist_f = 0;
    heap4_push_f(hf, nodes, 0, src);

    nodes[dst].gen_b = g;
    nodes[dst].dist_b = 0;
    heap4_push_b(hb, nodes, 0, dst);

    uint64_t best = UINT64_MAX;

    while (hf->size > 0 && hb->size > 0) {
        uint64_t top_f = hf->data[0].dist;
        uint64_t top_b = hb->data[0].dist;
        if (top_f >= best || top_b >= best - top_f) break;

        int expand_fwd;
        if (hf->size * 4 < hb->size) {
            expand_fwd = 1;
        } else if (hb->size * 4 < hf->size) {
            expand_fwd = 0;
        } else {
            expand_fwd = (top_f <= top_b);
        }

        if (expand_fwd) {
            HeapItem it = heap4_pop_f(hf, nodes);
            int32_t u = it.node;
            uint64_t d = it.dist;

            for (int32_t ei = fwd_off[u], end = fwd_off[u + 1]; ei < end; ++ei) {
                if (((1u << fwd_e[ei].tag) & fmask) != 0) continue;
                uint64_t nd = d + (uint64_t)fwd_e[ei].w;
                if (nd >= best) continue;
                int32_t v = fwd_e[ei].v;
                BiNode *nv = &nodes[v];
                if (nv->gen_f != g) {
                    nv->gen_f = g;
                    nv->dist_f = nd;
                    heap4_push_f(hf, nodes, nd, v);
                    if (nv->gen_b == g) {
                        uint64_t total = nd + nv->dist_b;
                        if (total < best) best = total;
                    }
                } else if (nd < nv->dist_f) {
                    nv->dist_f = nd;
                    heap4_sift_up_f(hf, nodes, nv->pos_f, nd, v);
                    if (nv->gen_b == g) {
                        uint64_t total = nd + nv->dist_b;
                        if (total < best) best = total;
                    }
                }
            }
        } else {
            HeapItem it = heap4_pop_b(hb, nodes);
            int32_t u = it.node;
            uint64_t d = it.dist;

            for (int32_t ei = rev_off[u], end = rev_off[u + 1]; ei < end; ++ei) {
                if (((1u << rev_e[ei].tag) & fmask) != 0) continue;
                uint64_t nd = d + (uint64_t)rev_e[ei].w;
                if (nd >= best) continue;
                int32_t v = rev_e[ei].v;
                BiNode *nv = &nodes[v];
                if (nv->gen_b != g) {
                    nv->gen_b = g;
                    nv->dist_b = nd;
                    heap4_push_b(hb, nodes, nd, v);
                    if (nv->gen_f == g) {
                        uint64_t total = nd + nv->dist_f;
                        if (total < best) best = total;
                    }
                } else if (nd < nv->dist_b) {
                    nv->dist_b = nd;
                    heap4_sift_up_b(hb, nodes, nv->pos_b, nd, v);
                    if (nv->gen_f == g) {
                        uint64_t total = nd + nv->dist_f;
                        if (total < best) best = total;
                    }
                }
            }
        }
    }

    return best;
}

static void *worker_main(void *arg_raw) {
    WorkerArg *wa = (WorkerArg *)arg_raw;
    SharedCtx *ctx = wa->ctx;
    int tid = wa->tid;
    const int32_t V = ctx->num_nodes;

    // Phase 1: Degree-oriented triangle counting (dynamic chunks of 128 nodes)
    uint64_t local_tri = 0;
    uint64_t local_wsum = 0;

    if (ctx->ooff != NULL) {
        const int32_t *ooff = ctx->ooff;
        const UndirEdge *oedges = ctx->oedges;

        if (ctx->use_mark_table) {
            uint64_t *mark = (uint64_t *)calloc((size_t)V, sizeof(uint64_t));
            if (!mark) abort();
            uint32_t mgen = 0;

            for (;;) {
                int32_t start_u = atomic_fetch_add_explicit(&ctx->next_tri_node, 128, memory_order_relaxed);
                if (start_u >= V) break;
                int32_t end_u = start_u + 128;
                if (end_u > V) end_u = V;

                for (int32_t u = start_u; u < end_u; ++u) {
                    int32_t us = ooff[u];
                    int32_t ue = ooff[u + 1];
                    if (ue - us < 2) continue;

                    ++mgen;
                    if (__builtin_expect(mgen == 0, 0)) {
                        memset(mark, 0, (size_t)V * sizeof(uint64_t));
                        mgen = 1;
                    }
                    uint64_t gen_hi = ((uint64_t)mgen) << 32;
                    for (int32_t i = us; i < ue; ++i) {
                        mark[oedges[i].to] = gen_hi | (uint64_t)oedges[i].w;
                    }
                    for (int32_t i = us; i < ue; ++i) {
                        int32_t v = oedges[i].to;
                        uint64_t w_uv = (uint64_t)oedges[i].w;
                        int32_t vs = ooff[v];
                        int32_t ve = ooff[v + 1];
                        for (int32_t j = vs; j < ve; ++j) {
                            uint64_t m = mark[oedges[j].to];
                            if ((uint32_t)(m >> 32) == mgen) {
                                local_tri++;
                                local_wsum += w_uv + (uint64_t)oedges[j].w + (uint64_t)(uint32_t)m;
                            }
                        }
                    }
                }
            }
            free(mark);
        } else {
            // Fallback sorted two-pointer merge-join for huge V > 524288
            for (;;) {
                int32_t start_u = atomic_fetch_add_explicit(&ctx->next_tri_node, 128, memory_order_relaxed);
                if (start_u >= V) break;
                int32_t end_u = start_u + 128;
                if (end_u > V) end_u = V;

                for (int32_t u = start_u; u < end_u; ++u) {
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
                                local_tri++;
                                local_wsum += w_uv + (uint64_t)oedges[pu].w + (uint64_t)oedges[pv].w;
                                ++pu; ++pv;
                            } else if (nu < nv) {
                                ++pu;
                            } else {
                                ++pv;
                            }
                        }
                    }
                }
            }
        }
    }

    ctx->tri_counts[tid][0] = local_tri;
    ctx->tri_wsums[tid][0] = local_wsum;

    // Phase 2: Immediately pull shortest-path queries (zero barrier!)
    int32_t first_q = atomic_fetch_add_explicit(&ctx->next_query, 1, memory_order_relaxed);
    if (first_q < ctx->num_queries) {
        BiNode *nodes = (BiNode *)calloc((size_t)V, sizeof(BiNode));
        if (!nodes) abort();
        uint32_t gen = 0;
        Heap4 hf, hb;
        heap4_init(&hf, 2048);
        heap4_init(&hb, 2048);

        int32_t q = first_q;
        if (ctx->use_packed8) {
            do {
                ctx->out_dist[q] = bidir_dijkstra_packed8(
                    ctx, ctx->queries[q], nodes, &gen, &hf, &hb);
                q = atomic_fetch_add_explicit(&ctx->next_query, 1, memory_order_relaxed);
            } while (q < ctx->num_queries);
        } else {
            do {
                ctx->out_dist[q] = bidir_dijkstra_wide(
                    ctx, ctx->queries[q], nodes, &gen, &hf, &hb);
                q = atomic_fetch_add_explicit(&ctx->next_query, 1, memory_order_relaxed);
            } while (q < ctx->num_queries);
        }

        heap4_free(&hf);
        heap4_free(&hb);
        free(nodes);
    }

    return NULL;
}

// Parallel deduplication helper for large graphs
typedef struct {
    int32_t num_nodes;
    const int32_t *half_off;
    UndirEdge *half_edges;
    int32_t *dedup_len;
    atomic_int next_node;
} DedupCtx;

static void *dedup_worker(void *arg_raw) {
    DedupCtx *dc = (DedupCtx *)arg_raw;
    const int32_t V = dc->num_nodes;
    for (;;) {
        int32_t s = atomic_fetch_add_explicit(&dc->next_node, 256, memory_order_relaxed);
        if (s >= V) break;
        int32_t e = s + 256;
        if (e > V) e = V;
        for (int32_t u = s; u < e; ++u) {
            int32_t off = dc->half_off[u];
            int32_t len = dc->half_off[u + 1] - off;
            if (len > 1) {
                dc->dedup_len[u] = dedup_undir_list(dc->half_edges + off, len);
            } else {
                dc->dedup_len[u] = len;
            }
        }
    }
    return NULL;
}

void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
) {
    out_result->triangle_count = 0;
    out_result->triangle_weight_sum = 0;

    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        return;
    }

    if (num_edges <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        return;
    }

    const int32_t V = num_nodes;
    const int32_t E = num_edges;
    const int use_packed8 = (V <= 0x00FFFFFF);

    // 1. Single-pass degree count for forward CSR, reverse CSR, and active undirected half-CSR
    int32_t *fwd_off = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
    int32_t *rev_off = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
    int32_t *half_off = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
    if (!fwd_off || !rev_off || !half_off) abort();

    int32_t active_undir_raw = 0;
    for (int32_t i = 0; i < E; ++i) {
        int32_t u = edges[i].u;
        int32_t v = edges[i].v;
        fwd_off[u + 1]++;
        rev_off[v + 1]++;
        if (edges[i].tag != 7 && u != v) {
            int32_t a = u < v ? u : v;
            half_off[a + 1]++;
            active_undir_raw++;
        }
    }

    for (int32_t i = 0; i < V; ++i) {
        fwd_off[i + 1] += fwd_off[i];
        rev_off[i + 1] += rev_off[i];
        half_off[i + 1] += half_off[i];
    }

    // 2. Single-pass scatter into forward CSR, reverse CSR, and half-CSR
    int32_t *fwd_cur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
    int32_t *rev_cur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
    int32_t *half_cur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
    if (!fwd_cur || !rev_cur || !half_cur) abort();
    memcpy(fwd_cur, fwd_off, (size_t)V * sizeof(int32_t));
    memcpy(rev_cur, rev_off, (size_t)V * sizeof(int32_t));
    memcpy(half_cur, half_off, (size_t)V * sizeof(int32_t));

    DirEdge8 *fwd_e8 = NULL;
    DirEdge8 *rev_e8 = NULL;
    DirEdgeWide *fwd_ew = NULL;
    DirEdgeWide *rev_ew = NULL;
    UndirEdge *half_edges = active_undir_raw > 0
        ? (UndirEdge *)malloc((size_t)active_undir_raw * sizeof(UndirEdge))
        : NULL;

    if (use_packed8) {
        fwd_e8 = (DirEdge8 *)malloc((size_t)E * sizeof(DirEdge8));
        rev_e8 = (DirEdge8 *)malloc((size_t)E * sizeof(DirEdge8));
        if (!fwd_e8 || !rev_e8) abort();

        for (int32_t i = 0; i < E; ++i) {
            int32_t u = edges[i].u;
            int32_t v = edges[i].v;
            uint32_t w = edges[i].w;
            uint8_t tag = edges[i].tag;
            uint32_t tbit = (1u << (tag & 7u)) << 24;

            int32_t fp = fwd_cur[u]++;
            fwd_e8[fp].v_mask = tbit | (uint32_t)v;
            fwd_e8[fp].w = w;

            int32_t rp = rev_cur[v]++;
            rev_e8[rp].v_mask = tbit | (uint32_t)u;
            rev_e8[rp].w = w;

            if (tag != 7 && u != v) {
                int32_t a = u < v ? u : v;
                int32_t b = u < v ? v : u;
                int32_t hp = half_cur[a]++;
                half_edges[hp].to = b;
                half_edges[hp].w = w;
            }
        }
    } else {
        fwd_ew = (DirEdgeWide *)malloc((size_t)E * sizeof(DirEdgeWide));
        rev_ew = (DirEdgeWide *)malloc((size_t)E * sizeof(DirEdgeWide));
        if (!fwd_ew || !rev_ew) abort();

        for (int32_t i = 0; i < E; ++i) {
            int32_t u = edges[i].u;
            int32_t v = edges[i].v;
            uint32_t w = edges[i].w;
            uint8_t tag = edges[i].tag;

            int32_t fp = fwd_cur[u]++;
            fwd_ew[fp].v = v;
            fwd_ew[fp].w = w;
            fwd_ew[fp].tag = tag;

            int32_t rp = rev_cur[v]++;
            rev_ew[rp].v = u;
            rev_ew[rp].w = w;
            rev_ew[rp].tag = tag;

            if (tag != 7 && u != v) {
                int32_t a = u < v ? u : v;
                int32_t b = u < v ? v : u;
                int32_t hp = half_cur[a]++;
                half_edges[hp].to = b;
                half_edges[hp].w = w;
            }
        }
    }

    free(fwd_cur);
    free(rev_cur);
    free(half_cur);

    // Choose thread count tuned for Apple M5 (10 cores: 4P + 6E)
    int num_threads = 1;
    if (E >= 4096 || num_queries >= 16) {
        num_threads = 10;
    }

    // 3. Deduplicate active undirected edges & build degree-oriented DAG for triangles
    int32_t *ooff = NULL;
    UndirEdge *oedges = NULL;
    const int use_mark_table = (V <= 524288);

    if (V >= 3 && active_undir_raw >= 3) {
        int32_t *dedup_len = (int32_t *)malloc((size_t)V * sizeof(int32_t));
        int32_t *sdeg = (int32_t *)calloc((size_t)V, sizeof(int32_t));
        if (!dedup_len || !sdeg) abort();

        if (num_threads > 1 && active_undir_raw >= 16384) {
            DedupCtx dc;
            dc.num_nodes = V;
            dc.half_off = half_off;
            dc.half_edges = half_edges;
            dc.dedup_len = dedup_len;
            atomic_init(&dc.next_node, 0);

            int dthreads = 4;
            pthread_t dt[4];
            for (int t = 1; t < dthreads; ++t) {
                pthread_create(&dt[t], NULL, dedup_worker, &dc);
            }
            dedup_worker(&dc);
            for (int t = 1; t < dthreads; ++t) {
                pthread_join(dt[t], NULL);
            }
        } else {
            for (int32_t u = 0; u < V; ++u) {
                int32_t off = half_off[u];
                int32_t len = half_off[u + 1] - off;
                dedup_len[u] = (len > 1) ? dedup_undir_list(half_edges + off, len) : len;
            }
        }

        // Compute exact simple undirected degrees
        int32_t total_simple = 0;
        for (int32_t a = 0; a < V; ++a) {
            int32_t len = dedup_len[a];
            if (len == 0) continue;
            sdeg[a] += len;
            total_simple += len;
            const UndirEdge *base = half_edges + half_off[a];
            for (int32_t i = 0; i < len; ++i) {
                sdeg[base[i].to]++;
            }
        }

        if (total_simple >= 3) {
            ooff = (int32_t *)calloc((size_t)(V + 1), sizeof(int32_t));
            if (!ooff) abort();

            // Count oriented out-degrees: orient low (deg, id) -> high (deg, id)
            for (int32_t a = 0; a < V; ++a) {
                int32_t len = dedup_len[a];
                if (len == 0) continue;
                int32_t da = sdeg[a];
                const UndirEdge *base = half_edges + half_off[a];
                for (int32_t i = 0; i < len; ++i) {
                    int32_t b = base[i].to;
                    int32_t db = sdeg[b];
                    // Since a < b always in half_edges:
                    // (da < db || da == db) => orient a -> b, else b -> a
                    if (da <= db) {
                        ooff[a + 1]++;
                    } else {
                        ooff[b + 1]++;
                    }
                }
            }

            for (int32_t i = 0; i < V; ++i) {
                ooff[i + 1] += ooff[i];
            }

            oedges = (UndirEdge *)malloc((size_t)total_simple * sizeof(UndirEdge));
            int32_t *ocur = (int32_t *)malloc((size_t)V * sizeof(int32_t));
            if (!oedges || !ocur) abort();
            memcpy(ocur, ooff, (size_t)V * sizeof(int32_t));

            for (int32_t a = 0; a < V; ++a) {
                int32_t len = dedup_len[a];
                if (len == 0) continue;
                int32_t da = sdeg[a];
                const UndirEdge *base = half_edges + half_off[a];
                for (int32_t i = 0; i < len; ++i) {
                    int32_t b = base[i].to;
                    uint32_t w = base[i].w;
                    if (da <= sdeg[b]) {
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

            if (!use_mark_table) {
                for (int32_t u = 0; u < V; ++u) {
                    int32_t len = ooff[u + 1] - ooff[u];
                    if (len > 1) {
                        if (len <= 24) sort_undir_insertion(oedges + ooff[u], len);
                        else sort_undir_qsort(oedges + ooff[u], 0, len - 1);
                    }
                }
            }
        }

        free(dedup_len);
        free(sdeg);
    }

    free(half_off);
    free(half_edges);

    // 4. Unified parallel worker execution: triangles + bidirectional Dijkstra queries
    SharedCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.num_nodes = V;
    ctx.num_queries = num_queries;
    ctx.use_packed8 = use_packed8;
    ctx.fwd_off = fwd_off;
    ctx.rev_off = rev_off;
    ctx.fwd_e8 = fwd_e8;
    ctx.rev_e8 = rev_e8;
    ctx.fwd_ew = fwd_ew;
    ctx.rev_ew = rev_ew;
    ctx.ooff = ooff;
    ctx.oedges = oedges;
    ctx.use_mark_table = use_mark_table;
    ctx.queries = queries;
    ctx.out_dist = out_dist;
    atomic_init(&ctx.next_tri_node, 0);
    atomic_init(&ctx.next_query, 0);

    if (num_threads == 1) {
        WorkerArg wa = { &ctx, 0 };
        worker_main(&wa);
    } else {
        pthread_t threads[16];
        WorkerArg wargs[16];
        for (int t = 1; t < num_threads; ++t) {
            wargs[t].ctx = &ctx;
            wargs[t].tid = t;
            pthread_create(&threads[t], NULL, worker_main, &wargs[t]);
        }
        wargs[0].ctx = &ctx;
        wargs[0].tid = 0;
        worker_main(&wargs[0]);
        for (int t = 1; t < num_threads; ++t) {
            pthread_join(threads[t], NULL);
        }
    }

    uint64_t total_tri = 0;
    uint64_t total_wsum = 0;
    for (int t = 0; t < num_threads; ++t) {
        total_tri += ctx.tri_counts[t][0];
        total_wsum += ctx.tri_wsums[t][0];
    }
    out_result->triangle_count = total_tri;
    out_result->triangle_weight_sum = total_wsum;

    free(ooff);
    free(oedges);
    free(fwd_off);
    free(rev_off);
    free(fwd_e8);
    free(rev_e8);
    free(fwd_ew);
    free(rev_ew);
}
