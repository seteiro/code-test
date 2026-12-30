#include "contract.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

/* ------------------------------------------------------------------ */
/* Common helpers                                                      */
/* ------------------------------------------------------------------ */

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) abort();
    return p;
}

static void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) abort();
    return p;
}

typedef struct {
    int32_t mask;
    int32_t rev;
    int32_t start;
    int32_t head;
    int32_t nq;
    int32_t bidir;
    int64_t cost;
} QueryTask;

/* ------------------------------------------------------------------ */
/* CSR graph build — compressed 8-byte edges, one scan for both dirs   */
/* ------------------------------------------------------------------ */

#define TAG_SHIFT 24
#define TAG_MASK  0x00FFFFFFu

typedef struct {
    uint32_t to_tag; /* (tag << 24) | to */
    uint32_t w;
} DirEdge;

static void build_csr_both(
    int32_t V,
    int32_t E,
    const GraphEdge *edges,
    int32_t **offF_out,
    DirEdge **adjF_out,
    int32_t **offR_out,
    DirEdge **adjR_out
) {
    int32_t *degF = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
    int32_t *degR = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));

    for (int32_t e = 0; e < E; ++e) {
        degF[edges[e].u]++;
        degR[edges[e].v]++;
    }

    int32_t *offF = (int32_t *)xmalloc((size_t)(V + 1) * sizeof(int32_t));
    int32_t *offR = (int32_t *)xmalloc((size_t)(V + 1) * sizeof(int32_t));
    offF[0] = 0;
    offR[0] = 0;
    for (int32_t i = 0; i < V; ++i) {
        offF[i + 1] = offF[i] + degF[i];
        offR[i + 1] = offR[i] + degR[i];
    }

    DirEdge *adjF = (DirEdge *)xmalloc((size_t)E * sizeof(DirEdge));
    DirEdge *adjR = (DirEdge *)xmalloc((size_t)E * sizeof(DirEdge));

    memset(degF, 0, (size_t)V * sizeof(int32_t));
    memset(degR, 0, (size_t)V * sizeof(int32_t));

    for (int32_t e = 0; e < E; ++e) {
        const GraphEdge *ge = &edges[e];
        uint32_t tg = ((uint32_t)ge->tag & 0xFFu) << TAG_SHIFT;
        int32_t u = ge->u, v = ge->v;
        int32_t pf = offF[u] + degF[u]++;
        adjF[pf].to_tag = tg | ((uint32_t)v & TAG_MASK);
        adjF[pf].w = ge->w;
        int32_t pr = offR[v] + degR[v]++;
        adjR[pr].to_tag = tg | ((uint32_t)u & TAG_MASK);
        adjR[pr].w = ge->w;
    }

    free(degF);
    free(degR);
    *offF_out = offF;
    *adjF_out = adjF;
    *offR_out = offR;
    *adjR_out = adjR;
}

/* ------------------------------------------------------------------ */
/* Radix heap (65 buckets, monotone keys)                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t key;
    int32_t v;
} RNode;

typedef struct {
    RNode *b[65];
    size_t sz[65];
    size_t cap[65];
    uint64_t last;
    size_t total;
} RadixHeap;

static inline int rh_idx(uint64_t key, uint64_t last) {
    uint64_t x = key ^ last;
    return x ? 64 - __builtin_clzll(x) : 0;
}

static void rh_clear(RadixHeap *h) {
    memset(h->sz, 0, sizeof(h->sz));
    h->last = 0;
    h->total = 0;
}

static void rh_free(RadixHeap *h) {
    for (int i = 0; i < 65; ++i) {
        free(h->b[i]);
        h->b[i] = NULL;
        h->cap[i] = 0;
        h->sz[i] = 0;
    }
    h->total = 0;
    h->last = 0;
}

static void rh_init(RadixHeap *h) {
    memset(h, 0, sizeof(*h));
}

static inline void rh_push(RadixHeap *h, uint64_t key, int32_t v) {
    int i = rh_idx(key, h->last);
    size_t s = h->sz[i];
    if (s == h->cap[i]) {
        size_t nc = h->cap[i] ? h->cap[i] * 2 : 64;
        RNode *nb = (RNode *)realloc(h->b[i], nc * sizeof(RNode));
        if (!nb) abort();
        h->b[i] = nb;
        h->cap[i] = nc;
    }
    h->b[i][s].key = key;
    h->b[i][s].v = v;
    h->sz[i] = s + 1;
    h->total++;
}

static inline int rh_pop(RadixHeap *h, uint64_t *key_out, int32_t *v_out) {
    if (h->total == 0) return 0;
    if (h->sz[0] == 0) {
        int i = 1;
        while (i < 65 && h->sz[i] == 0) ++i;
        if (i == 65) return 0;
        RNode *src = h->b[i];
        size_t n = h->sz[i];
        uint64_t newlast = src[0].key;
        for (size_t k = 1; k < n; ++k) {
            if (src[k].key < newlast) newlast = src[k].key;
        }
        h->last = newlast;
        /* Move all elements out of bucket i, then reset its size. */
        h->sz[i] = 0;
        for (size_t k = 0; k < n; ++k) {
            uint64_t kk = src[k].key;
            int idx = rh_idx(kk, newlast);
            /* idx <= i-1 always holds because kk < 2^i and newlast >= old_last */
            if (idx == i) idx = i - 1; /* defensive; should not happen */
            size_t s = h->sz[idx];
            if (s == h->cap[idx]) {
                size_t nc = h->cap[idx] ? h->cap[idx] * 2 : 64;
                RNode *nb = (RNode *)realloc(h->b[idx], nc * sizeof(RNode));
                if (!nb) abort();
                h->b[idx] = nb;
                h->cap[idx] = nc;
            }
            h->b[idx][s] = src[k];
            h->sz[idx] = s + 1;
        }
    }
    size_t s = h->sz[0] - 1;
    RNode nd = h->b[0][s];
    h->sz[0] = s;
    h->total--;
    *key_out = nd.key;
    *v_out = nd.v;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Shortest paths: parallel grouped Dijkstra + bidirectional           */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t V;
    int32_t ntasks;
    const QueryTask *tasks;
    const int32_t *task_next_q;
    const PathQuery *queries;
    uint64_t *out_dist;
    const int32_t *offF;
    const int32_t *offR;
    const DirEdge *adjF;
    const DirEdge *adjR;
    atomic_int next_task;
} SpContext;

static void sp_worker(SpContext *ctx) {
    const int32_t V = ctx->V;
    uint64_t *dist = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
    uint64_t *distB = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
    uint8_t *is_target = (uint8_t *)xmalloc((size_t)V * sizeof(uint8_t));
    RadixHeap hF, hB;
    rh_init(&hF);
    rh_init(&hB);

    for (;;) {
        int t = atomic_fetch_add_explicit(&ctx->next_task, 1, memory_order_relaxed);
        if (t >= ctx->ntasks) break;
        const QueryTask *task = &ctx->tasks[t];

        const uint32_t forbidden = (uint32_t)task->mask;

        if (task->bidir) {
            /* singleton query: bidirectional Dijkstra */
            int32_t q = task->head;
            int32_t src = ctx->queries[q].src;
            int32_t dst = ctx->queries[q].dst;
            if (src == dst) { ctx->out_dist[q] = 0; continue; }

            memset(dist, 0xFF, (size_t)V * sizeof(uint64_t));
            memset(distB, 0xFF, (size_t)V * sizeof(uint64_t));
            rh_clear(&hF);
            rh_clear(&hB);
            dist[src] = 0;
            distB[dst] = 0;
            rh_push(&hF, 0, src);
            rh_push(&hB, 0, dst);

            uint64_t best = UINT64_MAX;
            uint64_t lbF = 0, lbB = 0;

            while (hF.total > 0 && hB.total > 0) {
                if (best != UINT64_MAX &&
                    (uint64_t)(lbF + lbB) >= best) break;
                if (lbF <= lbB) {
                    uint64_t df; int32_t u;
                    if (!rh_pop(&hF, &df, &u)) break;
                    lbF = df;
                    if (df != dist[u]) continue;
                    int32_t b = ctx->offF[u], e = ctx->offF[u + 1];
                    for (int32_t i = b; i < e; ++i) {
                        uint32_t tt = ctx->adjF[i].to_tag;
                        if ((forbidden >> (tt >> TAG_SHIFT)) & 1u) continue;
                        int32_t v = (int32_t)(tt & TAG_MASK);
                        uint64_t nd = df + (uint64_t)ctx->adjF[i].w;
                        if (nd < dist[v]) {
                            if (distB[v] != UINT64_MAX) {
                                uint64_t cand = nd + distB[v];
                                if (cand < best) best = cand;
                            }
                            dist[v] = nd;
                            rh_push(&hF, nd, v);
                        }
                    }
                } else {
                    uint64_t db; int32_t u;
                    if (!rh_pop(&hB, &db, &u)) break;
                    lbB = db;
                    if (db != distB[u]) continue;
                    int32_t b = ctx->offR[u], e = ctx->offR[u + 1];
                    for (int32_t i = b; i < e; ++i) {
                        uint32_t tt = ctx->adjR[i].to_tag;
                        if ((forbidden >> (tt >> TAG_SHIFT)) & 1u) continue;
                        int32_t v = (int32_t)(tt & TAG_MASK);
                        uint64_t nd = db + (uint64_t)ctx->adjR[i].w;
                        if (nd < distB[v]) {
                            if (dist[v] != UINT64_MAX) {
                                uint64_t cand = nd + dist[v];
                                if (cand < best) best = cand;
                            }
                            distB[v] = nd;
                            rh_push(&hB, nd, v);
                        }
                    }
                }
            }
            ctx->out_dist[q] = best;
        } else {
            memset(dist, 0xFF, (size_t)V * sizeof(uint64_t));
            memset(is_target, 0, (size_t)V);
            int32_t remaining = 0;

            for (int32_t q = task->head; q != -1; q = ctx->task_next_q[q]) {
                int32_t target = task->rev ? ctx->queries[q].src : ctx->queries[q].dst;
                if (!is_target[target]) {
                    is_target[target] = 1;
                    ++remaining;
                }
            }

            rh_clear(&hF);
            dist[task->start] = 0;
            rh_push(&hF, 0, task->start);

            const int32_t *off = task->rev ? ctx->offR : ctx->offF;
            const DirEdge *adj = task->rev ? ctx->adjR : ctx->adjF;

            while (hF.total > 0) {
                uint64_t d; int32_t u;
                if (!rh_pop(&hF, &d, &u)) break;
                if (d != dist[u]) continue;

                if (is_target[u]) {
                    if (--remaining == 0) break;
                }

                int32_t b = off[u], e = off[u + 1];
                for (int32_t i = b; i < e; ++i) {
                    uint32_t tt = adj[i].to_tag;
                    if ((forbidden >> (tt >> TAG_SHIFT)) & 1u) continue;
                    int32_t v = (int32_t)(tt & TAG_MASK);
                    uint64_t nd = d + (uint64_t)adj[i].w;
                    if (nd < dist[v]) {
                        dist[v] = nd;
                        rh_push(&hF, nd, v);
                    }
                }
            }

            for (int32_t q = task->head; q != -1; q = ctx->task_next_q[q]) {
                int32_t target = task->rev ? ctx->queries[q].src : ctx->queries[q].dst;
                ctx->out_dist[q] = dist[target];
            }
        }
    }

    rh_free(&hF);
    rh_free(&hB);
    free(is_target);
    free(distB);
    free(dist);
}

typedef struct {
    SpContext *ctx;
} SpThreadArg;

static void *sp_thread_main(void *arg) {
    sp_worker(((SpThreadArg *)arg)->ctx);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Triangles — hash dedup + merged mark                                */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t u, v;
    uint32_t w;
} TriEdge;

typedef struct {
    int32_t to;
    uint32_t w;
} OEdge;

typedef struct {
    const int32_t *off;
    const OEdge *oe;
    int32_t V;
    atomic_int next_block;
    atomic_uint_fast64_t total_cnt;
    atomic_uint_fast64_t total_wsum;
} TriContext;

#define TRI_BLOCK 64

static void tri_worker(TriContext *ctx) {
    const int32_t V = ctx->V;
    const int32_t *off = ctx->off;
    const OEdge *oe = ctx->oe;

    uint64_t *mark = (uint64_t *)xcalloc((size_t)V, sizeof(uint64_t));
    uint64_t local_count = 0;
    uint64_t local_wsum = 0;

    for (;;) {
        int32_t b = atomic_fetch_add_explicit(&ctx->next_block, 1, memory_order_relaxed);
        int32_t start = b * TRI_BLOCK;
        if (start >= V) break;
        int32_t end = start + TRI_BLOCK < V ? start + TRI_BLOCK : V;
        for (int32_t u = start; u < end; ++u) {
            uint32_t stamp = (uint32_t)u + 1u;
            uint64_t sthi = (uint64_t)stamp << 32;
            int32_t ub = off[u];
            int32_t ue = off[u + 1];
            if (ub == ue) continue;

            for (int32_t i = ub; i < ue; ++i) {
                int32_t v = oe[i].to;
                mark[v] = sthi | (uint64_t)oe[i].w;
            }

            for (int32_t i = ub; i < ue; ++i) {
                int32_t v = oe[i].to;
                uint32_t wuv = oe[i].w;
                int32_t vb = off[v];
                int32_t ve = off[v + 1];
                for (int32_t j = vb; j < ve; ++j) {
                    int32_t x = oe[j].to;
                    uint64_t mv = mark[x];
                    if ((uint32_t)(mv >> 32) == stamp) {
                        ++local_count;
                        local_wsum += (uint64_t)wuv
                                    + (uint64_t)oe[j].w
                                    + (uint64_t)(uint32_t)mv;
                    }
                }
            }
        }
    }

    if (local_count) {
        atomic_fetch_add_explicit(&ctx->total_cnt, (uint_fast64_t)local_count, memory_order_relaxed);
    }
    if (local_wsum) {
        atomic_fetch_add_explicit(&ctx->total_wsum, (uint_fast64_t)local_wsum, memory_order_relaxed);
    }

    free(mark);
}

typedef struct {
    TriContext *ctx;
} TriThreadArg;

static void *tri_thread_main(void *arg) {
    tri_worker(((TriThreadArg *)arg)->ctx);
    return NULL;
}

static void triangle_analytics(
    int32_t V,
    int32_t E,
    const GraphEdge *edges,
    GraphAnalyticsResult *out_result
) {
    out_result->triangle_count = 0;
    out_result->triangle_weight_sum = 0;

    if (V < 3 || E < 3) return;

    int32_t raw = 0;
    for (int32_t e = 0; e < E; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag == 7 || ge->u == ge->v) continue;
        ++raw;
    }
    if (raw < 3) return;

    /* hashtable dedup */
    size_t cap = 1;
    while (cap < (size_t)raw * 2) cap <<= 1;
    uint64_t *keys = (uint64_t *)xmalloc(cap * sizeof(uint64_t));
    uint32_t *vals = (uint32_t *)xmalloc(cap * sizeof(uint32_t));
    memset(keys, 0xFF, cap * sizeof(uint64_t));
    size_t mask = cap - 1;

    for (int32_t e = 0; e < E; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag == 7 || ge->u == ge->v) continue;
        uint32_t a = (uint32_t)(ge->u < ge->v ? ge->u : ge->v);
        uint32_t b = (uint32_t)(ge->u < ge->v ? ge->v : ge->u);
        uint64_t key = ((uint64_t)a << 32) | (uint64_t)b;
        uint64_t z = key * 0x9E3779B97F4A7C15ull;
        z ^= z >> 29;
        size_t idx = (size_t)z & mask;
        for (;;) {
            if (keys[idx] == UINT64_MAX) {
                keys[idx] = key;
                vals[idx] = ge->w;
                break;
            }
            if (keys[idx] == key) {
                if (ge->w < vals[idx]) vals[idx] = ge->w;
                break;
            }
            idx = (idx + 1) & mask;
        }
    }

    TriEdge *te = (TriEdge *)xmalloc((size_t)raw * sizeof(TriEdge));
    int32_t m = 0;
    for (size_t i = 0; i < cap; ++i) {
        if (keys[i] != UINT64_MAX) {
            te[m].u = (int32_t)(keys[i] >> 32);
            te[m].v = (int32_t)(keys[i] & 0xFFFFFFFFu);
            te[m].w = vals[i];
            ++m;
        }
    }
    free(keys);
    free(vals);

    if (m < 3) {
        free(te);
        return;
    }

    int32_t *deg = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
    for (int32_t i = 0; i < m; ++i) {
        deg[te[i].u]++;
        deg[te[i].v]++;
    }

    int32_t *outdeg = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
    for (int32_t i = 0; i < m; ++i) {
        int32_t u = te[i].u;
        int32_t v = te[i].v;
        bool forward = (deg[u] < deg[v]) || (deg[u] == deg[v] && u < v);
        int32_t from = forward ? u : v;
        outdeg[from]++;
    }

    int32_t *off = (int32_t *)xmalloc((size_t)(V + 1) * sizeof(int32_t));
    off[0] = 0;
    for (int32_t i = 0; i < V; ++i) {
        off[i + 1] = off[i] + outdeg[i];
    }

    OEdge *oe = (OEdge *)xmalloc((size_t)m * sizeof(OEdge));
    memset(outdeg, 0, (size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < m; ++i) {
        int32_t u = te[i].u;
        int32_t v = te[i].v;
        bool forward = (deg[u] < deg[v]) || (deg[u] == deg[v] && u < v);
        int32_t from = forward ? u : v;
        int32_t to = forward ? v : u;
        int32_t pos = off[from] + outdeg[from]++;
        oe[pos].to = to;
        oe[pos].w = te[i].w;
    }

    free(outdeg);
    free(deg);
    free(te);

    TriContext ctx;
    ctx.off = off;
    ctx.oe = oe;
    ctx.V = V;
    atomic_init(&ctx.next_block, 0);
    atomic_init(&ctx.total_cnt, 0);
    atomic_init(&ctx.total_wsum, 0);

    if (V < 512 || m < 1024) {
        tri_worker(&ctx);
    } else {
        int32_t nblocks = (V + TRI_BLOCK - 1) / TRI_BLOCK;
        int T = nblocks < 10 ? nblocks : 10;
        if (T < 1) T = 1;
        pthread_t tids[10];
        TriThreadArg args[10];
        int created = 0;
        for (int i = 1; i < T; ++i) {
            args[i].ctx = &ctx;
            if (pthread_create(&tids[i], NULL, tri_thread_main, &args[i]) != 0) break;
            ++created;
        }
        tri_worker(&ctx);
        for (int i = 1; i <= created; ++i) {
            pthread_join(tids[i], NULL);
        }
    }

    out_result->triangle_count = (uint64_t)atomic_load_explicit(&ctx.total_cnt, memory_order_relaxed);
    out_result->triangle_weight_sum = (uint64_t)atomic_load_explicit(&ctx.total_wsum, memory_order_relaxed);

    free(oe);
    free(off);
}

/* ------------------------------------------------------------------ */
/* Task cost comparator                                                */
/* ------------------------------------------------------------------ */

static int task_cost_cmp(const void *a, const void *b) {
    const QueryTask *x = (const QueryTask *)a;
    const QueryTask *y = (const QueryTask *)b;
    if (x->cost > y->cost) return -1;
    if (x->cost < y->cost) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
) {
    if (out_result) {
        out_result->triangle_count = 0;
        out_result->triangle_weight_sum = 0;
    }

    for (int32_t q = 0; q < num_queries; ++q) out_dist[q] = UINT64_MAX;

    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        return;
    }

    /* ---------------- path queries ---------------- */
    if (num_queries > 0) {
        int32_t group_head[256];
        for (int i = 0; i < 256; ++i) group_head[i] = -1;
        int32_t *group_next = (int32_t *)xmalloc((size_t)num_queries * sizeof(int32_t));
        int any_valid = 0;

        for (int32_t q = 0; q < num_queries; ++q) {
            if (queries[q].src == queries[q].dst) {
                out_dist[q] = 0;
                continue;
            }
            if ((int32_t)(queries[q].forbidden_mask & 0xFF) == 0xFF) continue;
            if (num_edges <= 0 || edges == NULL) continue;
            int mask = (int)queries[q].forbidden_mask & 0xFF;
            group_next[q] = group_head[mask];
            group_head[mask] = q;
            any_valid = 1;
        }

        if (any_valid) {
            int32_t *seen = (int32_t *)xcalloc((size_t)num_nodes, sizeof(int32_t));
            int32_t stamp = 0;

            QueryTask *tasks = (QueryTask *)xmalloc((size_t)num_queries * sizeof(QueryTask));
            int32_t *task_next_q = (int32_t *)xmalloc((size_t)num_queries * sizeof(int32_t));
            int32_t ntasks = 0;

            for (int mask = 0; mask < 256; ++mask) {
                if (group_head[mask] == -1) continue;

                ++stamp;
                int32_t nsrc = 0;
                for (int32_t q = group_head[mask]; q != -1; q = group_next[q]) {
                    int32_t s = queries[q].src;
                    if (seen[s] != stamp) {
                        seen[s] = stamp;
                        ++nsrc;
                    }
                }
                ++stamp;
                int32_t ndst = 0;
                for (int32_t q = group_head[mask]; q != -1; q = group_next[q]) {
                    int32_t d = queries[q].dst;
                    if (seen[d] != stamp) {
                        seen[d] = stamp;
                        ++ndst;
                    }
                }

                int rev = (ndst < nsrc) ? 1 : 0;
                int32_t first_task = ntasks;

                for (int32_t q = group_head[mask]; q != -1; q = group_next[q]) {
                    int32_t key = rev ? queries[q].dst : queries[q].src;
                    int32_t t = -1;
                    for (int32_t k = first_task; k < ntasks; ++k) {
                        if (tasks[k].rev == rev && tasks[k].start == key) {
                            t = k;
                            break;
                        }
                    }
                    if (t < 0) {
                        t = ntasks++;
                        tasks[t].mask = mask;
                        tasks[t].rev = rev;
                        tasks[t].start = key;
                        tasks[t].head = -1;
                        tasks[t].nq = 0;
                        tasks[t].bidir = 0;
                        tasks[t].cost = 0;
                    }
                    task_next_q[q] = tasks[t].head;
                    tasks[t].head = q;
                    tasks[t].nq++;
                }
            }

            free(seen);
            free(group_next);

            if (ntasks > 0) {
                int32_t *offF = NULL, *offR = NULL;
                DirEdge *adjF = NULL, *adjR = NULL;
                build_csr_both(num_nodes, num_edges, edges, &offF, &adjF, &offR, &adjR);

                for (int32_t t = 0; t < ntasks; ++t) {
                    QueryTask *tk = &tasks[t];
                    if (tk->nq == 1) {
                        tk->bidir = 1;
                        int32_t q = tk->head;
                        int32_t s = queries[q].src;
                        int32_t d = queries[q].dst;
                        int64_t cost = (int64_t)(offF[s + 1] - offF[s])
                                     + (int64_t)(offR[d + 1] - offR[d]);
                        tk->cost = cost > 0 ? cost : 1;
                    } else {
                        tk->bidir = 0;
                        int32_t s = tk->start;
                        int64_t cost = (int64_t)(offF[s + 1] - offF[s])
                                     + (int64_t)(offR[s + 1] - offR[s]);
                        tk->cost = cost > 0 ? cost : 1;
                    }
                }

                qsort(tasks, (size_t)ntasks, sizeof(QueryTask), task_cost_cmp);

                SpContext ctx;
                ctx.V = num_nodes;
                ctx.ntasks = ntasks;
                ctx.tasks = tasks;
                ctx.task_next_q = task_next_q;
                ctx.queries = queries;
                ctx.out_dist = out_dist;
                ctx.offF = offF;
                ctx.offR = offR;
                ctx.adjF = adjF;
                ctx.adjR = adjR;
                atomic_init(&ctx.next_task, 0);

                if (ntasks <= 1 || num_nodes < 256) {
                    sp_worker(&ctx);
                } else {
                    int T = ntasks < 10 ? ntasks : 10;
                    pthread_t tids[10];
                    SpThreadArg args[10];
                    int created = 0;
                    for (int i = 1; i < T; ++i) {
                        args[i].ctx = &ctx;
                        if (pthread_create(&tids[i], NULL, sp_thread_main, &args[i]) != 0) break;
                        ++created;
                    }
                    sp_worker(&ctx);
                    for (int i = 1; i <= created; ++i) {
                        pthread_join(tids[i], NULL);
                    }
                }

                free(adjF);
                free(adjR);
                free(offF);
                free(offR);
            }

            free(task_next_q);
            free(tasks);
        } else {
            free(group_next);
        }
    }

    /* ---------------- triangles ---------------- */
    if (num_edges > 0 && edges != NULL && num_nodes >= 3 && num_edges >= 3) {
        triangle_analytics(num_nodes, num_edges, edges, out_result);
    }
}
