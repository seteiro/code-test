#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "contract.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_THREADS 16
#define TRI_CHUNK   32
#define SPIN_ROUNDS  4096

#define GEN_MASK    0x7FFFFFFFu
#define SETTLED_BIT 0x80000000u

#if defined(__aarch64__) && defined(__has_builtin)
#  if __has_builtin(__builtin_arm_yield)
#    define CPU_RELAX() __builtin_arm_yield()
#  endif
#endif
#ifndef CPU_RELAX
#  if defined(__x86_64__) && defined(__has_builtin)
#    if __has_builtin(__builtin_ia32_pause)
#      define CPU_RELAX() __builtin_ia32_pause()
#    endif
#  endif
#endif
#ifndef CPU_RELAX
#  define CPU_RELAX() ((void)0)
#endif

/* Packed directed edge: 8 bytes.
   to_tag = ((uint32_t)to << 3) | (tag & 7); tag bitmask = 1u << (to_tag & 7u).
   Supports 0 <= to < 2^29 (536,870,912). */
typedef struct {
    uint32_t to_tag;
    uint32_t w;
} PackedDirEdge;

/* Compact triangle raw / DAG edge: 8 bytes. */
typedef struct {
    int32_t  to;
    uint32_t w;
} TargetWeight;

typedef struct {
    uint64_t d;
    int32_t  u;
    int32_t  _pad;
} HeapNode;

typedef struct {
    HeapNode *data;
    int32_t   size;
    int32_t   cap;
} MinHeap4;

typedef struct {
    int32_t  stamp;
    uint32_t val;
} NodeMark;

/* Single AoS node state for bidirectional Dijkstra: 24 bytes, one cache line
   covers gen_f / gen_b / dist_f / dist_b together. */
typedef struct {
    uint32_t gen_f;
    uint32_t gen_b;
    uint64_t dist_f;
    uint64_t dist_b;
} BidirNode;

typedef struct {
    _Alignas(128) BidirNode *state;
    int32_t   node_cap;
    uint32_t  cur_gen;
    MinHeap4  heap_f;
    MinHeap4  heap_b;

    NodeMark *mark;
    int32_t   mark_cap;
    int32_t   mark_base;

    int32_t  *c_fwd;
    int32_t  *c_bwd;
    int32_t  *c_raw;
    int32_t   cnt_cap;

    uint64_t  tri_count;
    uint64_t  tri_wsum;
} ThreadWorkspace;

/* ---------------- Grow-only buffers (one cap per buffer) ---------------- */

typedef struct {
    void  *ptr;
    size_t cap;
} RawBuf;

static inline void *buf_ensure(RawBuf *b, size_t need_bytes) {
    if (need_bytes == 0) need_bytes = 64;
    if (need_bytes > b->cap) {
        size_t new_cap = (b->cap >= 4096) ? b->cap : 4096;
        while (new_cap < need_bytes) {
            new_cap *= 2;
        }
        free(b->ptr);
        b->ptr = malloc(new_cap);
        if (!b->ptr) abort();
        b->cap = new_cap;
    }
    return b->ptr;
}

static RawBuf g_b_fwd_head, g_b_bwd_head, g_b_raw_head, g_b_dag_head, g_b_dedup_end;
static RawBuf g_b_fwd_edges, g_b_bwd_edges, g_b_raw_edges, g_b_dag_edges;
static RawBuf g_b_fwd_nmask, g_b_bwd_nmask;
static RawBuf g_b_deg, g_b_cnt_deg, g_b_rank_arr;

static int32_t  *g_fwd_head, *g_bwd_head, *g_raw_head, *g_dag_head, *g_dedup_end;
static PackedDirEdge *g_fwd_edges, *g_bwd_edges;
static TargetWeight *g_raw_edges, *g_dag_edges;
static uint8_t  *g_fwd_nmask, *g_bwd_nmask;
static int32_t  *g_deg, *g_cnt_deg, *g_rank_arr;

static ThreadWorkspace g_ws[MAX_THREADS];

static _Alignas(128) atomic_int g_next_query;
static _Alignas(128) atomic_int g_next_tri_u;

/* ---------------- Sense-reversing user-space barrier ---------------- */

typedef struct {
    _Alignas(128) atomic_int arrived;
    _Alignas(128) atomic_uint phase;
} SpinBarrier;

static SpinBarrier g_bar;

static inline void bar_wait(int nthreads) {
    if (nthreads <= 1) return;
    unsigned int p = atomic_load_explicit(&g_bar.phase, memory_order_acquire);
    int a = atomic_fetch_add_explicit(&g_bar.arrived, 1, memory_order_acq_rel);
    if (a == nthreads - 1) {
        atomic_store_explicit(&g_bar.arrived, 0, memory_order_relaxed);
        atomic_store_explicit(&g_bar.phase, p + 1u, memory_order_release);
    } else {
        int spins = 0;
        while (atomic_load_explicit(&g_bar.phase, memory_order_acquire) == p) {
            if (++spins > SPIN_ROUNDS) {
                sched_yield();
                spins = 0;
            } else {
                CPU_RELAX();
            }
        }
    }
}

/* ---------------- Per-call shared context ---------------- */

static int32_t        g_num_nodes;
static int32_t        g_num_edges;
static const GraphEdge *g_edges;
static int32_t        g_num_queries;
static const PathQuery *g_queries;
static uint64_t      *g_out_dist;
static int             g_need_queries;
static int             g_need_tri;
static int             g_nthreads;

/* ---------------- Workspace preparation ---------------- */

static void ws_prepare_nodes(ThreadWorkspace *ws, int32_t num_nodes, int need_counts) {
    if (num_nodes > ws->node_cap) {
        int32_t old_cap = ws->node_cap;
        int32_t new_cap = old_cap ? old_cap : 1024;
        while (new_cap < num_nodes) {
            new_cap *= 2;
        }
        free(ws->state);
        ws->state = (BidirNode *)malloc((size_t)new_cap * sizeof(BidirNode));
        if (!ws->state) abort();
        memset(ws->state, 0, (size_t)new_cap * sizeof(BidirNode));
        ws->cur_gen = 0;
        ws->node_cap = new_cap;
    }
    if (ws->heap_f.cap == 0) {
        ws->heap_f.cap = 4096;
        ws->heap_f.size = 0;
        ws->heap_f.data = (HeapNode *)malloc((size_t)ws->heap_f.cap * sizeof(HeapNode));
        if (!ws->heap_f.data) abort();
        ws->heap_b.cap = 4096;
        ws->heap_b.size = 0;
        ws->heap_b.data = (HeapNode *)malloc((size_t)ws->heap_b.cap * sizeof(HeapNode));
        if (!ws->heap_b.data) abort();
    }
    if (num_nodes > ws->mark_cap) {
        int32_t new_cap = ws->mark_cap ? ws->mark_cap : 1024;
        while (new_cap < num_nodes) {
            new_cap *= 2;
        }
        free(ws->mark);
        ws->mark = (NodeMark *)malloc((size_t)new_cap * sizeof(NodeMark));
        if (!ws->mark) abort();
        memset(ws->mark, 0, (size_t)new_cap * sizeof(NodeMark));
        ws->mark_base = 1;
        ws->mark_cap = new_cap;
    }
    if (need_counts && num_nodes > ws->cnt_cap) {
        int32_t new_cap = ws->cnt_cap ? ws->cnt_cap : 1024;
        while (new_cap < num_nodes) {
            new_cap *= 2;
        }
        free(ws->c_fwd);
        free(ws->c_bwd);
        free(ws->c_raw);
        ws->c_fwd = (int32_t *)malloc((size_t)new_cap * sizeof(int32_t));
        ws->c_bwd = (int32_t *)malloc((size_t)new_cap * sizeof(int32_t));
        ws->c_raw = (int32_t *)malloc((size_t)new_cap * sizeof(int32_t));
        if (!ws->c_fwd || !ws->c_bwd || !ws->c_raw) abort();
        ws->cnt_cap = new_cap;
    }
}

static inline void ws_prepare_heap(ThreadWorkspace *ws, int32_t need_nodes) {
    if (__builtin_expect(need_nodes > ws->heap_f.cap, 0)) {
        int32_t new_cap = ws->heap_f.cap ? ws->heap_f.cap : 4096;
        while (new_cap < need_nodes) new_cap *= 2;
        HeapNode *n1 = (HeapNode *)realloc(ws->heap_f.data, (size_t)new_cap * sizeof(HeapNode));
        if (!n1) abort();
        ws->heap_f.data = n1;
        HeapNode *n2 = (HeapNode *)realloc(ws->heap_b.data, (size_t)new_cap * sizeof(HeapNode));
        if (!n2) abort();
        ws->heap_b.data = n2;
        ws->heap_f.cap = new_cap;
        ws->heap_b.cap = new_cap;
    }
}

/* ---------------- 4-ary min-heap (branchless sift-down) ---------------- */

static inline void heap_push(MinHeap4 *h, uint64_t d, int32_t u) {
    if (__builtin_expect(h->size == h->cap, 0)) {
        int32_t new_cap = h->cap ? h->cap * 2 : 4096;
        HeapNode *next = (HeapNode *)realloc(h->data, (size_t)new_cap * sizeof(HeapNode));
        if (!next) abort();
        h->data = next;
        h->cap = new_cap;
    }
    int32_t i = h->size++;
    HeapNode *data = h->data;
    while (i > 0) {
        int32_t p = (i - 1) >> 2;
        if (data[p].d <= d) break;
        data[i] = data[p];
        i = p;
    }
    data[i].d = d;
    data[i].u = u;
    data[i]._pad = 0;
}

static inline HeapNode heap_pop(MinHeap4 *h) {
    HeapNode *data = h->data;
    HeapNode res = data[0];
    int32_t n = --h->size;
    if (n > 0) {
        HeapNode last = data[n];
        uint64_t ld = last.d;
        int32_t i = 0;
        for (;;) {
            int32_t c0 = (i << 2) + 1;
            if (c0 >= n) break;
            int32_t best;
            uint64_t best_d;
            if (__builtin_expect(c0 + 3 < n, 1)) {
                uint64_t d0 = data[c0].d, d1 = data[c0 + 1].d;
                uint64_t d2 = data[c0 + 2].d, d3 = data[c0 + 3].d;
                int32_t  b01 = (d1 < d0) ? (c0 + 1) : c0;
                uint64_t m01 = (d1 < d0) ? d1 : d0;
                int32_t  b23 = (d3 < d2) ? (c0 + 3) : (c0 + 2);
                uint64_t m23 = (d3 < d2) ? d3 : d2;
                best   = (m23 < m01) ? b23 : b01;
                best_d = (m23 < m01) ? m23 : m01;
            } else {
                best = c0;
                best_d = data[c0].d;
                int32_t c_end = c0 + 4;
                if (c_end > n) c_end = n;
                for (int32_t c = c0 + 1; c < c_end; ++c) {
                    if (data[c].d < best_d) {
                        best_d = data[c].d;
                        best = c;
                    }
                }
            }
            if (ld <= best_d) break;
            data[i] = data[best];
            i = best;
        }
        data[i] = last;
    }
    return res;
}

/* ---------------- Persistent fork-join thread pool ---------------- */

typedef void (*ParallelFn)(int tid, int nthreads);

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t  cv_work;
    pthread_cond_t  cv_done;
    pthread_t       workers[MAX_THREADS];
    int             total_threads;
    int             initialized;
    uint64_t        epoch;
    int             active_workers;
    int             finished_workers;
    ParallelFn      fn;
} ThreadPool;

static ThreadPool g_pool;
static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;

static void *worker_main(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint64_t my_epoch = 0;

    pthread_mutex_lock(&g_pool.mtx);
    for (;;) {
        while (g_pool.epoch == my_epoch) {
            pthread_cond_wait(&g_pool.cv_work, &g_pool.mtx);
        }
        my_epoch = g_pool.epoch;
        ParallelFn fn = g_pool.fn;
        int active = g_pool.active_workers;
        int nthreads = active + 1;
        pthread_mutex_unlock(&g_pool.mtx);

        if (tid <= active) {
            fn(tid, nthreads);
        }

        pthread_mutex_lock(&g_pool.mtx);
        g_pool.finished_workers++;
        if (g_pool.finished_workers == g_pool.total_threads - 1) {
            pthread_cond_signal(&g_pool.cv_done);
        }
    }
    return NULL;
}

static void init_pool_once(void) {
    pthread_mutex_init(&g_pool.mtx, NULL);
    pthread_cond_init(&g_pool.cv_work, NULL);
    pthread_cond_init(&g_pool.cv_done, NULL);

    long cores = 1;
#ifdef _SC_NPROCESSORS_ONLN
    cores = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (cores < 1) cores = 1;
    if (cores > MAX_THREADS) cores = MAX_THREADS;
    g_pool.total_threads = (int)cores;
    g_pool.epoch = 0;

    for (int i = 1; i < g_pool.total_threads; ++i) {
        if (pthread_create(&g_pool.workers[i], NULL, worker_main, (void *)(intptr_t)i) != 0) {
            g_pool.total_threads = i;
            break;
        }
    }
    g_pool.initialized = 1;
}

static void pool_run(ParallelFn fn, int nthreads) {
    if (nthreads <= 1) {
        fn(0, 1);
        return;
    }
    int active = nthreads - 1;
    pthread_mutex_lock(&g_pool.mtx);
    g_pool.fn = fn;
    g_pool.active_workers = active;
    g_pool.finished_workers = 0;
    g_pool.epoch++;
    pthread_cond_broadcast(&g_pool.cv_work);
    pthread_mutex_unlock(&g_pool.mtx);

    fn(0, nthreads);

    pthread_mutex_lock(&g_pool.mtx);
    while (g_pool.finished_workers < g_pool.total_threads - 1) {
        pthread_cond_wait(&g_pool.cv_done, &g_pool.mtx);
    }
    pthread_mutex_unlock(&g_pool.mtx);
}

static uint64_t solve_query_bidir(ThreadWorkspace *ws, PathQuery q) {
    int32_t src = q.src;
    int32_t dst = q.dst;
    if (src == dst) {
        return 0ULL;
    }
    int32_t V = g_num_nodes;
    if (src < 0 || src >= V || dst < 0 || dst >= V) {
        return UINT64_MAX;
    }
    uint8_t allowed = (uint8_t)(~q.forbidden_mask);
    if (allowed == 0) {
        return UINT64_MAX;
    }

    const int32_t * restrict fwd_head = g_fwd_head;
    const PackedDirEdge * restrict fwd_edges = g_fwd_edges;
    const int32_t * restrict bwd_head = g_bwd_head;
    const PackedDirEdge * restrict bwd_edges = g_bwd_edges;
    const uint8_t * restrict fwd_nmask = g_fwd_nmask;
    const uint8_t * restrict bwd_nmask = g_bwd_nmask;

    if (fwd_head[src] == fwd_head[src + 1] || bwd_head[dst] == bwd_head[dst + 1]) {
        return UINT64_MAX;
    }
    if ((fwd_nmask[src] & allowed) == 0 || (bwd_nmask[dst] & allowed) == 0) {
        return UINT64_MAX;
    }

    uint32_t cg = ++ws->cur_gen;
    if (__builtin_expect(cg > GEN_MASK, 0)) {
        memset(ws->state, 0, (size_t)ws->node_cap * sizeof(BidirNode));
        cg = 1;
        ws->cur_gen = 1;
    }
    const uint32_t cg_settled = cg | SETTLED_BIT;

    BidirNode * restrict state = ws->state;
    ws_prepare_heap(ws, V);

    state[src].gen_f  = cg;
    state[src].gen_b  = 0;
    state[src].dist_f = 0ULL;
    state[dst].gen_b  = cg;
    state[dst].gen_f  = 0;
    state[dst].dist_b = 0ULL;

    MinHeap4 * restrict hf = &ws->heap_f;
    MinHeap4 * restrict hb = &ws->heap_b;
    hf->size = 0;
    hb->size = 0;
    heap_push(hf, 0ULL, src);
    heap_push(hb, 0ULL, dst);

    uint64_t mu = UINT64_MAX;

    for (;;) {
        /* Skip stale or already-settled f records. */
        for (;;) {
            if (hf->size == 0) return mu;
            HeapNode top = hf->data[0];
            if (state[top.u].gen_f == cg_settled) { heap_pop(hf); continue; }
            if (top.d > state[top.u].dist_f)       { heap_pop(hf); continue; }
            break;
        }
        for (;;) {
            if (hb->size == 0) return mu;
            HeapNode top = hb->data[0];
            if (state[top.u].gen_b == cg_settled) { heap_pop(hb); continue; }
            if (top.d > state[top.u].dist_b)       { heap_pop(hb); continue; }
            break;
        }

        uint64_t top_f = hf->data[0].d;
        uint64_t top_b = hb->data[0].d;
        if (mu != UINT64_MAX && (top_f >= mu || top_b >= mu - top_f)) {
            break;
        }

        if (hf->size < hb->size ||
            (hf->size == hb->size && top_f <= top_b)) {
            HeapNode cur = heap_pop(hf);
            int32_t u = cur.u;
            uint64_t du = cur.d;
            BidirNode su = state[u];
            if (su.gen_f == cg_settled) continue;
            state[u].gen_f = cg_settled;

            /* Hub-meeting pruning: u already settled from the other side. */
            if (su.gen_b == cg_settled) {
                uint64_t db = su.dist_b;
                if (db < mu - du) mu = du + db;
                continue;
            }

            int32_t start = fwd_head[u];
            int32_t end   = fwd_head[u + 1];
            const PackedDirEdge * restrict ep = fwd_edges;
            for (int32_t e = start; e < end; ++e) {
                if (e + 2 < end) {
                    __builtin_prefetch(&state[ep[e + 2].to_tag >> 3], 0, 1);
                }
                uint32_t tm = ep[e].to_tag;
                if (((allowed >> (tm & 7u)) & 1u) == 0) continue;
                uint64_t nd = du + (uint64_t)ep[e].w;
                if (nd >= mu) continue;
                int32_t v = (int32_t)(tm >> 3);
                BidirNode sv = state[v];
                if ((sv.gen_b & GEN_MASK) == cg) {
                    uint64_t dbv = sv.dist_b;
                    if (dbv < mu - nd) mu = nd + dbv;
                }
                int need_push = 1;
                if ((sv.gen_f & GEN_MASK) != cg) {
                    state[v].gen_f  = cg;
                    state[v].dist_f = nd;
                } else if (sv.gen_f != cg_settled && nd < sv.dist_f) {
                    state[v].dist_f = nd;
                } else {
                    need_push = 0;
                }
                if (need_push && (fwd_nmask[v] & allowed) != 0) {
                    heap_push(hf, nd, v);
                }
            }
        } else {
            HeapNode cur = heap_pop(hb);
            int32_t v = cur.u;
            uint64_t dv = cur.d;
            BidirNode sv = state[v];
            if (sv.gen_b == cg_settled) continue;
            state[v].gen_b = cg_settled;

            if (sv.gen_f == cg_settled) {
                uint64_t df = sv.dist_f;
                if (df < mu - dv) mu = dv + df;
                continue;
            }

            int32_t start = bwd_head[v];
            int32_t end   = bwd_head[v + 1];
            const PackedDirEdge * restrict ep = bwd_edges;
            for (int32_t e = start; e < end; ++e) {
                if (e + 2 < end) {
                    __builtin_prefetch(&state[ep[e + 2].to_tag >> 3], 0, 1);
                }
                uint32_t tm = ep[e].to_tag;
                if (((allowed >> (tm & 7u)) & 1u) == 0) continue;
                uint64_t nd = dv + (uint64_t)ep[e].w;
                if (nd >= mu) continue;
                int32_t u = (int32_t)(tm >> 3);
                BidirNode gu = state[u];
                if ((gu.gen_f & GEN_MASK) == cg) {
                    uint64_t dfu = gu.dist_f;
                    if (dfu < mu - nd) mu = nd + dfu;
                }
                int need_push = 1;
                if ((gu.gen_b & GEN_MASK) != cg) {
                    state[u].gen_b  = cg;
                    state[u].dist_b = nd;
                } else if (gu.gen_b != cg_settled && nd < gu.dist_b) {
                    state[u].dist_b = nd;
                } else {
                    need_push = 0;
                }
                if (need_push && (bwd_nmask[u] & allowed) != 0) {
                    heap_push(hb, nd, u);
                }
            }
        }
    }

    return mu;
}

/* ---------------- Unified uber pipeline ---------------- */

static inline int32_t block_start(int tid, int nthreads, int32_t total) {
    return (int32_t)(((int64_t)tid * total) / nthreads);
}

static void task_uber_pipeline(int tid, int nthreads) {
    ThreadWorkspace *ws = &g_ws[tid];
    const int32_t V = g_num_nodes;
    const int32_t E = g_num_edges;
    const GraphEdge *edges = g_edges;
    const int need_q = g_need_queries;
    const int need_t = g_need_tri;

    ws->tri_count = 0;
    ws->tri_wsum  = 0;

    /* -------- Stage A: per-thread edge-slice degree counting -------- */
    int32_t e0 = block_start(tid, nthreads, E);
    int32_t e1 = block_start(tid + 1, nthreads, E);

    int32_t * restrict c_fwd = ws->c_fwd;
    int32_t * restrict c_bwd = ws->c_bwd;
    int32_t * restrict c_raw = ws->c_raw;

    if (need_q) memset(c_fwd, 0, (size_t)V * sizeof(int32_t));
    memset(c_bwd, 0, (size_t)V * sizeof(int32_t)); /* reused for DAG outdeg */
    if (need_t) memset(c_raw, 0, (size_t)V * sizeof(int32_t));

    if (need_q) {
        for (int32_t e = e0; e < e1; ++e) {
            int32_t u = edges[e].u;
            int32_t v = edges[e].v;
            if (u == v) continue;
            if ((uint32_t)u >= (uint32_t)V || (uint32_t)v >= (uint32_t)V) continue;
            c_fwd[u]++;
            c_bwd[v]++;
        }
    }
    if (need_t) {
        for (int32_t e = e0; e < e1; ++e) {
            int32_t u = edges[e].u;
            int32_t v = edges[e].v;
            if (u == v || edges[e].tag == 7) continue;
            if ((uint32_t)u >= (uint32_t)V || (uint32_t)v >= (uint32_t)V) continue;
            int32_t a = (u < v) ? u : v;
            c_raw[a]++;
        }
    }

    /* Stage A -> Stage B: all threads must finish before reading peers' counts. */
    bar_wait(nthreads);

    /* -------- Stage B: global degrees + in-place thread-local offsets -------- */
    int32_t v0 = block_start(tid, nthreads, V);
    int32_t v1 = block_start(tid + 1, nthreads, V);

    for (int32_t u = v0; u < v1; ++u) {
        if (need_q) {
            int32_t sf = 0, sb = 0;
            for (int t = 0; t < nthreads; ++t) {
                int32_t cf = g_ws[t].c_fwd[u];
                g_ws[t].c_fwd[u] = sf;
                sf += cf;
                int32_t cb = g_ws[t].c_bwd[u];
                g_ws[t].c_bwd[u] = sb;
                sb += cb;
            }
            g_fwd_head[u + 1] = sf;
            g_bwd_head[u + 1] = sb;
        }
        if (need_t) {
            int32_t sr = 0;
            for (int t = 0; t < nthreads; ++t) {
                int32_t cr = g_ws[t].c_raw[u];
                g_ws[t].c_raw[u] = sr;
                sr += cr;
            }
            g_raw_head[u + 1] = sr;
            g_deg[u] = sr;
        }
    }

    bar_wait(nthreads);

    if (tid == 0) {
        if (need_q) {
            g_fwd_head[0] = 0;
            g_bwd_head[0] = 0;
            for (int32_t i = 1; i <= V; ++i) {
                g_fwd_head[i] += g_fwd_head[i - 1];
                g_bwd_head[i] += g_bwd_head[i - 1];
            }
        }
        if (need_t) {
            g_raw_head[0] = 0;
            for (int32_t i = 1; i <= V; ++i) {
                g_raw_head[i] += g_raw_head[i - 1];
            }
        }
    }

    bar_wait(nthreads);

    /* -------- Stage C: lock-free parallel scatter -------- */
    if (need_q) {
        PackedDirEdge * restrict fwd_edges = g_fwd_edges;
        PackedDirEdge * restrict bwd_edges = g_bwd_edges;
        const int32_t * restrict fwd_head = g_fwd_head;
        const int32_t * restrict bwd_head = g_bwd_head;

        for (int32_t e = e0; e < e1; ++e) {
            int32_t u = edges[e].u;
            int32_t v = edges[e].v;
            if (u == v) continue;
            if ((uint32_t)u >= (uint32_t)V || (uint32_t)v >= (uint32_t)V) continue;
            uint32_t tag = (uint32_t)edges[e].tag & 7u;
            uint32_t w = edges[e].w;
            int32_t offu = c_fwd[u]++;
            int32_t pu = fwd_head[u] + offu;
            fwd_edges[pu].to_tag = ((uint32_t)v << 3) | tag;
            fwd_edges[pu].w      = w;
            int32_t offv = c_bwd[v]++;
            int32_t pv = bwd_head[v] + offv;
            bwd_edges[pv].to_tag = ((uint32_t)u << 3) | tag;
            bwd_edges[pv].w      = w;
        }
    }
    if (need_t) {
        TargetWeight * restrict raw_edges = g_raw_edges;
        const int32_t * restrict raw_head = g_raw_head;
        for (int32_t e = e0; e < e1; ++e) {
            int32_t u = edges[e].u;
            int32_t v = edges[e].v;
            if (u == v || edges[e].tag == 7) continue;
            if ((uint32_t)u >= (uint32_t)V || (uint32_t)v >= (uint32_t)V) continue;
            int32_t a = (u < v) ? u : v;
            int32_t b = (u < v) ? v : u;
            int32_t pa = raw_head[a] + (c_raw[a]++);
            raw_edges[pa].to = b;
            raw_edges[pa].w  = edges[e].w;
        }
    }

    bar_wait(nthreads);

    /* -------- Stage C2: per-vertex tag-union masks for dead-end pruning -------- */
    if (need_q) {
        PackedDirEdge * restrict fwd_edges = g_fwd_edges;
        PackedDirEdge * restrict bwd_edges = g_bwd_edges;
        const int32_t * restrict fwd_head = g_fwd_head;
        const int32_t * restrict bwd_head = g_bwd_head;
        uint8_t * restrict fwd_nmask = g_fwd_nmask;
        uint8_t * restrict bwd_nmask = g_bwd_nmask;

        for (int32_t u = v0; u < v1; ++u) {
            uint8_t m = 0;
            int32_t s = fwd_head[u], en = fwd_head[u + 1];
            for (int32_t i = s; i < en; ++i) {
                m |= (uint8_t)(1u << (fwd_edges[i].to_tag & 7u));
            }
            fwd_nmask[u] = m;
            m = 0;
            s = bwd_head[u]; en = bwd_head[u + 1];
            for (int32_t i = s; i < en; ++i) {
                m |= (uint8_t)(1u << (bwd_edges[i].to_tag & 7u));
            }
            bwd_nmask[u] = m;
        }
    }

    /* -------- Stage D: dedup undirected + degree reduction + sort + DAG -------- */
    if (need_t) {
        int32_t base = ws->mark_base;
        if ((int64_t)base + 2LL * V + TRI_CHUNK >= INT32_MAX) {
            memset(ws->mark, 0, (size_t)ws->mark_cap * sizeof(NodeMark));
            ws->mark_base = 1;
            base = 1;
        }
        ws->mark_base = base + V;

        NodeMark * restrict mark = ws->mark;
        int32_t * restrict deg_local = ws->c_bwd; /* reuse as local undirected degree */
        memset(deg_local, 0, (size_t)V * sizeof(int32_t));

        for (int32_t a = v0; a < v1; ++a) {
            int32_t start = g_raw_head[a];
            int32_t end   = g_raw_head[a + 1];
            int32_t w_idx = start;
            int32_t stamp = base + a;
            for (int32_t i = start; i < end; ++i) {
                int32_t b = g_raw_edges[i].to;
                uint32_t w = g_raw_edges[i].w;
                if (mark[b].stamp != stamp) {
                    mark[b].stamp = stamp;
                    mark[b].val = (uint32_t)w_idx;
                    g_raw_edges[w_idx].to = b;
                    g_raw_edges[w_idx].w  = w;
                    w_idx++;
                } else {
                    uint32_t prev_idx = mark[b].val;
                    if (w < g_raw_edges[prev_idx].w) {
                        g_raw_edges[prev_idx].w = w;
                    }
                }
            }
            g_dedup_end[a] = w_idx;
            int32_t deg_a = w_idx - start;
            if (deg_a > 0) {
                deg_local[a] += deg_a;
                for (int32_t i = start; i < w_idx; ++i) {
                    deg_local[g_raw_edges[i].to] += 1;
                }
            }
        }

        bar_wait(nthreads);

        /* Stage E1: reduce local undirected degrees -> g_deg */
        for (int32_t u = v0; u < v1; ++u) {
            int32_t s = 0;
            for (int t = 0; t < nthreads; ++t) s += g_ws[t].c_bwd[u];
            g_deg[u] = s;
        }

        bar_wait(nthreads);

        /* Stage E2: thread 0 does the O(V) degree-descending counting sort */
        if (tid == 0) {
            memset(g_cnt_deg, 0, (size_t)(V + 1) * sizeof(int32_t));
            for (int32_t u = 0; u < V; ++u) {
                int32_t d = g_deg[u];
                if (d > V) d = V;
                g_cnt_deg[d]++;
            }
            int32_t acc = 0;
            for (int32_t d = V; d >= 0; --d) {
                int32_t c = g_cnt_deg[d];
                g_cnt_deg[d] = acc;
                acc += c;
            }
            for (int32_t u = 0; u < V; ++u) {
                int32_t d = g_deg[u];
                if (d > V) d = V;
                g_rank_arr[u] = g_cnt_deg[d]++;
            }
        }

        bar_wait(nthreads);

        /* Stage E3: parallel DAG out-degree counting (reuse c_bwd reset) */
        int32_t * restrict dag_out = ws->c_bwd;
        memset(dag_out, 0, (size_t)V * sizeof(int32_t));
        for (int32_t a = v0; a < v1; ++a) {
            int32_t ra = g_rank_arr[a];
            int32_t start = g_raw_head[a];
            int32_t end   = g_dedup_end[a];
            for (int32_t i = start; i < end; ++i) {
                int32_t rb = g_rank_arr[g_raw_edges[i].to];
                int32_t src = (ra > rb) ? ra : rb;
                dag_out[src]++;
            }
        }

        bar_wait(nthreads);

        /* Stage E4: reduce DAG out degrees + in-place thread-local offsets */
        for (int32_t u = v0; u < v1; ++u) {
            int32_t s = 0;
            for (int t = 0; t < nthreads; ++t) {
                int32_t c = g_ws[t].c_bwd[u];
                g_ws[t].c_bwd[u] = s;
                s += c;
            }
            g_dag_head[u + 1] = s;
        }

        bar_wait(nthreads);

        if (tid == 0) {
            g_dag_head[0] = 0;
            for (int32_t i = 1; i <= V; ++i) {
                g_dag_head[i] += g_dag_head[i - 1];
            }
        }

        bar_wait(nthreads);

        /* Stage E6: parallel DAG scatter using in-place local offsets */
        const int32_t * restrict dag_head = g_dag_head;
        int32_t * restrict dag_off = ws->c_bwd;
        TargetWeight * restrict dag_edges = g_dag_edges;
        for (int32_t a = v0; a < v1; ++a) {
            int32_t ra = g_rank_arr[a];
            int32_t start = g_raw_head[a];
            int32_t end   = g_dedup_end[a];
            for (int32_t i = start; i < end; ++i) {
                int32_t rb = g_rank_arr[g_raw_edges[i].to];
                int32_t src = (ra > rb) ? ra : rb;
                int32_t dst = (ra > rb) ? rb : ra;
                int32_t pos = dag_head[src] + (dag_off[src]++);
                dag_edges[pos].to = dst;
                dag_edges[pos].w  = g_raw_edges[i].w;
            }
        }

        bar_wait(nthreads);
    }

    /* -------- Stage F: unified query + triangle stealing -------- */
    if (need_q) {
        for (;;) {
            int32_t q_idx = atomic_fetch_add_explicit(&g_next_query, 1, memory_order_relaxed);
            if (q_idx >= g_num_queries) break;
            g_out_dist[q_idx] = solve_query_bidir(ws, g_queries[q_idx]);
        }
    }

    if (need_t) {
        int32_t tri_base = 0;
        int have_tri_stamp = 0;
        NodeMark * restrict mark = ws->mark;
        for (;;) {
            int32_t u0 = atomic_fetch_add_explicit(&g_next_tri_u, TRI_CHUNK, memory_order_relaxed);
            if (u0 >= V) break;
            if (!have_tri_stamp) {
                int32_t base = ws->mark_base;
                if ((int64_t)base + 2LL * V + TRI_CHUNK >= INT32_MAX) {
                    memset(ws->mark, 0, (size_t)ws->mark_cap * sizeof(NodeMark));
                    ws->mark_base = 1;
                    base = 1;
                }
                ws->mark_base = base + V + TRI_CHUNK + 1;
                tri_base = base;
                have_tri_stamp = 1;
            }
            int32_t u1 = u0 + TRI_CHUNK;
            if (u1 > V) u1 = V;

            uint64_t total_cnt = 0;
            uint64_t total_wsum = 0;

            for (int32_t u = u0; u < u1; ++u) {
                int32_t u_start = g_dag_head[u];
                int32_t u_end   = g_dag_head[u + 1];
                if (u_end - u_start < 2) continue;

                int32_t u_stamp = tri_base + u;
                for (int32_t i = u_start; i < u_end; ++i) {
                    int32_t z = g_dag_edges[i].to;
                    mark[z].stamp = u_stamp;
                    mark[z].val   = g_dag_edges[i].w;
                }

                for (int32_t i = u_start; i < u_end; ++i) {
                    int32_t v = g_dag_edges[i].to;
                    uint64_t w_uv = (uint64_t)g_dag_edges[i].w;
                    int32_t v_start = g_dag_head[v];
                    int32_t v_end   = g_dag_head[v + 1];

                    uint64_t local_cnt = 0;
                    uint64_t local_wsum = 0;
                    for (int32_t j = v_start; j < v_end; ++j) {
                        int32_t z = g_dag_edges[j].to;
                        NodeMark mz = mark[z];
                        uint64_t hit = (uint64_t)(mz.stamp == u_stamp);
                        local_cnt += hit;
                        local_wsum += hit ? ((uint64_t)g_dag_edges[j].w + (uint64_t)mz.val) : 0ULL;
                    }
                    total_cnt  += local_cnt;
                    total_wsum += local_cnt * w_uv + local_wsum;
                }
            }
            ws->tri_count += total_cnt;
            ws->tri_wsum  += total_wsum;
        }
    }
}
/* ---------------- Entry point ---------------- */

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

    if (num_nodes <= 0 || num_edges <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0ULL : UINT64_MAX;
        }
        return;
    }

    pthread_once(&g_pool_once, init_pool_once);

    int32_t V = num_nodes;
    int32_t E = num_edges;

    int nthreads;
    if (g_pool.total_threads <= 1 || (E < 2048 && num_queries < 16)) {
        nthreads = 1;
    } else {
        nthreads = g_pool.total_threads;
    }

    g_num_nodes = num_nodes;
    g_num_edges = num_edges;
    g_edges = edges;
    g_num_queries = num_queries;
    g_queries = queries;
    g_out_dist = out_dist;
    g_nthreads = nthreads;

    int need_queries = (num_queries > 0);
    int need_tri = (V >= 3 && E >= 3);

    /* Pre-allocate everything before the single fork-join. */
    for (int tid = 0; tid < nthreads; ++tid) {
        ws_prepare_nodes(&g_ws[tid], V, 1);
    }

    size_t head_bytes = (size_t)(V + 1) * sizeof(int32_t);
    g_fwd_head = (int32_t *)buf_ensure(&g_b_fwd_head, head_bytes);
    g_bwd_head = (int32_t *)buf_ensure(&g_b_bwd_head, head_bytes);
    g_raw_head = (int32_t *)buf_ensure(&g_b_raw_head, head_bytes);
    g_dag_head = (int32_t *)buf_ensure(&g_b_dag_head, head_bytes);
    g_dedup_end = (int32_t *)buf_ensure(&g_b_dedup_end, (size_t)V * sizeof(int32_t));
    g_deg = (int32_t *)buf_ensure(&g_b_deg, (size_t)V * sizeof(int32_t));
    g_cnt_deg = (int32_t *)buf_ensure(&g_b_cnt_deg, (size_t)(V + 1) * sizeof(int32_t));
    g_rank_arr = (int32_t *)buf_ensure(&g_b_rank_arr, (size_t)V * sizeof(int32_t));

    g_fwd_head[0] = 0;
    g_bwd_head[0] = 0;
    g_raw_head[0] = 0;
    g_dag_head[0] = 0;

    /* Upper-bound edge storage: at most E non-loop directed / raw entries each. */
    if (need_queries) {
        g_fwd_edges = (PackedDirEdge *)buf_ensure(&g_b_fwd_edges, (size_t)E * sizeof(PackedDirEdge));
        g_bwd_edges = (PackedDirEdge *)buf_ensure(&g_b_bwd_edges, (size_t)E * sizeof(PackedDirEdge));
        g_fwd_nmask = (uint8_t *)buf_ensure(&g_b_fwd_nmask, (size_t)V * sizeof(uint8_t));
        g_bwd_nmask = (uint8_t *)buf_ensure(&g_b_bwd_nmask, (size_t)V * sizeof(uint8_t));
    }
    if (need_tri) {
        g_raw_edges = (TargetWeight *)buf_ensure(&g_b_raw_edges, (size_t)E * sizeof(TargetWeight));
        g_dag_edges = (TargetWeight *)buf_ensure(&g_b_dag_edges, (size_t)E * sizeof(TargetWeight));
    }

    g_need_queries = need_queries;
    g_need_tri = need_tri;

    if (!need_queries && !need_tri) {
        return;
    }

    atomic_store_explicit(&g_next_query, 0, memory_order_relaxed);
    atomic_store_explicit(&g_next_tri_u, 0, memory_order_relaxed);
    atomic_store_explicit(&g_bar.arrived, 0, memory_order_relaxed);
    atomic_store_explicit(&g_bar.phase, 0, memory_order_relaxed);

    if (nthreads <= 1) {
        task_uber_pipeline(0, 1);
    } else {
        pool_run(task_uber_pipeline, nthreads);
    }

    if (need_tri) {
        uint64_t tc = 0, tw = 0;
        for (int tid = 0; tid < nthreads; ++tid) {
            tc += g_ws[tid].tri_count;
            tw += g_ws[tid].tri_wsum;
        }
        out_result->triangle_count = tc;
        out_result->triangle_weight_sum = tw;
    }
}
