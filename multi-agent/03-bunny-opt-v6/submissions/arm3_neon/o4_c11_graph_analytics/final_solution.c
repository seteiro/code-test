#include "contract.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ===================== Data structures ===================== */

/* One-hot tag encoding: (to << 8) | (1u << (tag & 7)).
 * Falls back to 3-bit encoding ((to << 3) | tag) only for V > 2^24. */
typedef struct {
    uint32_t to_tag;
    uint32_t w;
} DirEdge;

typedef struct {
    int32_t to;
    uint32_t w;
} SimpleEdge;

/* Wide (exact) bi-directional state: 32 bytes, aligned to 32. */
typedef struct {
    _Alignas(32) uint64_t dist_f;
    uint64_t dist_b;
    uint32_t stamp_f;
    uint32_t stamp_b;
} BiNodeState;

/* Wide heap item: 16 bytes. */
typedef struct {
    uint64_t dist;
    int32_t node;
    uint32_t pad;
} HeapItem;

typedef struct {
    HeapItem *data;
    uint32_t size;
    uint32_t cap;
} MinHeap4;

/* Fast bi-directional state: 16 bytes (no cache-line split).
 * High 16 bits: epoch tag (seen = 2k, settled = 2k+1).
 * Low 48 bits: distance. */
typedef struct {
    uint64_t f;
    uint64_t b;
} BiStateFast;

/* Fast 4-ary heap of packed u64: (dist << 18) | node. 8 bytes per element.
 * base_raw is a 128B-aligned allocation of cap+4 uint64s; data = base_raw + 3
 * so that data[0] sits at raw[3] and each node's 4 children
 * (data[4i+1 .. 4i+4]) sit at raw[4i+4 .. 4i+7] -> always 32B aligned. */
typedef struct {
    uint64_t *base_raw;
    uint64_t *data;
    uint32_t size;
    uint32_t cap;
} MinHeap4U64;

typedef struct {
    int32_t src;
    int32_t dst;
    uint32_t fmask;
    int32_t orig_idx;
} QueryKey;

typedef struct {
    int32_t unique_idx;
    int32_t orig_idx;
} QueryAlias;

typedef struct {
    int32_t src;
    int32_t dst;
    uint32_t fmask;
    uint64_t ans;
} UniqueQuery;

typedef struct {
    int32_t is_multi; /* 0 = single, 1 = multi-target (fwd), 2 = multi-source (bwd) */
    int32_t start;    /* index range into ctx->qidx[] */
    int32_t end;
} PathTask;

/* Per-worker scratch. _Alignas(128) here (not on the array member) guarantees
 * every element's stride is a multiple of 128B -> no false sharing. */
typedef struct {
    _Alignas(128) BiNodeState *state;      /* wide path (lazy) */
    BiStateFast *state_fast;               /* fast path (lazy) */
    uint32_t state_cap;
    uint32_t state_cap_fast;
    uint32_t epoch;    /* wide: seen = epoch, settled = epoch+1, step 2 */
    uint32_t epoch16;  /* fast: tag 2k / 2k+1, step 2 */

    uint32_t *w_x; /* invariant: all-zero between phases */
    uint32_t w_x_cap;

    MinHeap4 pq_f;
    MinHeap4 pq_b;
    MinHeap4U64 pqf_fast;
    MinHeap4U64 pqb_fast;

    uint64_t tri_cnt;
    uint64_t tri_wsum;
} WorkerScratch;

typedef struct {
    int32_t num_nodes;
    int32_t num_edges;
    const GraphEdge *edges;

    uint32_t *fwd_off;
    uint32_t *bwd_off;
    uint32_t *upper_off;
    uint32_t *upper_len;
    uint32_t *udeg;
    uint32_t *dag_off;
    uint32_t *fwd_cur;
    uint32_t *bwd_cur;
    uint32_t *upper_cur;
    uint32_t *dag_cur;
    uint32_t *active_tri;
    int32_t num_active_tri;
    int32_t heavy_tri_end;

    uint8_t *fwd_tmask; /* per-node OR of tags of outgoing edges */
    uint8_t *bwd_tmask; /* per-node OR of tags of incoming edges */

    DirEdge *fwd_edges;
    DirEdge *bwd_edges;
    SimpleEdge *upper;
    SimpleEdge *dag_edges;

    uint32_t M_raw;
    uint32_t M_simple;
    uint32_t max_w;

    /* Hot atomics isolated on their own 128B cache lines (Apple Silicon). */
    _Alignas(128) _Atomic int32_t next_task;
    _Alignas(128) _Atomic int32_t next_tri_v;
    _Alignas(128) _Atomic int32_t dir_done;
    _Alignas(128) _Atomic int32_t dir_ready;
    _Alignas(128) _Atomic int32_t dag_ready;
    _Alignas(128) _Atomic int32_t has_triangles;

    UniqueQuery *uq;
    PathTask *tasks;
    int32_t *qidx; /* per-task unique query indices */
    int32_t num_tasks;

    int32_t need_tri_dag;
    int32_t use_fast_sp;
    int32_t onehot_tags; /* 1 = (to<<8)|(1<<tag), 0 = (to<<3)|tag (V > 2^24) */
    int32_t num_threads;

    WorkerScratch *workers;
} JobCtx;

static void *xrealloc(void *p, size_t bytes) {
    void *q = realloc(p, bytes ? bytes : 1);
    if (!q) abort();
    return q;
}

static uint32_t gcd_cap_u32(uint32_t cap) {
    return cap ? cap << 1 : 4096u;
}

static void *xmalloc_aligned(size_t align, size_t size) {
    void *p = NULL;
    if (posix_memalign(&p, align, size ? size : align) != 0 || !p) abort();
    return p;
}

/* ===================== Wide 4-ary heap ===================== */

static void heap_push(MinHeap4 *h, uint64_t dist, int32_t node) {
    if (h->size == h->cap) {
        h->cap = gcd_cap_u32(h->cap);
        h->data = (HeapItem *)xrealloc(h->data, (size_t)h->cap * sizeof(HeapItem));
    }
    uint32_t i = h->size++;
    while (i > 0) {
        uint32_t p = (i - 1u) >> 2;
        if (h->data[p].dist <= dist) break;
        h->data[i] = h->data[p];
        i = p;
    }
    h->data[i].dist = dist;
    h->data[i].node = node;
    h->data[i].pad = 0u;
}

static void heap_pop_discard(MinHeap4 *h) {
    HeapItem last = h->data[--h->size];
    uint32_t n = h->size;
    if (n == 0u) return;
    uint32_t i = 0u;
    uint64_t d = last.dist;
    for (;;) {
        uint32_t c = (i << 2) + 1u;
        if (c >= n) break;
        uint32_t best = c;
        uint64_t best_d = h->data[c].dist;
        if (c + 3u < n) {
            uint64_t d1 = h->data[c + 1u].dist;
            uint64_t d2 = h->data[c + 2u].dist;
            uint64_t d3 = h->data[c + 3u].dist;
            if (d1 < best_d) { best_d = d1; best = c + 1u; }
            if (d2 < best_d) { best_d = d2; best = c + 2u; }
            if (d3 < best_d) { best_d = d3; best = c + 3u; }
        } else {
            for (uint32_t k = c + 1u; k < n; ++k) {
                if (h->data[k].dist < best_d) {
                    best_d = h->data[k].dist;
                    best = k;
                }
            }
        }
        if (d <= best_d) break;
        h->data[i] = h->data[best];
        i = best;
    }
    h->data[i] = last;
}

/* ===================== Packed 8B 4-ary heap (fast path) ===================== */

#define FAST_NODE_BITS 18u
#define FAST_NODE_MASK ((1ULL << FAST_NODE_BITS) - 1ULL)
#define DIST_MASK ((1ULL << 48) - 1ULL)

static void heap64_grow(MinHeap4U64 *h) {
    uint32_t ncap = gcd_cap_u32(h->cap);
    size_t pad = (size_t)(h->data - h->base_raw);
    uint64_t *nb = (uint64_t *)xmalloc_aligned(128, ((size_t)ncap + 4u) * sizeof(uint64_t));
    if (h->base_raw) {
        memcpy(nb + pad, h->base_raw + pad, (size_t)h->cap * sizeof(uint64_t));
        free(h->base_raw);
    }
    h->base_raw = nb;
    h->data = nb + pad;
    h->cap = ncap;
}

static void heap64_push(MinHeap4U64 *h, uint64_t key) {
    if (h->size == h->cap) heap64_grow(h);
    uint32_t i = h->size++;
    uint64_t *d = h->data;
    while (i > 0u) {
        uint32_t p = (i - 1u) >> 2;
        uint64_t pv = d[p];
        if (pv <= key) break;
        d[i] = pv;
        i = p;
    }
    d[i] = key;
}

static void heap64_pop_discard(MinHeap4U64 *h) {
    uint64_t *d = h->data;
    uint64_t last = d[--h->size];
    uint32_t n = h->size;
    if (n == 0u) return;
    uint32_t i = 0u;
    for (;;) {
        uint32_t c = (i << 2) + 1u;
        if (c >= n) break;
        uint32_t best = c;
        uint64_t bestv = d[c];
        if (c + 3u < n) {
            uint64_t d1 = d[c + 1u];
            uint64_t d2 = d[c + 2u];
            uint64_t d3 = d[c + 3u];
            uint32_t c1 = (d1 < bestv) ? (c + 1u) : c;
            uint64_t v1 = (d1 < bestv) ? d1 : bestv;
            uint32_t c2 = (d2 < d3) ? (c + 2u) : (c + 3u);
            uint64_t v2 = (d2 < d3) ? d2 : d3;
            best = (v2 < v1) ? c2 : c1;
            bestv = (v2 < v1) ? v2 : v1;
        } else {
            for (uint32_t k = c + 1u; k < n; ++k) {
                if (d[k] < bestv) { bestv = d[k]; best = k; }
            }
        }
        if (last <= bestv) break;
        d[i] = bestv;
        i = best;
    }
    d[i] = last;
}

/* ===================== Lazy per-thread scratch ===================== */

static void ensure_wide_state(WorkerScratch *ws, int32_t num_nodes) {
    uint32_t need = (uint32_t)num_nodes;
    if (ws->state_cap < need || !ws->state) {
        uint32_t nc = need < 1024u ? 1024u : need;
        free(ws->state);
        ws->state = (BiNodeState *)xmalloc_aligned(32, (size_t)nc * sizeof(BiNodeState));
        memset(ws->state, 0, (size_t)nc * sizeof(BiNodeState));
        ws->state_cap = nc;
        ws->epoch = 2u;
    }
}

static void ensure_fast_state(WorkerScratch *ws, int32_t num_nodes) {
    uint32_t need = (uint32_t)num_nodes;
    if (ws->state_cap_fast < need || !ws->state_fast) {
        uint32_t nc = need < 1024u ? 1024u : need;
        free(ws->state_fast);
        ws->state_fast = (BiStateFast *)xmalloc_aligned(16, (size_t)nc * sizeof(BiStateFast));
        memset(ws->state_fast, 0, (size_t)nc * sizeof(BiStateFast));
        ws->state_cap_fast = nc;
        ws->epoch16 = 2u;
    }
}

static void ensure_wx(WorkerScratch *ws, int32_t num_nodes) {
    uint32_t need = (uint32_t)num_nodes;
    if (ws->w_x_cap < need || !ws->w_x) {
        uint32_t nc = need < 1024u ? 1024u : need;
        free(ws->w_x);
        ws->w_x = (uint32_t *)calloc((size_t)nc, sizeof(uint32_t));
        if (!ws->w_x) abort();
        ws->w_x_cap = nc;
    }
}

/* ===================== Shortest path solvers ===================== */

/* Wide exact bi-directional Dijkstra (32B aligned state, 16B heap items). */
static uint64_t solve_bidir_wide(JobCtx *ctx, WorkerScratch *ws,
                                 int32_t src, int32_t dst, uint32_t fmask) {
    if (ctx->fwd_off[src] == ctx->fwd_off[src + 1] ||
        ctx->bwd_off[dst] == ctx->bwd_off[dst + 1]) {
        return UINT64_MAX;
    }
    const uint32_t allow = (~fmask) & 0xFFu;
    if (((uint32_t)ctx->fwd_tmask[src] & allow) == 0u ||
        ((uint32_t)ctx->bwd_tmask[dst] & allow) == 0u) {
        return UINT64_MAX;
    }

    ensure_wide_state(ws, ctx->num_nodes);
    if (ws->epoch >= UINT32_MAX - 4u) {
        memset(ws->state, 0, (size_t)ws->state_cap * sizeof(BiNodeState));
        ws->epoch = 2u;
    } else {
        ws->epoch += 2u;
    }
    const uint32_t seen = ws->epoch;
    const uint32_t settled = seen + 1u;

    BiNodeState *st = ws->state;
    const uint32_t *fwd_off = ctx->fwd_off;
    const uint32_t *bwd_off = ctx->bwd_off;
    const uint8_t *fwd_tmask = ctx->fwd_tmask;
    const uint8_t *bwd_tmask = ctx->bwd_tmask;
    const DirEdge *fwd_edges = ctx->fwd_edges;
    const DirEdge *bwd_edges = ctx->bwd_edges;
    const int onehot = ctx->onehot_tags;

    ws->pq_f.size = 0u;
    ws->pq_b.size = 0u;

    st[src].stamp_f = seen;
    st[src].dist_f = 0u;
    heap_push(&ws->pq_f, 0u, src);
    st[dst].stamp_b = seen;
    st[dst].dist_b = 0u;
    heap_push(&ws->pq_b, 0u, dst);

    uint64_t best = UINT64_MAX;
    uint64_t work_f = 0u, work_b = 0u;

    for (;;) {
        while (ws->pq_f.size > 0u) {
            HeapItem top = ws->pq_f.data[0];
            const BiNodeState *sn = &st[top.node];
            if (sn->stamp_f == settled || top.dist != sn->dist_f) {
                heap_pop_discard(&ws->pq_f);
            } else {
                break;
            }
        }
        if (ws->pq_f.size == 0u) break;

        while (ws->pq_b.size > 0u) {
            HeapItem top = ws->pq_b.data[0];
            const BiNodeState *sn = &st[top.node];
            if (sn->stamp_b == settled || top.dist != sn->dist_b) {
                heap_pop_discard(&ws->pq_b);
            } else {
                break;
            }
        }
        if (ws->pq_b.size == 0u) break;

        uint64_t top_f = ws->pq_f.data[0].dist;
        uint64_t top_b = ws->pq_b.data[0].dist;
        if (top_f >= best || (best != UINT64_MAX && top_b >= best - top_f)) break;

        int32_t uf = ws->pq_f.data[0].node;
        int32_t ub = ws->pq_b.data[0].node;
        uint32_t deg_f = fwd_off[uf + 1] - fwd_off[uf];
        uint32_t deg_b = bwd_off[ub + 1] - bwd_off[ub];

        if (work_f + deg_f <= work_b + deg_b) {
            heap_pop_discard(&ws->pq_f);
            st[uf].stamp_f = settled;
            work_f += (uint64_t)deg_f + 4u;
            uint64_t f_limit = (best == UINT64_MAX) ? UINT64_MAX
                               : ((best > top_b) ? (best - top_b) : 0u);
            uint32_t e0 = fwd_off[uf], e1 = fwd_off[uf + 1];
            for (uint32_t i = e0; i < e1; ++i) {
                uint32_t vt = fwd_edges[i].to_tag;
                int32_t v;
                if (onehot) {
                    if (vt & fmask) continue;
                    v = (int32_t)(vt >> 8);
                } else {
                    if ((fmask >> (vt & 7u)) & 1u) continue;
                    v = (int32_t)(vt >> 3);
                }
                uint64_t nd = top_f + (uint64_t)fwd_edges[i].w;
                BiNodeState *sv = &st[v];
                if (sv->stamp_f == settled) continue;
                if (sv->stamp_f < seen || nd < sv->dist_f) {
                    sv->dist_f = nd;
                    sv->stamp_f = seen;
                    uint32_t sb = sv->stamp_b;
                    if (sb >= seen) {
                        uint64_t db = sv->dist_b;
                        if (nd < best && db < best - nd) {
                            best = nd + db;
                            f_limit = (best > top_b) ? (best - top_b) : 0u;
                        }
                        if (sb == settled) continue;
                    }
                    if (nd < f_limit && (fwd_tmask[v] & allow) != 0u) {
                        heap_push(&ws->pq_f, nd, v);
                    }
                }
            }
        } else {
            heap_pop_discard(&ws->pq_b);
            st[ub].stamp_b = settled;
            work_b += (uint64_t)deg_b + 4u;
            uint64_t b_limit = (best == UINT64_MAX) ? UINT64_MAX
                               : ((best > top_f) ? (best - top_f) : 0u);
            uint32_t e0 = bwd_off[ub], e1 = bwd_off[ub + 1];
            for (uint32_t i = e0; i < e1; ++i) {
                uint32_t vt = bwd_edges[i].to_tag;
                int32_t v;
                if (onehot) {
                    if (vt & fmask) continue;
                    v = (int32_t)(vt >> 8);
                } else {
                    if ((fmask >> (vt & 7u)) & 1u) continue;
                    v = (int32_t)(vt >> 3);
                }
                uint64_t nd = top_b + (uint64_t)bwd_edges[i].w;
                BiNodeState *sv = &st[v];
                if (sv->stamp_b == settled) continue;
                if (sv->stamp_b < seen || nd < sv->dist_b) {
                    sv->dist_b = nd;
                    sv->stamp_b = seen;
                    uint32_t sf = sv->stamp_f;
                    if (sf >= seen) {
                        uint64_t df = sv->dist_f;
                        if (nd < best && df < best - nd) {
                            best = nd + df;
                            b_limit = (best > top_f) ? (best - top_f) : 0u;
                        }
                        if (sf == settled) continue;
                    }
                    if (nd < b_limit && (bwd_tmask[v] & allow) != 0u) {
                        heap_push(&ws->pq_b, nd, v);
                    }
                }
            }
        }
    }
    return best;
}

/* Fast bi-directional Dijkstra: 16B state, 8B packed heap, cached heap tops. */
static uint64_t solve_bidir_fast(JobCtx *ctx, WorkerScratch *ws,
                                 int32_t src, int32_t dst, uint32_t fmask) {
    if (ctx->fwd_off[src] == ctx->fwd_off[src + 1] ||
        ctx->bwd_off[dst] == ctx->bwd_off[dst + 1]) {
        return UINT64_MAX;
    }
    const uint32_t allow = (~fmask) & 0xFFu;
    if (((uint32_t)ctx->fwd_tmask[src] & allow) == 0u ||
        ((uint32_t)ctx->bwd_tmask[dst] & allow) == 0u) {
        return UINT64_MAX;
    }

    ensure_fast_state(ws, ctx->num_nodes);
    if (ws->epoch16 >= 32760u) {
        memset(ws->state_fast, 0, (size_t)ws->state_cap_fast * sizeof(BiStateFast));
        ws->epoch16 = 2u;
    } else {
        ws->epoch16 += 2u;
    }
    const uint32_t seen = ws->epoch16;
    const uint32_t settled = seen + 1u;
    const uint64_t seen_tag = (uint64_t)seen << 48;
    const uint64_t settled_tag = (uint64_t)settled << 48;

    BiStateFast *st = ws->state_fast;
    const uint32_t *fwd_off = ctx->fwd_off;
    const uint32_t *bwd_off = ctx->bwd_off;
    const uint8_t *fwd_tmask = ctx->fwd_tmask;
    const uint8_t *bwd_tmask = ctx->bwd_tmask;
    const DirEdge *fwd_edges = ctx->fwd_edges;
    const DirEdge *bwd_edges = ctx->bwd_edges;
    const int onehot = ctx->onehot_tags;

    MinHeap4U64 *pqf = &ws->pqf_fast;
    MinHeap4U64 *pqb = &ws->pqb_fast;
    pqf->size = 0u;
    pqb->size = 0u;

    st[src].f = seen_tag;
    heap64_push(pqf, (uint64_t)(uint32_t)src);
    st[dst].b = seen_tag;
    heap64_push(pqb, (uint64_t)(uint32_t)dst);

    uint64_t best = UINT64_MAX;
    uint64_t work_f = 0u, work_b = 0u;

    int have_f = 0, have_b = 0;
    uint64_t top_f = 0u, top_b = 0u;
    int32_t uf = 0, ub = 0;
    uint32_t deg_f = 0u, deg_b = 0u;

    for (;;) {
        if (!have_f) {
            /* Early stop: with have_b, any fwd frontier dist >= best - top_b
             * cannot improve best (all edge weights > 0). */
            uint64_t f_stop = have_b ? ((best == UINT64_MAX) ? UINT64_MAX
                                                             : ((best > top_b) ? (best - top_b) : 0u))
                                     : UINT64_MAX;
            for (;;) {
                if (pqf->size == 0u) return best;
                uint64_t pk = pqf->data[0];
                uint64_t dist = pk >> FAST_NODE_BITS;
                if (dist >= f_stop) return best;
                uint32_t nd = (uint32_t)(pk & FAST_NODE_MASK);
                if (st[nd].f == (seen_tag | dist)) {
                    top_f = dist;
                    uf = (int32_t)nd;
                    deg_f = fwd_off[nd + 1] - fwd_off[nd];
                    have_f = 1;
                    break;
                }
                heap64_pop_discard(pqf);
            }
        }
        if (!have_b) {
            uint64_t b_stop = have_f ? ((best == UINT64_MAX) ? UINT64_MAX
                                                             : ((best > top_f) ? (best - top_f) : 0u))
                                     : UINT64_MAX;
            for (;;) {
                if (pqb->size == 0u) return best;
                uint64_t pk = pqb->data[0];
                uint64_t dist = pk >> FAST_NODE_BITS;
                if (dist >= b_stop) return best;
                uint32_t nd = (uint32_t)(pk & FAST_NODE_MASK);
                if (st[nd].b == (seen_tag | dist)) {
                    top_b = dist;
                    ub = (int32_t)nd;
                    deg_b = bwd_off[nd + 1] - bwd_off[nd];
                    have_b = 1;
                    break;
                }
                heap64_pop_discard(pqb);
            }
        }

        if (top_f >= best) return best;
        if (best != UINT64_MAX && top_b >= best - top_f) return best;

        if (work_f + deg_f <= work_b + deg_b) {
            heap64_pop_discard(pqf);
            st[uf].f = settled_tag | top_f;
            have_f = 0;
            work_f += (uint64_t)deg_f + 4u;
            uint64_t f_limit = (best == UINT64_MAX) ? UINT64_MAX
                               : ((best > top_b) ? (best - top_b) : 0u);
            uint32_t e0 = fwd_off[uf], e1 = fwd_off[uf + 1];
            if (onehot) {
                uint32_t allow_i = allow;
                for (uint32_t i = e0; i < e1; ++i) {
                    uint32_t vt = fwd_edges[i].to_tag;
                    if (vt & fmask) continue;
                    int32_t v = (int32_t)(vt >> 8);
                    uint64_t nd = top_f + (uint64_t)fwd_edges[i].w;
                    BiStateFast *sv = &st[v];
                    uint64_t cand = seen_tag | nd;
                    uint64_t cur = sv->f;
                    if (cur >= seen_tag) {
                        if (cur >= settled_tag || cand >= cur) continue;
                    }
                    sv->f = cand;
                    uint64_t sb = sv->b;
                    if (sb >= seen_tag) {
                        uint64_t db = sb & DIST_MASK;
                        if (nd < best && db < best - nd) {
                            best = nd + db;
                            f_limit = (best > top_b) ? (best - top_b) : 0u;
                        }
                        if (sb >= settled_tag) continue;
                    }
                    if (nd < f_limit && (fwd_tmask[v] & allow_i) != 0u) {
                        heap64_push(pqf, (nd << FAST_NODE_BITS) | (uint32_t)v);
                    }
                }
            } else {
                for (uint32_t i = e0; i < e1; ++i) {
                    uint32_t vt = fwd_edges[i].to_tag;
                    if ((fmask >> (vt & 7u)) & 1u) continue;
                    int32_t v = (int32_t)(vt >> 3);
                    uint64_t nd = top_f + (uint64_t)fwd_edges[i].w;
                    BiStateFast *sv = &st[v];
                    uint64_t cand = seen_tag | nd;
                    uint64_t cur = sv->f;
                    if (cur >= seen_tag) {
                        if (cur >= settled_tag || cand >= cur) continue;
                    }
                    sv->f = cand;
                    uint64_t sb = sv->b;
                    if (sb >= seen_tag) {
                        uint64_t db = sb & DIST_MASK;
                        if (nd < best && db < best - nd) {
                            best = nd + db;
                            f_limit = (best > top_b) ? (best - top_b) : 0u;
                        }
                        if (sb >= settled_tag) continue;
                    }
                    if (nd < f_limit && (fwd_tmask[v] & allow) != 0u) {
                        heap64_push(pqf, (nd << FAST_NODE_BITS) | (uint32_t)v);
                    }
                }
            }
        } else {
            heap64_pop_discard(pqb);
            st[ub].b = settled_tag | top_b;
            have_b = 0;
            work_b += (uint64_t)deg_b + 4u;
            uint64_t b_limit = (best == UINT64_MAX) ? UINT64_MAX
                               : ((best > top_f) ? (best - top_f) : 0u);
            uint32_t e0 = bwd_off[ub], e1 = bwd_off[ub + 1];
            if (onehot) {
                for (uint32_t i = e0; i < e1; ++i) {
                    uint32_t vt = bwd_edges[i].to_tag;
                    if (vt & fmask) continue;
                    int32_t v = (int32_t)(vt >> 8);
                    uint64_t nd = top_b + (uint64_t)bwd_edges[i].w;
                    BiStateFast *sv = &st[v];
                    uint64_t cand = seen_tag | nd;
                    uint64_t cur = sv->b;
                    if (cur >= seen_tag) {
                        if (cur >= settled_tag || cand >= cur) continue;
                    }
                    sv->b = cand;
                    uint64_t sf = sv->f;
                    if (sf >= seen_tag) {
                        uint64_t df = sf & DIST_MASK;
                        if (nd < best && df < best - nd) {
                            best = nd + df;
                            b_limit = (best > top_f) ? (best - top_f) : 0u;
                        }
                        if (sf >= settled_tag) continue;
                    }
                    if (nd < b_limit && (bwd_tmask[v] & allow) != 0u) {
                        heap64_push(pqb, (nd << FAST_NODE_BITS) | (uint32_t)v);
                    }
                }
            } else {
                for (uint32_t i = e0; i < e1; ++i) {
                    uint32_t vt = bwd_edges[i].to_tag;
                    if ((fmask >> (vt & 7u)) & 1u) continue;
                    int32_t v = (int32_t)(vt >> 3);
                    uint64_t nd = top_b + (uint64_t)bwd_edges[i].w;
                    BiStateFast *sv = &st[v];
                    uint64_t cand = seen_tag | nd;
                    uint64_t cur = sv->b;
                    if (cur >= seen_tag) {
                        if (cur >= settled_tag || cand >= cur) continue;
                    }
                    sv->b = cand;
                    uint64_t sf = sv->f;
                    if (sf >= seen_tag) {
                        uint64_t df = sf & DIST_MASK;
                        if (nd < best && df < best - nd) {
                            best = nd + df;
                            b_limit = (best > top_f) ? (best - top_f) : 0u;
                        }
                        if (sf >= settled_tag) continue;
                    }
                    if (nd < b_limit && (bwd_tmask[v] & allow) != 0u) {
                        heap64_push(pqb, (nd << FAST_NODE_BITS) | (uint32_t)v);
                    }
                }
            }
        }
    }
}

/* Wide multi-target forward (dir = 0) / multi-source backward (dir = 1). */
static void solve_multi_wide(JobCtx *ctx, WorkerScratch *ws,
                             int32_t start, int32_t end, int dir) {
    ensure_wide_state(ws, ctx->num_nodes);
    if (ws->epoch >= UINT32_MAX - 4u) {
        memset(ws->state, 0, (size_t)ws->state_cap * sizeof(BiNodeState));
        ws->epoch = 2u;
    } else {
        ws->epoch += 2u;
    }
    const uint32_t seen = ws->epoch;
    const uint32_t settled = seen + 1u;

    BiNodeState *st = ws->state;
    UniqueQuery *uq = ctx->uq;
    const int32_t *qidx = ctx->qidx;
    const uint32_t *off = dir ? ctx->bwd_off : ctx->fwd_off;
    const uint8_t *tmask = dir ? ctx->bwd_tmask : ctx->fwd_tmask;
    const DirEdge *edges = dir ? ctx->bwd_edges : ctx->fwd_edges;
    const UniqueQuery *first = &uq[qidx[start]];
    const int32_t root = dir ? first->dst : first->src;
    const uint32_t fmask = first->fmask;
    const uint32_t allow = (~fmask) & 0xFFu;
    const int onehot = ctx->onehot_tags;

    for (int32_t k = start; k < end; ++k) {
        const UniqueQuery *u = &uq[qidx[k]];
        int32_t t = dir ? u->src : u->dst;
        if (dir) st[t].stamp_f = seen;
        else st[t].stamp_b = seen;
    }
    int32_t remaining = end - start;

    ws->pq_f.size = 0u;
    if (dir) { st[root].stamp_b = seen; st[root].dist_b = 0u; }
    else { st[root].stamp_f = seen; st[root].dist_f = 0u; }
    heap_push(&ws->pq_f, 0u, root);

    while (ws->pq_f.size > 0u) {
        HeapItem top = ws->pq_f.data[0];
        uint64_t du = top.dist;
        int32_t u = top.node;
        const BiNodeState *su = &st[u];
        if (dir ? (su->stamp_b == settled || du != su->dist_b)
                : (su->stamp_f == settled || du != su->dist_f)) {
            heap_pop_discard(&ws->pq_f);
            continue;
        }
        heap_pop_discard(&ws->pq_f);
        if (dir) st[u].stamp_b = settled; else st[u].stamp_f = settled;
        if (dir ? (st[u].stamp_f == seen) : (st[u].stamp_b == seen)) {
            if (--remaining == 0) break;
        }
        uint32_t e0 = off[u], e1 = off[u + 1];
        for (uint32_t i = e0; i < e1; ++i) {
            uint32_t vt = edges[i].to_tag;
            int32_t v;
            if (onehot) {
                if (vt & fmask) continue;
                v = (int32_t)(vt >> 8);
            } else {
                if ((fmask >> (vt & 7u)) & 1u) continue;
                v = (int32_t)(vt >> 3);
            }
            BiNodeState *sv = &st[v];
            uint64_t nd = du + (uint64_t)edges[i].w;
            if (dir) {
                if (sv->stamp_b == settled) continue;
                if (sv->stamp_b < seen || nd < sv->dist_b) {
                    sv->dist_b = nd;
                    sv->stamp_b = seen;
                    if (tmask[v] & allow) heap_push(&ws->pq_f, nd, v);
                }
            } else {
                if (sv->stamp_f == settled) continue;
                if (sv->stamp_f < seen || nd < sv->dist_f) {
                    sv->dist_f = nd;
                    sv->stamp_f = seen;
                    if (tmask[v] & allow) heap_push(&ws->pq_f, nd, v);
                }
            }
        }
    }

    for (int32_t k = start; k < end; ++k) {
        UniqueQuery *u = &uq[qidx[k]];
        if (dir) {
            int32_t s = u->src;
            if (s == root) u->ans = 0u;
            else {
                uint32_t sb = st[s].stamp_b;
                u->ans = (sb >= seen) ? st[s].dist_b : UINT64_MAX;
            }
        } else {
            int32_t d = u->dst;
            uint32_t sf = st[d].stamp_f;
            u->ans = (sf >= seen) ? st[d].dist_f : UINT64_MAX;
        }
    }
}

/* Fast multi-target forward (dir = 0) / multi-source backward (dir = 1). */
static void solve_multi_fast(JobCtx *ctx, WorkerScratch *ws,
                             int32_t start, int32_t end, int dir) {
    ensure_fast_state(ws, ctx->num_nodes);
    if (ws->epoch16 >= 32760u) {
        memset(ws->state_fast, 0, (size_t)ws->state_cap_fast * sizeof(BiStateFast));
        ws->epoch16 = 2u;
    } else {
        ws->epoch16 += 2u;
    }
    const uint32_t seen = ws->epoch16;
    const uint32_t settled = seen + 1u;
    const uint64_t seen_tag = (uint64_t)seen << 48;
    const uint64_t settled_tag = (uint64_t)settled << 48;

    BiStateFast *st = ws->state_fast;
    UniqueQuery *uq = ctx->uq;
    const int32_t *qidx = ctx->qidx;
    const uint32_t *off = dir ? ctx->bwd_off : ctx->fwd_off;
    const uint8_t *tmask = dir ? ctx->bwd_tmask : ctx->fwd_tmask;
    const DirEdge *edges = dir ? ctx->bwd_edges : ctx->fwd_edges;
    const UniqueQuery *first = &uq[qidx[start]];
    const int32_t root = dir ? first->dst : first->src;
    const uint32_t fmask = first->fmask;
    const uint32_t allow = (~fmask) & 0xFFu;
    const int onehot = ctx->onehot_tags;

    /* Mark targets with a "target" tag. For fwd targets use .b, for bwd use .f. */
    for (int32_t k = start; k < end; ++k) {
        const UniqueQuery *u = &uq[qidx[k]];
        int32_t t = dir ? u->src : u->dst;
        if (dir) st[t].f = seen_tag;
        else st[t].b = seen_tag;
    }
    int32_t remaining = end - start;

    MinHeap4U64 *pq = &ws->pqf_fast;
    pq->size = 0u;
    if (dir) st[root].b = seen_tag; else st[root].f = seen_tag;
    heap64_push(pq, (uint64_t)(uint32_t)root);

    while (pq->size > 0u) {
        uint64_t pk = pq->data[0];
        uint64_t du = pk >> FAST_NODE_BITS;
        int32_t u = (int32_t)(pk & FAST_NODE_MASK);
        if (dir) {
            if (st[u].b != (seen_tag | du)) { heap64_pop_discard(pq); continue; }
            heap64_pop_discard(pq);
            st[u].b = settled_tag | du;
            if (st[u].f == seen_tag) { if (--remaining == 0) break; }
        } else {
            if (st[u].f != (seen_tag | du)) { heap64_pop_discard(pq); continue; }
            heap64_pop_discard(pq);
            st[u].f = settled_tag | du;
            if (st[u].b == seen_tag) { if (--remaining == 0) break; }
        }
        uint32_t e0 = off[u], e1 = off[u + 1];
        for (uint32_t i = e0; i < e1; ++i) {
            uint32_t vt = edges[i].to_tag;
            int32_t v;
            if (onehot) {
                if (vt & fmask) continue;
                v = (int32_t)(vt >> 8);
            } else {
                if ((fmask >> (vt & 7u)) & 1u) continue;
                v = (int32_t)(vt >> 3);
            }
            BiStateFast *sv = &st[v];
            uint64_t nd = du + (uint64_t)edges[i].w;
            uint64_t cand = seen_tag | nd;
            if (dir) {
                uint64_t cur = sv->b;
                if (cur >= seen_tag) {
                    if (cur >= settled_tag || cand >= cur) continue;
                }
                sv->b = cand;
            } else {
                uint64_t cur = sv->f;
                if (cur >= seen_tag) {
                    if (cur >= settled_tag || cand >= cur) continue;
                }
                sv->f = cand;
            }
            if (tmask[v] & allow) {
                heap64_push(pq, (nd << FAST_NODE_BITS) | (uint32_t)v);
            }
        }
    }

    for (int32_t k = start; k < end; ++k) {
        UniqueQuery *u = &uq[qidx[k]];
        if (dir) {
            int32_t s = u->src;
            if (s == root) {
                u->ans = 0u;
            } else {
                uint64_t sv = st[s].b;
                u->ans = (sv >= seen_tag) ? (sv & DIST_MASK) : UINT64_MAX;
            }
        } else {
            int32_t d = u->dst;
            uint64_t sv = st[d].f;
            u->ans = (sv >= seen_tag) ? (sv & DIST_MASK) : UINT64_MAX;
        }
    }
}

/* ===================== Thread pool struct ===================== */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;
    pthread_mutex_t dir_mu;
    pthread_cond_t dir_cv;
    pthread_mutex_t dag_mu;
    pthread_cond_t dag_cv;
    uint64_t gen;
    int active_workers;
    int shutdown;
    int num_threads;
    int started;
    pthread_t tids[16];
    WorkerScratch workers[16];
    JobCtx *ctx;
} PoolState;

static PoolState g_pool = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv_start = PTHREAD_COND_INITIALIZER,
    .cv_done = PTHREAD_COND_INITIALIZER,
    .dir_mu = PTHREAD_MUTEX_INITIALIZER,
    .dir_cv = PTHREAD_COND_INITIALIZER,
    .dag_mu = PTHREAD_MUTEX_INITIALIZER,
    .dag_cv = PTHREAD_COND_INITIALIZER,
    .gen = 0,
    .active_workers = 0,
    .shutdown = 0,
    .num_threads = 1,
    .started = 0,
    .ctx = NULL,
};

static pthread_mutex_t g_api_lock = PTHREAD_MUTEX_INITIALIZER;

static inline void cpu_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

static inline void spin_hint(void) { cpu_relax(); }

static void publish_dir_ready(JobCtx *ctx) {
    uint32_t V = (uint32_t)ctx->num_nodes;
    uint64_t wmax = (uint64_t)ctx->max_w;
    /* Relaxation can transiently form candidate nd = top + w up to V * wmax. */
    int ok = (ctx->num_nodes > 0 && V <= (1u << 18u))
             && (wmax == 0u || (uint64_t)V <= ((1ULL << 46) - 1ULL) / wmax);
    ctx->use_fast_sp = ok ? 1 : 0;
    pthread_mutex_lock(&g_pool.dir_mu);
    atomic_store_explicit(&ctx->dir_ready, 1, memory_order_release);
    pthread_cond_broadcast(&g_pool.dir_cv);
    pthread_mutex_unlock(&g_pool.dir_mu);
}

static void wait_dir_ready(JobCtx *ctx) {
    if (atomic_load_explicit(&ctx->dir_ready, memory_order_acquire)) return;
    for (int s = 0; s < 4096; ++s) {
        spin_hint();
        if (atomic_load_explicit(&ctx->dir_ready, memory_order_acquire)) return;
    }
    pthread_mutex_lock(&g_pool.dir_mu);
    while (atomic_load_explicit(&ctx->dir_ready, memory_order_acquire) == 0) {
        pthread_cond_wait(&g_pool.dir_cv, &g_pool.dir_mu);
    }
    pthread_mutex_unlock(&g_pool.dir_mu);
}

static void publish_dag_ready(JobCtx *ctx) {
    pthread_mutex_lock(&g_pool.dag_mu);
    atomic_store_explicit(&ctx->dag_ready, 1, memory_order_release);
    pthread_cond_broadcast(&g_pool.dag_cv);
    pthread_mutex_unlock(&g_pool.dag_mu);
}

static void wait_dag_ready(JobCtx *ctx) {
    if (atomic_load_explicit(&ctx->dag_ready, memory_order_acquire)) return;
    for (int s = 0; s < 1024; ++s) {
        spin_hint();
        if (atomic_load_explicit(&ctx->dag_ready, memory_order_acquire)) return;
    }
    pthread_mutex_lock(&g_pool.dag_mu);
    while (atomic_load_explicit(&ctx->dag_ready, memory_order_acquire) == 0) {
        pthread_cond_wait(&g_pool.dag_cv, &g_pool.dag_mu);
    }
    pthread_mutex_unlock(&g_pool.dag_mu);
}

/* ===================== Triangle DAG build ===================== */

static void build_triangle_dag(JobCtx *ctx, WorkerScratch *ws) {
    const int32_t V = ctx->num_nodes;
    if (V < 3 || ctx->M_raw < 3u) {
        ctx->num_active_tri = 0;
        ctx->heavy_tri_end = 0;
        atomic_store_explicit(&ctx->has_triangles, 0, memory_order_relaxed);
        publish_dag_ready(ctx);
        return;
    }
    ensure_wx(ws, V);
    uint32_t *w_buf = ws->w_x; /* all-zero invariant */
    const uint32_t *upper_off = ctx->upper_off;
    uint32_t *upper_len = ctx->upper_len;
    SimpleEdge *upper = ctx->upper;
    uint32_t *udeg = ctx->udeg;
    uint32_t *dag_off = ctx->dag_off;
    uint32_t *dag_cur = ctx->dag_cur;

    memset(udeg, 0, (size_t)(V + 1) * sizeof(uint32_t));
    memset(dag_off, 0, (size_t)(V + 1) * sizeof(uint32_t));

    uint32_t M_simple = 0u;
    for (int32_t a = 0; a < V; ++a) {
        uint32_t s = upper_off[a], e = upper_off[a + 1];
        uint32_t len = e - s;
        if (len == 0u) {
            upper_len[a] = 0u;
            continue;
        }
        if (len == 1u) {
            upper_len[a] = 1u;
            udeg[a]++;
            udeg[upper[s].to]++;
            M_simple++;
            continue;
        }
        if (len == 2u) {
            int32_t b0 = upper[s].to;
            int32_t b1 = upper[s + 1].to;
            if (b0 == b1) {
                uint32_t w = upper[s].w < upper[s + 1].w ? upper[s].w : upper[s + 1].w;
                upper[s].to = b0;
                upper[s].w = w;
                upper_len[a] = 1u;
                udeg[a]++;
                udeg[b0]++;
                M_simple++;
            } else {
                upper_len[a] = 2u;
                udeg[a] += 2u;
                udeg[b0]++;
                udeg[b1]++;
                M_simple += 2u;
            }
            continue;
        }
        uint32_t wp = s;
        for (uint32_t i = s; i < e; ++i) {
            int32_t b = upper[i].to;
            uint32_t w = upper[i].w;
            uint32_t cw = w_buf[b];
            if (cw == 0u) {
                w_buf[b] = w;
                upper[wp++].to = b;
            } else if (w < cw) {
                w_buf[b] = w;
            }
        }
        uint32_t ulen = wp - s;
        upper_len[a] = ulen;
        udeg[a] += ulen;
        M_simple += ulen;
        for (uint32_t i = s; i < wp; ++i) {
            int32_t b = upper[i].to;
            upper[i].w = w_buf[b];
            w_buf[b] = 0u;
            udeg[b]++;
        }
    }
    ctx->M_simple = M_simple;

    if (M_simple < 3u) {
        ctx->num_active_tri = 0;
        ctx->heavy_tri_end = 0;
        atomic_store_explicit(&ctx->has_triangles, 0, memory_order_relaxed);
        publish_dag_ready(ctx);
        return;
    }

    /* Orient edges toward the endpoint with smaller udeg; skip udeg < 2 in both passes. */
    for (int32_t a = 0; a < V; ++a) {
        uint32_t s = upper_off[a];
        uint32_t ul = upper_len[a];
        if (udeg[a] < 2u) continue;
        for (uint32_t i = s; i < s + ul; ++i) {
            int32_t b = upper[i].to;
            if (udeg[b] < 2u) continue;
            int32_t from = (udeg[a] <= udeg[b]) ? a : b;
            dag_off[from + 1]++;
        }
    }
    for (int32_t i = 0; i < V; ++i) dag_off[i + 1] += dag_off[i];
    memcpy(dag_cur, dag_off, (size_t)V * sizeof(uint32_t));

    SimpleEdge *dag_edges = ctx->dag_edges;
    for (int32_t a = 0; a < V; ++a) {
        uint32_t s = upper_off[a];
        uint32_t ul = upper_len[a];
        if (udeg[a] < 2u) continue;
        for (uint32_t i = s; i < s + ul; ++i) {
            int32_t b = upper[i].to;
            if (udeg[b] < 2u) continue;
            uint32_t w = upper[i].w;
            if (udeg[a] <= udeg[b]) {
                dag_edges[dag_cur[a]++] = (SimpleEdge){b, w};
            } else {
                dag_edges[dag_cur[b]++] = (SimpleEdge){a, w};
            }
        }
    }

    /* O(V) multi-bucket descending order of active triangle vertices
     * (outdeg >= 2): buckets >=64, 32..63, 16..31, 8..15, 2..7.
     * heavy_tri_end marks the split where per-vertex chunking stops. */
    uint32_t *active = ctx->active_tri;
    int32_t c_ge64 = 0, c_32 = 0, c_16 = 0, c_8 = 0;
    for (int32_t x = 0; x < V; ++x) {
        uint32_t d = dag_off[x + 1] - dag_off[x];
        if (d >= 64u) c_ge64++;
        else if (d >= 32u) c_32++;
        else if (d >= 16u) c_16++;
        else if (d >= 8u) c_8++;
        else if (d >= 2u) { /* bucket 2..7: count not needed */ }
    }
    int32_t o64 = 0;
    int32_t o32 = o64 + c_ge64;
    int32_t o16 = o32 + c_32;
    int32_t o8 = o16 + c_16;
    int32_t o2 = o8 + c_8;
    for (int32_t x = 0; x < V; ++x) {
        uint32_t d = dag_off[x + 1] - dag_off[x];
        if (d >= 64u) active[o64++] = (uint32_t)x;
        else if (d >= 32u) active[o32++] = (uint32_t)x;
        else if (d >= 16u) active[o16++] = (uint32_t)x;
        else if (d >= 8u) active[o8++] = (uint32_t)x;
        else if (d >= 2u) active[o2++] = (uint32_t)x;
    }
    ctx->num_active_tri = o2;
    ctx->heavy_tri_end = o16; /* vertices with outdeg >= 16 get chunk = 1 */

    atomic_store_explicit(&ctx->has_triangles, (o2 > 0) ? 1 : 0, memory_order_relaxed);
    publish_dag_ready(ctx);
}

/* ===================== Per-worker drivers ===================== */

static void run_triangles(JobCtx *ctx, WorkerScratch *ws) {
    ensure_wx(ws, ctx->num_nodes);
    const int32_t n_act = ctx->num_active_tri;
    const int32_t heavy_end = ctx->heavy_tri_end;
    const uint32_t *active = ctx->active_tri;
    const uint32_t *dag_off = ctx->dag_off;
    const SimpleEdge *dag_edges = ctx->dag_edges;
    uint32_t *w_x = ws->w_x;

    uint64_t local_cnt = 0u, local_wsum = 0u;
    int32_t i0 = 0;
    for (;;) {
        int32_t chunk = (i0 < heavy_end) ? 1 : 16;
        i0 = atomic_fetch_add_explicit(&ctx->next_tri_v, chunk, memory_order_relaxed);
        if (i0 >= n_act) break;
        int32_t i1 = i0 + chunk;
        if (i1 > n_act) i1 = n_act;

        for (int32_t ai = i0; ai < i1; ++ai) {
            int32_t x = (int32_t)active[ai];
            uint32_t xs = dag_off[x], xe = dag_off[x + 1];

            for (uint32_t i = xs; i < xe; ++i) {
                w_x[dag_edges[i].to] = dag_edges[i].w;
            }

            for (uint32_t i = xs; i < xe; ++i) {
                int32_t y = dag_edges[i].to;
                uint32_t ys = dag_off[y], ye = dag_off[y + 1];
                if (ys == ye) continue;
                uint64_t y_cnt = 0u;
                uint64_t y_sum = 0u;
                uint32_t j = ys;
                for (; j + 4u <= ye; j += 4u) {
                    const SimpleEdge *e0 = &dag_edges[j];
                    const SimpleEdge *e1 = &dag_edges[j + 1u];
                    const SimpleEdge *e2 = &dag_edges[j + 2u];
                    const SimpleEdge *e3 = &dag_edges[j + 3u];
                    uint32_t wx0 = w_x[e0->to];
                    uint32_t wx1 = w_x[e1->to];
                    uint32_t wx2 = w_x[e2->to];
                    uint32_t wx3 = w_x[e3->to];
                    uint64_t m0 = (0ULL - (uint64_t)(wx0 != 0u));
                    uint64_t m1 = (0ULL - (uint64_t)(wx1 != 0u));
                    uint64_t m2 = (0ULL - (uint64_t)(wx2 != 0u));
                    uint64_t m3 = (0ULL - (uint64_t)(wx3 != 0u));
                    y_cnt += (uint64_t)(wx0 != 0u) + (uint64_t)(wx1 != 0u)
                           + (uint64_t)(wx2 != 0u) + (uint64_t)(wx3 != 0u);
                    y_sum += ((uint64_t)wx0 + ((uint64_t)e0->w & m0))
                           + ((uint64_t)wx1 + ((uint64_t)e1->w & m1))
                           + ((uint64_t)wx2 + ((uint64_t)e2->w & m2))
                           + ((uint64_t)wx3 + ((uint64_t)e3->w & m3));
                }
                for (; j < ye; ++j) {
                    uint32_t wxz = w_x[dag_edges[j].to];
                    uint64_t hit = (wxz != 0u);
                    uint64_t mask = 0ULL - hit;
                    y_cnt += hit;
                    y_sum += (uint64_t)wxz + ((uint64_t)dag_edges[j].w & mask);
                }
                local_cnt += y_cnt;
                local_wsum += y_sum + y_cnt * (uint64_t)dag_edges[i].w;
            }

            for (uint32_t i = xs; i < xe; ++i) {
                w_x[dag_edges[i].to] = 0u;
            }
        }
    }
    ws->tri_cnt = local_cnt;
    ws->tri_wsum = local_wsum;
}

static void build_adj_one(JobCtx *ctx, int dir) {
    const int32_t V = ctx->num_nodes;
    const int32_t E = ctx->num_edges;
    const GraphEdge *edges = ctx->edges;
    uint32_t *off = dir ? ctx->bwd_off : ctx->fwd_off;
    uint32_t *cur = dir ? ctx->bwd_cur : ctx->fwd_cur;
    DirEdge *adj = dir ? ctx->bwd_edges : ctx->fwd_edges;
    uint8_t *tmask = dir ? ctx->bwd_tmask : ctx->fwd_tmask;
    const int onehot = ctx->onehot_tags;

    memset(off, 0, (size_t)(V + 1) * sizeof(uint32_t));
    memset(tmask, 0, (size_t)V * sizeof(uint8_t));
    if (!dir) {
        uint32_t max_w = 0u;
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u, v = edges[e].v;
            if (u == v) continue;
            off[u + 1]++;
            uint32_t w = edges[e].w;
            if (w > max_w) max_w = w;
        }
        ctx->max_w = max_w;
    } else {
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u, v = edges[e].v;
            if (u == v) continue;
            off[v + 1]++;
        }
    }
    /* Prefix sum + initialize cur in one pass (no memcpy). */
    uint32_t acc = 0u;
    for (int32_t i = 0; i < V; ++i) {
        uint32_t d = off[i + 1];
        off[i] = acc;
        cur[i] = acc;
        acc += d;
    }
    off[V] = acc;

    if (onehot) {
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u, v = edges[e].v;
            if (u == v) continue;
            uint32_t w = edges[e].w;
            uint32_t tag = (uint32_t)(edges[e].tag & 7u);
            uint32_t bit = 1u << tag;
            if (!dir) {
                uint32_t fi = cur[u]++;
                adj[fi].to_tag = ((uint32_t)v << 8) | bit;
                adj[fi].w = w;
                tmask[u] |= (uint8_t)bit;
            } else {
                uint32_t bi = cur[v]++;
                adj[bi].to_tag = ((uint32_t)u << 8) | bit;
                adj[bi].w = w;
                tmask[v] |= (uint8_t)bit;
            }
        }
    } else {
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u, v = edges[e].v;
            if (u == v) continue;
            uint32_t w = edges[e].w;
            uint32_t tag = (uint32_t)(edges[e].tag & 7u);
            if (!dir) {
                uint32_t fi = cur[u]++;
                adj[fi].to_tag = ((uint32_t)v << 3) | tag;
                adj[fi].w = w;
                tmask[u] |= (uint8_t)(1u << tag);
            } else {
                uint32_t bi = cur[v]++;
                adj[bi].to_tag = ((uint32_t)u << 3) | tag;
                adj[bi].w = w;
                tmask[v] |= (uint8_t)(1u << tag);
            }
        }
    }
}

static void build_upper_one(JobCtx *ctx) {
    const int32_t V = ctx->num_nodes;
    const int32_t E = ctx->num_edges;
    const GraphEdge *edges = ctx->edges;
    uint32_t *off = ctx->upper_off;
    uint32_t *cur = ctx->upper_cur;
    SimpleEdge *up = ctx->upper;

    memset(off, 0, (size_t)(V + 1) * sizeof(uint32_t));
    for (int32_t e = 0; e < E; ++e) {
        int32_t u = edges[e].u, v = edges[e].v;
        if (u == v) continue;
        if ((edges[e].tag & 7u) == 7u) continue;
        int32_t a = u < v ? u : v;
        off[a + 1]++;
    }
    uint32_t acc = 0u;
    for (int32_t i = 0; i < V; ++i) {
        uint32_t d = off[i + 1];
        off[i] = acc;
        cur[i] = acc;
        acc += d;
    }
    off[V] = acc;
    ctx->M_raw = acc;

    for (int32_t e = 0; e < E; ++e) {
        int32_t u = edges[e].u, v = edges[e].v;
        if (u == v) continue;
        if ((edges[e].tag & 7u) == 7u) continue;
        int32_t a = u < v ? u : v;
        int32_t b = u < v ? v : u;
        uint32_t ui = cur[a]++;
        up[ui].to = b;
        up[ui].w = edges[e].w;
    }
}

static void run_phase_a(JobCtx *ctx, WorkerScratch *ws) {
    const int32_t ntasks = ctx->num_tasks;
    const int use_fast = ctx->use_fast_sp;
    for (;;) {
        int32_t ti = atomic_fetch_add_explicit(&ctx->next_task, 1, memory_order_relaxed);
        if (ti >= ntasks) break;
        PathTask t = ctx->tasks[ti];
        if (t.is_multi) {
            if (use_fast) solve_multi_fast(ctx, ws, t.start, t.end, t.is_multi == 2 ? 1 : 0);
            else solve_multi_wide(ctx, ws, t.start, t.end, t.is_multi == 2 ? 1 : 0);
        } else {
            int32_t i = ctx->qidx[t.start];
            UniqueQuery *uq = &ctx->uq[i];
            if (ctx->use_fast_sp) uq->ans = solve_bidir_fast(ctx, ws, uq->src, uq->dst, uq->fmask);
            else uq->ans = solve_bidir_wide(ctx, ws, uq->src, uq->dst, uq->fmask);
        }
    }
}

static void finish_triangles(JobCtx *ctx, WorkerScratch *ws) {
    if (ctx->need_tri_dag) {
        wait_dag_ready(ctx);
        if (atomic_load_explicit(&ctx->has_triangles, memory_order_relaxed)) {
            run_triangles(ctx, ws);
        }
    }
}

/* Unified per-thread driver. Three regimes by T:
 *   T == 1 : serial build + phase A + triangles.
 *   T == 2 : tid0 builds fwd, tid1 builds bwd -> 2nd finisher publishes dir_ready
 *            -> both run phase A -> both run triangles (tid0 also built dag).
 *   T >= 3 : tid0 builds fwd + max_w, tid1 builds bwd -> 2nd of {tid0,tid1} publishes
 *            dir_ready -> tid0,tid1,tid3..T-1 run phase A, tid2 builds upper+dag
 *            concurrently (publish_dag_ready) and then helps phase A once dir_ready. */
static void worker_execute(int tid, JobCtx *ctx) {
    WorkerScratch *ws = &ctx->workers[tid];
    ws->tri_cnt = 0u;
    ws->tri_wsum = 0u;

    if (ctx->num_threads == 1) {
        build_adj_one(ctx, 0);
        build_adj_one(ctx, 1);
        build_upper_one(ctx);
        publish_dir_ready(ctx);
        if (ctx->need_tri_dag) build_triangle_dag(ctx, ws);
        run_phase_a(ctx, ws);
        if (ctx->need_tri_dag && atomic_load_explicit(&ctx->has_triangles, memory_order_relaxed)) {
            run_triangles(ctx, ws);
        }
        return;
    }

    if (ctx->num_threads == 2) {
        if (tid == 0) {
            build_adj_one(ctx, 0);
            build_upper_one(ctx);
        } else {
            build_adj_one(ctx, 1);
        }
        int prev = atomic_fetch_add_explicit(&ctx->dir_done, 1, memory_order_acq_rel);
        if (prev == 1) {
            publish_dir_ready(ctx);
        } else {
            wait_dir_ready(ctx);
        }
        if (tid == 0) {
            if (ctx->need_tri_dag) build_triangle_dag(ctx, ws);
            run_phase_a(ctx, ws);
            if (ctx->need_tri_dag && atomic_load_explicit(&ctx->has_triangles, memory_order_relaxed)) {
                run_triangles(ctx, ws);
            }
        } else {
            run_phase_a(ctx, ws);
            finish_triangles(ctx, ws);
        }
        return;
    }

    /* T >= 3 */
    if (tid == 0) {
        build_adj_one(ctx, 0);
        int prev = atomic_fetch_add_explicit(&ctx->dir_done, 1, memory_order_acq_rel);
        if (prev == 1) {
            publish_dir_ready(ctx);
        } else {
            wait_dir_ready(ctx);
        }
        run_phase_a(ctx, ws);
        finish_triangles(ctx, ws);
        return;
    }
    if (tid == 1) {
        build_adj_one(ctx, 1);
        int prev = atomic_fetch_add_explicit(&ctx->dir_done, 1, memory_order_acq_rel);
        if (prev == 1) {
            publish_dir_ready(ctx);
        } else {
            wait_dir_ready(ctx);
        }
        run_phase_a(ctx, ws);
        finish_triangles(ctx, ws);
        return;
    }
    if (tid == 2) {
        if (ctx->need_tri_dag) {
            build_upper_one(ctx);
            build_triangle_dag(ctx, ws);
            if (atomic_load_explicit(&ctx->has_triangles, memory_order_relaxed)) {
                run_triangles(ctx, ws);
            }
        } else {
            publish_dag_ready(ctx);
        }
        wait_dir_ready(ctx);
        run_phase_a(ctx, ws);
        return;
    }
    /* tid >= 3 */
    wait_dir_ready(ctx);
    run_phase_a(ctx, ws);
    finish_triangles(ctx, ws);
}

/* ===================== Persistent thread pool ===================== */

static void *worker_thread_main(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint64_t my_gen = 0;
    pthread_mutex_lock(&g_pool.mu);
    for (;;) {
        while (!g_pool.shutdown && g_pool.gen == my_gen) {
            pthread_cond_wait(&g_pool.cv_start, &g_pool.mu);
        }
        if (g_pool.shutdown) {
            pthread_mutex_unlock(&g_pool.mu);
            return NULL;
        }
        my_gen = g_pool.gen;
        JobCtx *ctx = g_pool.ctx;
        pthread_mutex_unlock(&g_pool.mu);

        worker_execute(tid, ctx);

        pthread_mutex_lock(&g_pool.mu);
        if (--g_pool.active_workers == 0) {
            pthread_cond_signal(&g_pool.cv_done);
        }
    }
}

static void pool_shutdown(void) {
    pthread_mutex_lock(&g_pool.mu);
    if (!g_pool.started) {
        pthread_mutex_unlock(&g_pool.mu);
        return;
    }
    g_pool.shutdown = 1;
    pthread_cond_broadcast(&g_pool.cv_start);
    pthread_mutex_unlock(&g_pool.mu);
    for (int t = 1; t < g_pool.num_threads; ++t) {
        pthread_join(g_pool.tids[t], NULL);
    }
    pthread_mutex_lock(&g_pool.mu);
    g_pool.started = 0;
    g_pool.shutdown = 0;
    pthread_mutex_unlock(&g_pool.mu);
}

static void pool_ensure_started(void) {
    if (g_pool.started) return;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int T = (ncpu < 1) ? 1 : (ncpu > 16 ? 16 : (int)ncpu);
    g_pool.num_threads = T;
    g_pool.active_workers = 0;
    g_pool.shutdown = 0;
    pthread_mutex_lock(&g_pool.mu);
    for (int t = 1; t < T; ++t) {
        if (pthread_create(&g_pool.tids[t], NULL, worker_thread_main,
                           (void *)(intptr_t)t) != 0) {
            g_pool.num_threads = t;
            break;
        }
    }
    pthread_mutex_unlock(&g_pool.mu);
    g_pool.started = 1;
    atexit(pool_shutdown);
}

/* ===================== Persistent buffers ===================== */

/* Single 128B-aligned slab holding all node-indexed uint32 arrays.
 * Every slice has stride = align32(g_node_cap) so slices start on 128B
 * boundaries and there is no shared-capacity aliasing bug. */
static uint32_t *g_fwd_off = NULL;
static uint32_t *g_bwd_off = NULL;
static uint32_t *g_upper_off = NULL;
static uint32_t *g_upper_len = NULL;
static uint32_t *g_udeg = NULL;
static uint32_t *g_dag_off = NULL;
static uint32_t *g_fwd_cur = NULL;
static uint32_t *g_bwd_cur = NULL;
static uint32_t *g_upper_cur = NULL;
static uint32_t *g_dag_cur = NULL;
static uint32_t *g_active_tri = NULL;
static size_t g_node_cap = 0;
static size_t g_node_stride = 0;
static uint32_t *g_node_slab = NULL;

static uint8_t *g_fwd_tmask = NULL;
static uint8_t *g_bwd_tmask = NULL;
static size_t g_tmask_cap = 0;

static DirEdge *g_fwd_edges = NULL;
static DirEdge *g_bwd_edges = NULL;
static SimpleEdge *g_upper = NULL;
static SimpleEdge *g_dag_edges = NULL;
static size_t g_fwd_cap = 0, g_bwd_cap = 0, g_upper_cap = 0, g_dag_cap = 0;

static QueryKey *g_qkeys = NULL;
static size_t g_qkeys_cap = 0;
static QueryAlias *g_aliases = NULL;
static size_t g_aliases_cap = 0;
static UniqueQuery *g_uq = NULL;
static size_t g_uq_cap = 0;
static PathTask *g_tasks = NULL;
static size_t g_tasks_cap = 0;
static int32_t *g_single_idx = NULL;
static size_t g_single_cap = 0;
static int32_t *g_qidx = NULL;
static size_t g_qidx_cap = 0;

static void ensure_node_arrays(size_t need) {
    if (g_node_cap >= need && g_node_slab) return;
    size_t nc = need < 64 ? 64 : need;
    size_t stride = (nc + 31u) & ~(size_t)31u;
    size_t bytes = 11u * stride * sizeof(uint32_t);
    free(g_node_slab);
    g_node_slab = (uint32_t *)xmalloc_aligned(128, bytes);
    g_node_cap = nc;
    g_node_stride = stride;
    g_fwd_off    = g_node_slab + 0u * stride;
    g_bwd_off    = g_node_slab + 1u * stride;
    g_upper_off  = g_node_slab + 2u * stride;
    g_upper_len  = g_node_slab + 3u * stride;
    g_udeg       = g_node_slab + 4u * stride;
    g_dag_off    = g_node_slab + 5u * stride;
    g_fwd_cur    = g_node_slab + 6u * stride;
    g_bwd_cur    = g_node_slab + 7u * stride;
    g_upper_cur  = g_node_slab + 8u * stride;
    g_dag_cur    = g_node_slab + 9u * stride;
    g_active_tri = g_node_slab + 10u * stride;
    if (g_tmask_cap < need || !g_fwd_tmask) {
        size_t tc = need < 64 ? 64 : need;
        free(g_fwd_tmask);
        free(g_bwd_tmask);
        g_fwd_tmask = (uint8_t *)xmalloc_aligned(128, tc);
        g_bwd_tmask = (uint8_t *)xmalloc_aligned(128, tc);
        g_tmask_cap = tc;
    }
}

static void ensure_edges(void **p, size_t *cap, size_t need, size_t esz) {
    if (*cap >= need && *p) return;
    size_t nc = *cap ? *cap : 1024;
    while (nc < need) nc <<= 1;
    *p = xrealloc(*p, nc * esz);
    *cap = nc;
}

static int cmp_qkeys(const void *a, const void *b) {
    const QueryKey *x = (const QueryKey *)a;
    const QueryKey *y = (const QueryKey *)b;
    if (x->src != y->src) return (x->src < y->src) ? -1 : 1;
    if (x->fmask != y->fmask) return (x->fmask < y->fmask) ? -1 : 1;
    if (x->dst != y->dst) return (x->dst < y->dst) ? -1 : 1;
    return 0;
}

static int cmp_single_by_pop(const void *a, const void *b) {
    int32_t ia = *(const int32_t *)a;
    int32_t ib = *(const int32_t *)b;
    int pa = __builtin_popcount(g_uq[ia].fmask);
    int pb = __builtin_popcount(g_uq[ib].fmask);
    if (pa != pb) return (pa < pb) ? -1 : 1;
    return (ia < ib) ? -1 : (ia > ib ? 1 : 0);
}

static int cmp_single_by_dst_fmask(const void *a, const void *b) {
    int32_t ia = *(const int32_t *)a;
    int32_t ib = *(const int32_t *)b;
    const UniqueQuery *x = &g_uq[ia];
    const UniqueQuery *y = &g_uq[ib];
    if (x->dst != y->dst) return (x->dst < y->dst) ? -1 : 1;
    if (x->fmask != y->fmask) return (x->fmask < y->fmask) ? -1 : 1;
    return 0;
}

/* ===================== Main entry ===================== */

void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
) {
    if (num_nodes <= 0 || num_edges <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0u : UINT64_MAX;
        }
        out_result->triangle_count = 0u;
        out_result->triangle_weight_sum = 0u;
        return;
    }

    pthread_mutex_lock(&g_api_lock);

    const int32_t V = num_nodes;

    /* ---- Step 1: query preprocessing / dedup ---- */
    size_t n_qkeys = 0;
    if (num_queries > 0) {
        ensure_edges((void **)&g_qkeys, &g_qkeys_cap, (size_t)num_queries, sizeof(QueryKey));
        for (int32_t q = 0; q < num_queries; ++q) {
            int32_t src = queries[q].src, dst = queries[q].dst;
            uint32_t fmask = (uint32_t)queries[q].forbidden_mask;
            if (src == dst) { out_dist[q] = 0u; continue; }
            if (fmask == 0xFFu) { out_dist[q] = UINT64_MAX; continue; }
            g_qkeys[n_qkeys].src = src;
            g_qkeys[n_qkeys].dst = dst;
            g_qkeys[n_qkeys].fmask = fmask;
            g_qkeys[n_qkeys].orig_idx = q;
            n_qkeys++;
        }
    }
    if (n_qkeys > 1) qsort(g_qkeys, n_qkeys, sizeof(QueryKey), cmp_qkeys);

    ensure_edges((void **)&g_uq, &g_uq_cap, n_qkeys < 1 ? 1 : n_qkeys, sizeof(UniqueQuery));
    ensure_edges((void **)&g_aliases, &g_aliases_cap, n_qkeys < 1 ? 1 : n_qkeys, sizeof(QueryAlias));
    ensure_edges((void **)&g_tasks, &g_tasks_cap, n_qkeys < 1 ? 1 : n_qkeys, sizeof(PathTask));
    ensure_edges((void **)&g_single_idx, &g_single_cap, n_qkeys < 1 ? 1 : n_qkeys, sizeof(int32_t));

    int32_t U = 0, n_alias = 0;
    for (size_t i = 0; i < n_qkeys;) {
        size_t j = i;
        while (j < n_qkeys && g_qkeys[j].src == g_qkeys[i].src &&
               g_qkeys[j].fmask == g_qkeys[i].fmask &&
               g_qkeys[j].dst == g_qkeys[i].dst) j++;
        g_uq[U].src = g_qkeys[i].src;
        g_uq[U].dst = g_qkeys[i].dst;
        g_uq[U].fmask = g_qkeys[i].fmask;
        g_uq[U].ans = UINT64_MAX;
        for (size_t k = i; k < j; ++k) {
            g_aliases[n_alias].unique_idx = U;
            g_aliases[n_alias].orig_idx = g_qkeys[k].orig_idx;
            n_alias++;
        }
        U++;
        i = j;
    }

    /* ---- Task splitting ----
     * g_uq is sorted by (src, fmask, dst).
     * 1) Groups with same (src, fmask) and size >= MULTI_THRESH: forward multi-target.
     * 2) Remaining singles: regroup by (dst, fmask), size >= MULTI_THRESH -> reverse multi-source.
     * 3) Rest: singles sorted by popcount(fmask) ascending (heaviest first, LPT). */
    const int32_t MULTI_THRESH = 24;
    ensure_edges((void **)&g_qidx, &g_qidx_cap, n_qkeys < 1 ? 1 : n_qkeys, sizeof(int32_t));

    int32_t n_tasks = 0;
    int32_t qpos = 0;
    int32_t n_single_a = 0;

    /* 1) forward multi-target groups */
    for (int32_t i = 0; i < U;) {
        int32_t j = i;
        while (j < U && g_uq[j].src == g_uq[i].src && g_uq[j].fmask == g_uq[i].fmask) j++;
        if (j - i >= MULTI_THRESH) {
            int32_t s0 = qpos;
            for (int32_t k = i; k < j; ++k) g_qidx[qpos++] = k;
            g_tasks[n_tasks++] = (PathTask){1, s0, qpos};
        } else {
            for (int32_t k = i; k < j; ++k) g_single_idx[n_single_a++] = k;
        }
        i = j;
    }

    /* 2) reverse multi-source groups among leftover singles (sort by dst, fmask) */
    int32_t n_rem = 0;
    if (n_single_a > 1) {
        qsort(g_single_idx, (size_t)n_single_a, sizeof(int32_t), cmp_single_by_dst_fmask);
        int32_t i = 0;
        while (i < n_single_a) {
            int32_t j = i + 1;
            int32_t d0 = g_uq[g_single_idx[i]].dst;
            uint32_t f0 = g_uq[g_single_idx[i]].fmask;
            while (j < n_single_a &&
                   g_uq[g_single_idx[j]].dst == d0 &&
                   g_uq[g_single_idx[j]].fmask == f0) j++;
            if (j - i >= MULTI_THRESH) {
                int32_t s0 = qpos;
                for (int32_t k = i; k < j; ++k) g_qidx[qpos++] = g_single_idx[k];
                g_tasks[n_tasks++] = (PathTask){2, s0, qpos};
            } else {
                for (int32_t k = i; k < j; ++k) g_single_idx[n_rem++] = g_single_idx[k];
            }
            i = j;
        }
        n_single_a = n_rem;
    }

    /* 3) leftover singles: heaviest first (popcount(fmask) ascending) */
    if (n_single_a > 1) {
        qsort(g_single_idx, (size_t)n_single_a, sizeof(int32_t), cmp_single_by_pop);
    }
    for (int32_t s = 0; s < n_single_a; ++s) {
        int32_t s0 = qpos;
        g_qidx[qpos++] = g_single_idx[s];
        g_tasks[n_tasks++] = (PathTask){0, s0, qpos};
    }
    const int32_t num_tasks = n_tasks;

    /* ---- Step 2: node & edge arrays (pre-size on num_edges) ---- */
    ensure_node_arrays((size_t)V + 1);
    {
        size_t ecap = (size_t)num_edges < 1 ? 1 : (size_t)num_edges;
        ensure_edges((void **)&g_fwd_edges, &g_fwd_cap, ecap, sizeof(DirEdge));
        ensure_edges((void **)&g_bwd_edges, &g_bwd_cap, ecap, sizeof(DirEdge));
        ensure_edges((void **)&g_upper, &g_upper_cap, ecap, sizeof(SimpleEdge));
        ensure_edges((void **)&g_dag_edges, &g_dag_cap, ecap, sizeof(SimpleEdge));
    }

    /* ---- Step 3: thread pool ---- */
    const int need_tri_dag = (V >= 3) ? 1 : 0;
    int onehot_tags = (V <= (1 << 24)) ? 1 : 0;

    const int use_threads = !(num_edges < 2048 && num_tasks < 16);
    if (use_threads) pool_ensure_started();
    int T = use_threads ? g_pool.num_threads : 1;
    if (T < 1) T = 1;

    JobCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.num_nodes = V;
    ctx.num_edges = num_edges;
    ctx.edges = edges;
    ctx.fwd_off = g_fwd_off;
    ctx.bwd_off = g_bwd_off;
    ctx.upper_off = g_upper_off;
    ctx.upper_len = g_upper_len;
    ctx.udeg = g_udeg;
    ctx.dag_off = g_dag_off;
    ctx.fwd_cur = g_fwd_cur;
    ctx.bwd_cur = g_bwd_cur;
    ctx.upper_cur = g_upper_cur;
    ctx.dag_cur = g_dag_cur;
    ctx.active_tri = g_active_tri;
    ctx.num_active_tri = 0;
    ctx.heavy_tri_end = 0;
    ctx.fwd_tmask = g_fwd_tmask;
    ctx.bwd_tmask = g_bwd_tmask;
    ctx.fwd_edges = g_fwd_edges;
    ctx.bwd_edges = g_bwd_edges;
    ctx.upper = g_upper;
    ctx.dag_edges = g_dag_edges;
    ctx.M_raw = 0u;
    ctx.M_simple = 0u;
    ctx.max_w = 0u;
    ctx.uq = g_uq;
    ctx.tasks = g_tasks;
    ctx.qidx = g_qidx;
    ctx.num_tasks = num_tasks;
    ctx.need_tri_dag = need_tri_dag;
    ctx.use_fast_sp = 0;
    ctx.onehot_tags = onehot_tags;
    atomic_init(&ctx.next_task, 0);
    atomic_init(&ctx.next_tri_v, 0);
    atomic_init(&ctx.dir_done, 0);
    atomic_init(&ctx.dir_ready, 0);
    atomic_init(&ctx.dag_ready, 0);
    atomic_init(&ctx.has_triangles, 0);
    ctx.workers = g_pool.workers;

    ctx.num_threads = T;

    if (T == 1) {
        worker_execute(0, &ctx);
    } else {
        pthread_mutex_lock(&g_pool.mu);
        g_pool.ctx = &ctx;
        g_pool.active_workers = T - 1;
        g_pool.gen++;
        pthread_cond_broadcast(&g_pool.cv_start);
        pthread_mutex_unlock(&g_pool.mu);

        worker_execute(0, &ctx);

        pthread_mutex_lock(&g_pool.mu);
        while (g_pool.active_workers > 0) pthread_cond_wait(&g_pool.cv_done, &g_pool.mu);
        pthread_mutex_unlock(&g_pool.mu);
    }

    /* ---- Result write-back ---- */
    for (int32_t i = 0; i < n_alias; ++i) {
        out_dist[g_aliases[i].orig_idx] = g_uq[g_aliases[i].unique_idx].ans;
    }

    uint64_t tc = 0, tw = 0;
    for (int t = 0; t < T; ++t) {
        tc += g_pool.workers[t].tri_cnt;
        tw += g_pool.workers[t].tri_wsum;
    }
    out_result->triangle_count = tc;
    out_result->triangle_weight_sum = tw;

    pthread_mutex_unlock(&g_api_lock);
}
