#include "contract.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define INF UINT64_MAX
#define MAX_THREADS 10
#define PARALLEL_THRESHOLD 8192

typedef struct {
    uint32_t key;
    uint32_t w;
} Arc;

typedef struct {
    uint32_t *off;
    Arc *arc;
    uint8_t *hi;
} CSR;

typedef struct {
    uint64_t d[2];
} DistPair;

typedef struct {
    uint64_t key;
    uint32_t v;
    uint32_t next;
} PQNode;

typedef struct {
    PQNode *pool;
    uint32_t used;
    uint32_t head[128];
    uint64_t base;
    uint64_t low_bits;
    uint64_t high_bits;
    uint64_t min_block[64];
} RadixQueue;

typedef struct {
    uint32_t v;
    uint32_t w;
} TriArc;

typedef struct {
    int32_t N;
    int32_t E;
    int32_t num_queries;
    const GraphEdge *edges;
    const PathQuery *queries;
    uint64_t *out_dist;
    uint32_t m;

    CSR g[2];

    size_t blocks;
    uint32_t *begin;
    uint32_t *end;
    uint64_t *rank;
    TriArc *tri;

    _Atomic size_t next_build;
    _Atomic size_t build_left;
    _Atomic size_t next_query;
    _Atomic size_t next_count;

    uint64_t wcount[MAX_THREADS];
    uint64_t wsum[MAX_THREADS];
} Ctx;

typedef struct {
    Ctx *c;
    int tid;
    int dir; /* used by build thread */
} WorkerArg;

static inline uint32_t decode_vertex(const CSR *g, uint32_t k, Arc e) {
    uint32_t v = e.key >> 8;
    if (g->hi) v |= (uint32_t)g->hi[k] << 24;
    return v;
}

static void build_csr_direction(Ctx *c, int dir) {
    uint32_t N = (uint32_t)c->N;
    CSR *g = &c->g[dir];

    uint32_t *off = (uint32_t *)calloc((size_t)N + 1, sizeof(uint32_t));
    if (!off) abort();

    for (int32_t i = 0; i < c->E; ++i) {
        uint32_t u = (uint32_t)c->edges[i].u;
        uint32_t v = (uint32_t)c->edges[i].v;
        if (u == v) continue;
        off[dir ? v : u]++;
    }

    uint32_t m = 0;
    for (uint32_t u = 0; u < N; ++u) {
        m += off[u];
        off[u] = m;
    }
    off[N] = m;

    Arc *arc = (Arc *)malloc((size_t)(m ? m : 1) * sizeof(Arc));
    if (!arc) abort();
    uint8_t *hi = NULL;
    if (N >= (1u << 24)) {
        hi = (uint8_t *)malloc((size_t)(m ? m : 1) * sizeof(uint8_t));
        if (!hi) abort();
    }

    for (int32_t i = 0; i < c->E; ++i) {
        uint32_t u = (uint32_t)c->edges[i].u;
        uint32_t v = (uint32_t)c->edges[i].v;
        if (u == v) continue;
        uint32_t from = dir ? v : u;
        uint32_t to = dir ? u : v;
        uint32_t k = --off[from];
        arc[k].key = (to << 8) | (1u << c->edges[i].tag);
        arc[k].w = c->edges[i].w;
        if (hi) hi[k] = (uint8_t)(to >> 24);
    }

    g->off = off;
    g->arc = arc;
    g->hi = hi;
}

static void *build_thread(void *p) {
    WorkerArg *a = (WorkerArg *)p;
    build_csr_direction(a->c, a->dir);
    return NULL;
}

static inline void pq_reset(RadixQueue *q) {
    memset(q->head, 0, sizeof(q->head));
    q->used = 0;
    q->base = 0;
    q->low_bits = 0;
    q->high_bits = 0;
}

static inline void link_node(RadixQueue *q, uint32_t id) {
    uint64_t key = q->pool[id].key;
    uint64_t block = key >> 6;
    uint64_t x = block ^ q->base;
    unsigned j;

    if (x == 0) {
        j = (unsigned)(key & 63);
        q->low_bits |= UINT64_C(1) << j;
    } else {
        unsigned h = 63u - (unsigned)__builtin_clzll(x);
        j = 64u + h;
        if (!q->head[j] || block < q->min_block[h])
            q->min_block[h] = block;
        q->high_bits |= UINT64_C(1) << h;
    }

    q->pool[id].next = q->head[j];
    q->head[j] = id;
}

static inline void pq_push(RadixQueue *q, uint64_t key, uint32_t v) {
    uint32_t id = ++q->used;
    q->pool[id].key = key;
    q->pool[id].v = v;
    link_node(q, id);
}

static inline uint64_t pq_peek(RadixQueue *q) {
    if (q->low_bits == 0) {
        if (q->high_bits == 0) return INF;

        unsigned h = (unsigned)__builtin_ctzll(q->high_bits);
        uint32_t id = q->head[64u + h];
        q->head[64u + h] = 0;
        q->high_bits &= q->high_bits - 1;
        q->base = q->min_block[h];

        while (id) {
            uint32_t nx = q->pool[id].next;
            link_node(q, id);
            id = nx;
        }
    }

    return (q->base << 6) | (uint64_t)__builtin_ctzll(q->low_bits);
}

static inline uint32_t pq_pop(RadixQueue *q) {
    unsigned j = (unsigned)__builtin_ctzll(q->low_bits);
    uint32_t id = q->head[j];
    q->head[j] = q->pool[id].next;
    if (!q->head[j])
        q->low_bits &= q->low_bits - 1;
    return q->pool[id].v;
}

static inline uint64_t dijkstra_query(
    Ctx *c,
    DistPair *dist,
    uint32_t *touched,
    RadixQueue *pq,
    int32_t src_i,
    int32_t dst_i,
    uint8_t mask
) {
    uint32_t src = (uint32_t)src_i;
    uint32_t dst = (uint32_t)dst_i;
    uint32_t N = (uint32_t)c->N;

    if (src == dst) return 0;
    if (mask == 0xff) return INF;

    pq_reset(&pq[0]);
    pq_reset(&pq[1]);

    dist[src].d[0] = 0;
    dist[dst].d[1] = 0;

    uint32_t nt = 0;
    touched[nt++] = src;
    touched[nt++] = dst;

    pq_push(&pq[0], 0, src);
    pq_push(&pq[1], 0, dst);

    uint64_t best = INF;
    uint64_t work[2] = {0, 0};

    for (;;) {
        uint64_t a = pq_peek(&pq[0]);
        uint64_t b = pq_peek(&pq[1]);

        if (a == INF || b == INF) break;
        if (a >= best || b >= best - a) break;

        int r = (work[0] <= work[1]) ? 0 : 1;
        uint64_t du = r ? b : a;
        uint32_t u = pq_pop(&pq[r]);

        ++work[r];

        if (du != dist[u].d[r]) continue;

        CSR *g = &c->g[r];
        uint32_t start = g->off[u];
        uint32_t finish = g->off[u + 1];
        work[r] += (uint64_t)(finish - start);

        for (uint32_t k = start; k < finish; ++k) {
            Arc e = g->arc[k];
            if (e.key & mask) continue;

            uint32_t v = decode_vertex(g, k, e);
            uint64_t nd = du + (uint64_t)e.w;

            if (nd >= best || nd >= dist[v].d[r])
                continue;

            uint64_t other = dist[v].d[1 - r];

            if (dist[v].d[r] == INF && other == INF)
                touched[nt++] = v;

            dist[v].d[r] = nd;

            if (other != INF && other < best - nd)
                best = nd + other;

            if (nd < best)
                pq_push(&pq[r], nd, v);
        }
    }

    if (nt > (N / 4)) {
        memset(dist, 0xff, (size_t)N * sizeof(DistPair));
    } else {
        for (uint32_t i = 0; i < nt; ++i) {
            dist[touched[i]].d[0] = INF;
            dist[touched[i]].d[1] = INF;
        }
    }

    return best;
}

static void *worker_main(void *p) {
    WorkerArg *arg = (WorkerArg *)p;
    Ctx *c = arg->c;
    int tid = arg->tid;
    uint32_t N = (uint32_t)c->N;
    size_t blocks = c->blocks;

    /* Phase 1: build oriented dedup arcs */
    uint32_t *pos = NULL;
    if (blocks > 0) {
        pos = (uint32_t *)malloc((size_t)N * sizeof(uint32_t));
        if (!pos) abort();
        for (uint32_t i = 0; i < N; ++i) pos[i] = UINT32_MAX;
    }

    for (;;) {
        size_t blk = atomic_fetch_add_explicit(&c->next_build, 1, memory_order_relaxed);
        if (blk >= blocks) break;

        uint32_t lo = (uint32_t)(blk * 128);
        uint32_t hi = lo + 128;
        if (hi > N) hi = N;

        for (uint32_t u = lo; u < hi; ++u) {
            uint32_t start = c->begin[u];
            uint32_t p = start;

            for (int dir = 0; dir < 2; ++dir) {
                CSR *g = &c->g[dir];
                uint32_t ks = g->off[u];
                uint32_t ke = g->off[u + 1];
                for (uint32_t k = ks; k < ke; ++k) {
                    Arc e = g->arc[k];
                    if (e.key & 0x80u) continue;
                    uint32_t v = decode_vertex(g, k, e);
                    if (c->rank[u] >= c->rank[v]) continue;

                    uint32_t kk = pos[v];
                    if (kk >= start && kk < p) {
                        if (e.w < c->tri[kk].w)
                            c->tri[kk].w = e.w;
                    } else {
                        pos[v] = p;
                        c->tri[p].v = v;
                        c->tri[p].w = e.w;
                        p++;
                    }
                }
            }
            c->end[u] = p;
        }

        atomic_fetch_sub_explicit(&c->build_left, 1, memory_order_acq_rel);
    }

    /* Phase 2: queries */
    if (c->num_queries > 0 && c->queries && c->out_dist) {
        DistPair *dist = (DistPair *)malloc((size_t)N * sizeof(DistPair));
        if (!dist) abort();
        memset(dist, 0xff, (size_t)N * sizeof(DistPair));

        uint32_t *touched = (uint32_t *)malloc((size_t)N * sizeof(uint32_t));
        if (!touched) abort();

        uint32_t m = c->m;
        size_t pool_sz = (size_t)m + 2;
        RadixQueue pq[2];
        pq[0].pool = (PQNode *)malloc(pool_sz * sizeof(PQNode));
        pq[1].pool = (PQNode *)malloc(pool_sz * sizeof(PQNode));
        if (!pq[0].pool || !pq[1].pool) abort();

        for (;;) {
            size_t qi = atomic_fetch_add_explicit(&c->next_query, 1, memory_order_relaxed);
            if (qi >= (size_t)c->num_queries) break;

            const PathQuery *q = &c->queries[qi];
            c->out_dist[qi] = dijkstra_query(
                c, dist, touched, pq, q->src, q->dst, q->forbidden_mask);
        }

        free(pq[0].pool);
        free(pq[1].pool);
        free(touched);
        free(dist);
    }

    /* Phase 3: wait for builds, then count triangles */
    if (blocks > 0) {
        while (atomic_load_explicit(&c->build_left, memory_order_acquire) != 0)
            sched_yield();

        memset(pos, 0, (size_t)N * sizeof(uint32_t));

        uint64_t count = 0;
        uint64_t sum = 0;

        for (;;) {
            size_t blk = atomic_fetch_add_explicit(&c->next_count, 1, memory_order_relaxed);
            if (blk >= blocks) break;

            uint32_t lo = (uint32_t)(blk * 128);
            uint32_t hi = lo + 128;
            if (hi > N) hi = N;

            for (uint32_t u = lo; u < hi; ++u) {
                uint32_t s = c->begin[u];
                uint32_t e = c->end[u];
                if (e - s < 2) continue;

                for (uint32_t i = s; i < e; ++i)
                    pos[c->tri[i].v] = c->tri[i].w;

                for (uint32_t i = s; i < e; ++i) {
                    uint32_t v = c->tri[i].v;
                    uint32_t wuv = c->tri[i].w;
                    uint32_t vs = c->begin[v];
                    uint32_t ve = c->end[v];
                    for (uint32_t j = vs; j < ve; ++j) {
                        uint32_t w = pos[c->tri[j].v];
                        if (w != 0) {
                            ++count;
                            sum += (uint64_t)wuv + c->tri[j].w + w;
                        }
                    }
                }

                for (uint32_t i = s; i < e; ++i)
                    pos[c->tri[i].v] = 0;
            }
        }

        if (tid >= 0 && tid < MAX_THREADS) {
            c->wcount[tid] = count;
            c->wsum[tid] = sum;
        }
    }

    if (pos) free(pos);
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

    if (num_nodes <= 1 || num_edges <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : INF;
        }
        return;
    }

    Ctx c;
    memset(&c, 0, sizeof(c));
    c.N = num_nodes;
    c.E = num_edges;
    c.num_queries = num_queries;
    c.edges = edges;
    c.queries = queries;
    c.out_dist = out_dist;

    /* Build CSR (forward + reverse), optionally in parallel */
    if (num_edges >= PARALLEL_THRESHOLD) {
        pthread_t th;
        WorkerArg ba;
        ba.c = &c;
        ba.tid = 0;
        ba.dir = 1;
        int ok = (pthread_create(&th, NULL, build_thread, &ba) == 0);
        build_csr_direction(&c, 0);
        if (ok) pthread_join(th, NULL);
        else build_csr_direction(&c, 1);
    } else {
        build_csr_direction(&c, 0);
        build_csr_direction(&c, 1);
    }

    uint32_t N = (uint32_t)num_nodes;
    uint32_t m = c.g[1].off[N];
    c.m = m;

    /* Triangle prep */
    if (N >= 3 && m >= 3) {
        c.begin = (uint32_t *)malloc(((size_t)N + 1) * sizeof(uint32_t));
        c.end = (uint32_t *)malloc((size_t)N * sizeof(uint32_t));
        c.rank = (uint64_t *)malloc((size_t)N * sizeof(uint64_t));
        c.tri = (TriArc *)malloc((size_t)2 * (size_t)m * sizeof(TriArc));
        if (!c.begin || !c.end || !c.rank || !c.tri) abort();

        c.begin[0] = 0;
        for (uint32_t u = 0; u < N; ++u) {
            uint32_t deg = (c.g[0].off[u + 1] - c.g[0].off[u]) +
                           (c.g[1].off[u + 1] - c.g[1].off[u]);
            c.begin[u + 1] = c.begin[u] + deg;
            c.rank[u] = ((uint64_t)deg << 32) | u;
        }
        c.blocks = ((size_t)N + 127) / 128;
    } else {
        c.blocks = 0;
    }

    int use_parallel = (num_edges >= PARALLEL_THRESHOLD);
    int num_workers = use_parallel ? MAX_THREADS : 1;

    atomic_store(&c.next_build, 0);
    atomic_store(&c.build_left, c.blocks);
    atomic_store(&c.next_query, 0);
    atomic_store(&c.next_count, 0);

    if (!use_parallel) {
        WorkerArg a;
        a.c = &c;
        a.tid = 0;
        a.dir = 0;
        worker_main(&a);
    } else {
        WorkerArg args[MAX_THREADS];
        pthread_t threads[MAX_THREADS];
        int nt = 0;

        for (int i = 1; i < num_workers; ++i) {
            args[i].c = &c;
            args[i].tid = i;
            args[i].dir = 0;
            if (pthread_create(&threads[nt], NULL, worker_main, &args[i]) == 0) {
                nt++;
            }
        }

        args[0].c = &c;
        args[0].tid = 0;
        args[0].dir = 0;
        worker_main(&args[0]);

        for (int i = 0; i < nt; ++i) pthread_join(threads[i], NULL);
    }

    uint64_t tc = 0, ts = 0;
    for (int i = 0; i < MAX_THREADS; ++i) {
        tc += c.wcount[i];
        ts += c.wsum[i];
    }
    out_result->triangle_count = tc;
    out_result->triangle_weight_sum = ts;

    free(c.begin);
    free(c.end);
    free(c.rank);
    free(c.tri);
    free(c.g[0].off); free(c.g[0].arc); free(c.g[0].hi);
    free(c.g[1].off); free(c.g[1].arc); free(c.g[1].hi);
}
