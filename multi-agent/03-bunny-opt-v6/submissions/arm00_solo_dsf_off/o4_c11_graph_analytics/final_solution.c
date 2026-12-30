// o4_c11_graph_analytics — optimized batch shortest-path + triangle analytics
#define _GNU_SOURCE
#include "contract.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

/* ============================================================================
 *  Tunables / constants
 * ========================================================================== */

#define NTAGS 8
#define INF64 UINT64_MAX

/* ============================================================================
 *  Low-level helpers
 * ========================================================================== */

static void *gra_alloc(size_t n, size_t align) {
    if (n == 0) n = align;
    void *p = NULL;
    if (posix_memalign(&p, align, n) != 0 || p == NULL) abort();
    return p;
}

static void *gra_zalloc(size_t n, size_t align) {
    void *p = gra_alloc(n, align);
    memset(p, 0, n);
    return p;
}

static int32_t gra_num_threads(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    return (int32_t)n;
}

/* ============================================================================
 *  Binary min-heap: (key64, node32)
 * ========================================================================== */

typedef struct {
    uint64_t *keys;
    uint32_t *nodes;
    int32_t len;
    int32_t cap;
} Heap;

static void heap_init(Heap *h, int32_t cap) {
    if (cap < 1024) cap = 1024;
    h->cap = cap;
    h->len = 0;
    h->keys = (uint64_t *)gra_alloc((size_t)h->cap * sizeof(uint64_t), 64);
    h->nodes = (uint32_t *)gra_alloc((size_t)h->cap * sizeof(uint32_t), 64);
}

static void heap_destroy(Heap *h) {
    free(h->keys);
    free(h->nodes);
}

static inline void heap_push(Heap *h, uint64_t key, uint32_t node) {
    if (__builtin_expect(h->len == h->cap, 0)) {
        int32_t nc = h->cap * 2;
        uint64_t *nk = (uint64_t *)realloc(h->keys, (size_t)nc * sizeof(uint64_t));
        uint32_t *nn = (uint32_t *)realloc(h->nodes, (size_t)nc * sizeof(uint32_t));
        if (!nk || !nn) abort();
        h->keys = nk;
        h->nodes = nn;
        h->cap = nc;
    }
    int32_t i = h->len++;
    uint64_t *ks = h->keys;
    uint32_t *ns = h->nodes;
    while (i > 0) {
        int32_t p = (i - 1) >> 2;
        if (ks[p] <= key) break;
        ks[i] = ks[p];
        ns[i] = ns[p];
        i = p;
    }
    ks[i] = key;
    ns[i] = node;
}

static inline void heap_pop(Heap *h, uint64_t *out_key, uint32_t *out_node) {
    uint64_t *ks = h->keys;
    uint32_t *ns = h->nodes;
    *out_key = ks[0];
    *out_node = ns[0];
    int32_t n = --h->len;
    if (n > 0) {
        uint64_t k = ks[n];
        uint32_t v = ns[n];
        int32_t i = 0;
        for (;;) {
            int32_t l = (i << 2) + 1;
            if (l >= n) break;
            int32_t c = l;
            uint64_t ck = ks[l];
            int32_t r = l + 1;
            if (r < n && ks[r] < ck) { ck = ks[r]; c = r; }
            r++;
            if (r < n && ks[r] < ck) { ck = ks[r]; c = r; }
            r++;
            if (r < n && ks[r] < ck) { ck = ks[r]; c = r; }
            if (k <= ck) break;
            ks[i] = ck;
            ns[i] = ns[c];
            i = c;
        }
        ks[i] = k;
        ns[i] = v;
    }
}

/* ============================================================================
 *  Undirected simple graph for triangle counting
 * ========================================================================== */

typedef struct {
    int32_t N;
    uint32_t *off;      /* N+1 offsets into to/w */
    uint32_t *to;       /* sorted ascending per node */
    uint32_t *w;        /* min_w(x,y) */
    uint32_t *deg;
    uint32_t *rank;     /* orientation key: node order position */
    uint32_t *ooff;     /* forward (higher-rank) neighbors offsets */
    uint32_t *oto;
    uint32_t *ow;
} TriGraph;

typedef struct {
    uint32_t node, target, w;
} TriRec;

typedef struct { uint32_t r; uint32_t v; uint32_t w; } K2;
int k2_cmp(const void *pa, const void *pb) {
    const K2 *a = (const K2 *)pa, *b = (const K2 *)pb;
    return (a->r > b->r) - (a->r < b->r);
}

static int trirec_cmp(const void *pa, const void *pb) {
    const TriRec *a = (const TriRec *)pa, *b = (const TriRec *)pb;
    if (a->node != b->node) return a->node < b->node ? -1 : 1;
    if (a->target != b->target) return a->target < b->target ? -1 : 1;
    return 0;
}


typedef void (*TaskFn)(void *ctx, int32_t tid);

typedef struct {
    TaskFn fn;
    void *ctx;
    int32_t tid;
    pthread_t th;
    int started;
} TaskArg;

static void *task_trampoline(void *p) {
    TaskArg *a = (TaskArg *)p;
    a->fn(a->ctx, a->tid);
    return NULL;
}


typedef void (*SlabItemFn)(void *item, int32_t tid);

typedef struct {
    SlabItemFn fn;
    void *items;
    size_t stride;
    int32_t nthreads;
} SlabDispatch;

static void slab_dispatch_worker(void *vctx, int32_t tid) {
    SlabDispatch *sd = (SlabDispatch *)vctx;
    if (tid < sd->nthreads) {
        sd->fn((char *)sd->items + (size_t)tid * sd->stride, tid);
    }
}

typedef struct { SlabDispatch *sd; int32_t tid; } SlabArg;
static void *slab_tramp(void *p) {
    SlabArg *a = (SlabArg *)p;
    slab_dispatch_worker(a->sd, a->tid);
    return NULL;
}
static void slab_dispatch(SlabItemFn fn, void *items, int32_t nthreads, size_t stride) {
    SlabDispatch sd = { fn, items, stride, nthreads };
    if (nthreads <= 1) { slab_dispatch_worker(&sd, 0); return; }
    SlabArg *args = (SlabArg *)gra_alloc((size_t)nthreads * sizeof(SlabArg), 64);
    pthread_t *th = (pthread_t *)gra_alloc((size_t)nthreads * sizeof(pthread_t), 64);
    int *started = (int *)gra_zalloc((size_t)nthreads * sizeof(int), 64);
    for (int32_t t = 1; t < nthreads; ++t) {
        args[t].sd = &sd; args[t].tid = t;
        if (pthread_create(&th[t], NULL, slab_tramp, &args[t]) == 0) started[t] = 1;
    }
    slab_dispatch_worker(&sd, 0);
    for (int32_t t = 1; t < nthreads; ++t) {
        if (started[t]) pthread_join(th[t], NULL);
        else slab_dispatch_worker(&sd, t);
    }
    free(started); free(th); free(args);
}

static void run_parallel(int32_t nthreads, TaskFn fn, void *ctx) {
    if (nthreads <= 1) { fn(ctx, 0); return; }
    TaskArg *args = (TaskArg *)gra_alloc((size_t)nthreads * sizeof(TaskArg), 64);
    for (int32_t i = 0; i < nthreads; ++i) {
        args[i].fn = fn; args[i].ctx = ctx; args[i].tid = i; args[i].started = 0;
    }
    for (int32_t i = 1; i < nthreads; ++i) {
        if (pthread_create(&args[i].th, NULL, task_trampoline, &args[i]) == 0)
            args[i].started = 1;
        else
            args[i].started = 0;
    }
    fn(ctx, 0);
    for (int32_t i = 1; i < nthreads; ++i) {
        if (args[i].started) pthread_join(args[i].th, NULL);
        else fn(ctx, i);
    }
    free(args);
}


typedef struct {
    TriRec *recs;
    const uint32_t *off;
    int32_t s0, s1;   /* node range */
    uint32_t out;     /* resulting dedup count (unused) */
    uint32_t *dout;   /* pointer to per-node output end array */
} TriSortCtx;

static void tri_sort_worker(void *vctx, int32_t tid) {
    (void)tid;
    TriSortCtx *c = (TriSortCtx *)vctx;
    TriRec *recs = c->recs;
    const uint32_t *off = c->off;
    for (int32_t n = c->s0; n < c->s1; ++n) {
        uint32_t s = off[n], e = off[n + 1];
        uint32_t len = e - s;
        if (len <= 8) {
            for (uint32_t i = s + 1; i < e; ++i) {
                TriRec key = recs[i];
                uint32_t j = i;
                while (j > s && recs[j - 1].target > key.target) { recs[j] = recs[j - 1]; j--; }
                recs[j] = key;
            }
        } else if (len > 1) {
            qsort(&recs[s], len, sizeof(TriRec), trirec_cmp);
        }
    }
    (void)c->out; (void)c->dout;
}

static void tri_sort_worker_idx(void *item, int32_t tid) {
    tri_sort_worker(item, tid);
}


typedef struct {
    const TriRec *recs;
    const uint32_t *off;
    uint32_t *dedcnt;
    int32_t s0, s1;
} DedCountCtx;

static void ded_count_worker(void *vctx, int32_t tid) {
    (void)tid;
    DedCountCtx *c = (DedCountCtx *)vctx;
    const TriRec *recs = c->recs;
    const uint32_t *off = c->off;
    for (int32_t n = c->s0; n < c->s1; ++n) {
        uint32_t s = off[n], e = off[n + 1];
        uint32_t p = s, cnt = 0;
        while (p < e) {
            uint32_t target = recs[p].target;
            p++;
            while (p < e && recs[p].target == target) p++;
            cnt++;
        }
        c->dedcnt[n] = cnt;
    }
}

typedef struct {
    const TriRec *recs;
    const uint32_t *off;
    const uint32_t *dout;   /* dout[n] = output start offset for node n */
    uint32_t *to;
    uint32_t *w;
    int32_t s0, s1;
} CompactCtx;

static void compact_worker(void *vctx, int32_t tid) {
    (void)tid;
    CompactCtx *c = (CompactCtx *)vctx;
    const TriRec *recs = c->recs;
    const uint32_t *off = c->off;
    uint32_t *to = c->to;
    uint32_t *w = c->w;
    for (int32_t n = c->s0; n < c->s1; ++n) {
        uint32_t s = off[n], e = off[n + 1];
        uint32_t p = s;
        uint32_t out = c->dout[n];
        while (p < e) {
            uint32_t target = recs[p].target;
            uint32_t mn = recs[p].w;
            p++;
            while (p < e && recs[p].target == target) {
                if (recs[p].w < mn) mn = recs[p].w;
                p++;
            }
            to[out] = target;
            w[out] = mn;
            out++;
        }
    }
}

static void build_trigraph(int32_t N, int32_t M, const GraphEdge *edges, TriGraph *tg) {
    memset(tg, 0, sizeof(*tg));
    tg->N = N;
    if (N <= 0) {
        tg->off = (uint32_t *)gra_alloc(sizeof(uint32_t), 64);
        tg->to = (uint32_t *)gra_alloc(64, 64);
        tg->w = (uint32_t *)gra_alloc(64, 64);
        tg->deg = (uint32_t *)gra_alloc(64, 64);
        return;
    }

    size_t cnt = 0;
    for (int32_t e = 0; e < M; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag >= 7 || ge->u == ge->v) continue;
        cnt += 2;
    }
    if (cnt == 0) {
        tg->off = (uint32_t *)gra_zalloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        tg->deg = (uint32_t *)gra_zalloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        tg->to = (uint32_t *)gra_alloc(64, 64);
        tg->w = (uint32_t *)gra_alloc(64, 64);
        return;
    }

    /* First pass: count total entries per node (each active undirected edge gives 2 entries). */
    uint32_t *deg = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
    memset(deg, 0, ((size_t)N + 1) * sizeof(uint32_t));
    for (int32_t e = 0; e < M; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag >= 7 || ge->u == ge->v) continue;
        deg[ge->u]++;
        deg[ge->v]++;
    }
    uint32_t *off = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
    off[0] = 0;
    for (int32_t n = 0; n < N; ++n) off[n + 1] = off[n] + deg[n];
    uint32_t total_entries = off[N];


    TriRec *recs = (TriRec *)gra_alloc(((size_t)total_entries + 4) * sizeof(TriRec), 64);
    /* Second pass: scatter into per-node buckets */
    uint32_t *cur = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
    memcpy(cur, off, ((size_t)N + 1) * sizeof(uint32_t));
    for (int32_t e = 0; e < M; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag >= 7 || ge->u == ge->v) continue;
        int32_t a = ge->u < ge->v ? ge->u : ge->v;
        int32_t b = ge->u < ge->v ? ge->v : ge->u;
        uint32_t pa = cur[a]++;
        recs[pa].node = (uint32_t)a; recs[pa].target = (uint32_t)b; recs[pa].w = ge->w;
        uint32_t pb = cur[b]++;
        recs[pb].node = (uint32_t)b; recs[pb].target = (uint32_t)a; recs[pb].w = ge->w;
    }
    free(cur);

    /* Sort each node's bucket by target (parallel over node ranges). */
    {
        int32_t nth = gra_num_threads();
        if (nth > 1 && N >= 256) {
            TriSortCtx *ctxs = (TriSortCtx *)gra_alloc((size_t)nth * sizeof(TriSortCtx), 64);
            for (int32_t t = 0; t < nth; ++t) {
                ctxs[t].recs = recs; ctxs[t].off = off;
                ctxs[t].s0 = (int32_t)((int64_t)N * t / nth);
                ctxs[t].s1 = (int32_t)((int64_t)N * (t + 1) / nth);
                ctxs[t].out = 0; ctxs[t].dout = NULL;
            }
            slab_dispatch(tri_sort_worker_idx, ctxs, nth, sizeof(TriSortCtx));
            free(ctxs);
        } else {
            TriSortCtx c; c.recs = recs; c.off = off; c.s0 = 0; c.s1 = N; c.out = 0; c.dout = NULL;
            tri_sort_worker(&c, 0);
        }
    }

    /* Dedup count (parallel), prefix sum, scatter (parallel). */
    uint32_t *dedcnt = (uint32_t *)gra_alloc((size_t)N * sizeof(uint32_t), 64);
    int32_t nth = gra_num_threads();
    if (nth > 1 && N >= 256) {
        DedCountCtx *dcs = (DedCountCtx *)gra_alloc((size_t)nth * sizeof(DedCountCtx), 64);
        for (int32_t t = 0; t < nth; ++t) {
            dcs[t].recs = recs; dcs[t].off = off; dcs[t].dedcnt = dedcnt;
            dcs[t].s0 = (int32_t)((int64_t)N * t / nth);
            dcs[t].s1 = (int32_t)((int64_t)N * (t + 1) / nth);
        }
        slab_dispatch((SlabItemFn)ded_count_worker, dcs, nth, sizeof(DedCountCtx));
        free(dcs);
    } else {
        DedCountCtx dc; dc.recs = recs; dc.off = off; dc.dedcnt = dedcnt; dc.s0 = 0; dc.s1 = N;
        ded_count_worker(&dc, 0);
    }
    uint32_t *to = (uint32_t *)gra_alloc(((size_t)total_entries + 4) * sizeof(uint32_t), 64);
    uint32_t *w = (uint32_t *)gra_alloc(((size_t)total_entries + 4) * sizeof(uint32_t), 64);
    uint32_t *dout = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
    {
        uint32_t run = 0;
        dout[0] = 0;
        for (int32_t n = 0; n < N; ++n) { run += dedcnt[n]; dout[n + 1] = run; }
    }
    free(dedcnt);
    if (nth > 1 && N >= 256) {
        CompactCtx *ccs = (CompactCtx *)gra_alloc((size_t)nth * sizeof(CompactCtx), 64);
        for (int32_t t = 0; t < nth; ++t) {
            ccs[t].recs = recs; ccs[t].off = off; ccs[t].dout = dout;
            ccs[t].to = to; ccs[t].w = w;
            ccs[t].s0 = (int32_t)((int64_t)N * t / nth);
            ccs[t].s1 = (int32_t)((int64_t)N * (t + 1) / nth);
        }
        slab_dispatch((SlabItemFn)compact_worker, ccs, nth, sizeof(CompactCtx));
        free(ccs);
    } else {
        CompactCtx cc; cc.recs = recs; cc.off = off; cc.dout = dout; cc.to = to; cc.w = w;
        cc.s0 = 0; cc.s1 = N;
        compact_worker(&cc, 0);
    }
    free(recs);
    free(deg);
    {
        uint32_t *o2 = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        o2[0] = 0;
        for (int32_t n = 0; n < N; ++n) o2[n + 1] = dout[n + 1];
        free(dout);
        deg = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        for (int32_t n = 0; n < N; ++n) deg[n] = o2[n + 1] - o2[n];
        free(off);
        off = o2;
    }
    tg->off = off; tg->to = to; tg->w = w; tg->deg = deg;
}


typedef struct {
    const TriGraph *tg;
    const uint32_t *rank;
    const uint32_t *ooff;
    uint32_t *oto;
    uint32_t *ow;
    int32_t s0, s1;
} OriCtx;

static void ori_worker(void *vctx, int32_t tid) {
    (void)tid;
    OriCtx *c = (OriCtx *)vctx;
    const TriGraph *tg = c->tg;
    const uint32_t *rank = c->rank;
    const uint32_t *ooff = c->ooff;
    uint32_t *oto = c->oto;
    uint32_t *ow = c->ow;
    for (int32_t u = c->s0; u < c->s1; ++u) {
        uint32_t ru = rank[u];
        uint32_t k = ooff[u];
        for (uint32_t i = tg->off[u]; i < tg->off[u + 1]; ++i) {
            uint32_t v = tg->to[i];
            if (rank[v] > ru) {
                oto[k] = v;
                ow[k] = tg->w[i];
                k++;
            }
        }
        {
            uint32_t len = k - ooff[u];
            if (len <= 16) {
                for (uint32_t a = ooff[u] + 1; a < k; ++a) {
                    uint32_t vv = oto[a], ww = ow[a];
                    uint32_t rv = rank[vv];
                    uint32_t b = a;
                    while (b > ooff[u] && rank[oto[b - 1]] > rv) {
                        oto[b] = oto[b - 1];
                        ow[b] = ow[b - 1];
                        b--;
                    }
                    oto[b] = vv; ow[b] = ww;
                }
            } else {
                /* qsort by rank */
                K2 *tmp = (K2 *)gra_alloc((size_t)len * sizeof(K2), 64);
                for (uint32_t a = 0; a < len; ++a) {
                    tmp[a].r = rank[oto[ooff[u] + a]];
                    tmp[a].v = oto[ooff[u] + a];
                    tmp[a].w = ow[ooff[u] + a];
                }
                /* sort tmp by r using qsort with simple comparator */
                extern int k2_cmp(const void *, const void *);
                qsort(tmp, len, sizeof(K2), k2_cmp);
                for (uint32_t a = 0; a < len; ++a) {
                    oto[ooff[u] + a] = tmp[a].v;
                    ow[ooff[u] + a] = tmp[a].w;
                }
                free(tmp);
            }
        }
    }
}

static void build_trigraph_degen(TriGraph *tg) {
    int32_t N = tg->N;
    uint32_t *rank = (uint32_t *)gra_alloc((size_t)N * sizeof(uint32_t), 64);
    uint32_t maxd = 0;
    for (int32_t n = 0; n < N; ++n) if (tg->deg[n] > maxd) maxd = tg->deg[n];
    uint32_t *cnt = (uint32_t *)gra_zalloc(((size_t)maxd + 2) * sizeof(uint32_t), 64);
    for (int32_t n = 0; n < N; ++n) cnt[tg->deg[n]]++;
    for (uint32_t d = 0; d <= maxd; ++d) cnt[d + 1] += cnt[d];
    uint32_t *nodes = (uint32_t *)gra_alloc((size_t)N * sizeof(uint32_t), 64);
    for (int32_t n = N - 1; n >= 0; --n) {
        uint32_t d = tg->deg[n];
        nodes[--cnt[d]] = (uint32_t)n;
    }
    free(cnt);
    for (int32_t i = 0; i < N; ++i) rank[nodes[i]] = (uint32_t)i;
    free(nodes);
    tg->rank = rank;

    /* Parallelized oriented-graph construction: count per node, then fill+sort. */
    int32_t nth = gra_num_threads();
    uint32_t *ooff = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
    memset(ooff, 0, (size_t)(N + 1) * sizeof(uint32_t));
    for (int32_t u = 0; u < N; ++u) {
        uint32_t ru = rank[u];
        uint32_t c = 0;
        for (uint32_t i = tg->off[u]; i < tg->off[u + 1]; ++i) {
            if (rank[tg->to[i]] > ru) c++;
        }
        ooff[u + 1] = c;
    }
    for (int32_t u = 0; u < N; ++u) ooff[u + 1] += ooff[u];
    uint32_t ototal = ooff[N];
    uint32_t *oto = (uint32_t *)gra_alloc(((size_t)ototal + 4) * sizeof(uint32_t), 64);
    uint32_t *ow = (uint32_t *)gra_alloc(((size_t)ototal + 4) * sizeof(uint32_t), 64);

    if (nth > 1 && N >= 256) {
        OriCtx *ctxs = (OriCtx *)gra_alloc((size_t)nth * sizeof(OriCtx), 64);
        for (int32_t t = 0; t < nth; ++t) {
            ctxs[t].tg = tg; ctxs[t].rank = rank; ctxs[t].ooff = ooff;
            ctxs[t].oto = oto; ctxs[t].ow = ow;
            ctxs[t].s0 = (int32_t)((int64_t)N * t / nth);
            ctxs[t].s1 = (int32_t)((int64_t)N * (t + 1) / nth);
        }
        slab_dispatch((SlabItemFn)ori_worker, ctxs, nth, sizeof(OriCtx));
        free(ctxs);
    } else {
        OriCtx octx;
        octx.tg = tg; octx.rank = rank; octx.ooff = ooff;
        octx.oto = oto; octx.ow = ow; octx.s0 = 0; octx.s1 = N;
        ori_worker(&octx, 0);
    }
    tg->ooff = ooff; tg->oto = oto; tg->ow = ow;
}

static void free_trigraph(TriGraph *tg) {
    free(tg->off); free(tg->to); free(tg->w); free(tg->deg);
    free(tg->rank);
    free(tg->ooff); free(tg->oto); free(tg->ow);
    memset(tg, 0, sizeof(*tg));
}

/* ============================================================================
 *  Parallel helper
 * ========================================================================== */

/* ============================================================================
 *  Triangle enumeration: oriented degeneracy graph; each node's forward list
 *  is sorted by rank. Enumerate triangles from lowest-rank vertex u:
 *   for each v in N+(u): intersect N+(u) (after v) with N+(v) using sorting.
 *  We use mark array for speed.
 * ========================================================================== */

typedef struct {
    const TriGraph *tg;
    const int32_t *start;
    _Atomic uint64_t cnt;
    _Atomic uint64_t wsum;
} TriCtx;

static void tri_worker(void *vctx, int32_t tid) {
    TriCtx *ctx = (TriCtx *)vctx;
    const TriGraph *tg = ctx->tg;
    int32_t N = tg->N;
    int32_t u0 = ctx->start[tid], u1 = ctx->start[tid + 1];

    uint32_t *mark = (uint32_t *)gra_alloc((size_t)N * sizeof(uint32_t), 64);
    uint32_t *stamp = (uint32_t *)gra_zalloc((size_t)N * sizeof(uint32_t), 64);
    uint32_t cur = 0;
    uint64_t tri_cnt = 0, tri_wsum = 0;

    /* oto lists are sorted by rank ascending; we do merge-intersection when the
       v-list is short and stamp-marking otherwise.  Because oto entries are sorted
       by rank and ranks are dense (unique), we can compare rank directly. */
    for (int32_t u = u0; u < u1; ++u) {
        uint32_t us = tg->ooff[u], ue = tg->ooff[u + 1];
        if (us == ue) continue;
        for (uint32_t i = us; i < ue; ++i) {
            uint32_t v = tg->oto[i];
            uint32_t wuv = tg->ow[i];
            uint32_t vs = tg->ooff[v], ve = tg->ooff[v + 1];
            if (vs == ve) continue;
            uint32_t vlen = ve - vs;
            uint32_t ulen = ue - (i + 1);
            if (ulen == 0) break;
            if (vlen * 4 <= ulen) {
                /* stamp the shorter v-list; scan u-list tail */
                cur++;
                if (cur == 0) { memset(stamp, 0, (size_t)N * sizeof(uint32_t)); cur = 1; }
                for (uint32_t j = vs; j < ve; ++j) {
                    uint32_t c = tg->oto[j];
                    stamp[c] = cur;
                    mark[c] = tg->ow[j];
                }
                for (uint32_t k = i + 1; k < ue; ++k) {
                    uint32_t c = tg->oto[k];
                    if (stamp[c] == cur) {
                        tri_cnt++;
                        tri_wsum += (uint64_t)wuv + (uint64_t)tg->ow[k] + (uint64_t)mark[c];
                    }
                }
            } else if (ulen * 4 <= vlen) {
                cur++;
                if (cur == 0) { memset(stamp, 0, (size_t)N * sizeof(uint32_t)); cur = 1; }
                for (uint32_t k = i + 1; k < ue; ++k) {
                    uint32_t c = tg->oto[k];
                    stamp[c] = cur;
                    mark[c] = tg->ow[k];
                }
                for (uint32_t j = vs; j < ve; ++j) {
                    uint32_t c = tg->oto[j];
                    if (stamp[c] == cur) {
                        tri_cnt++;
                        tri_wsum += (uint64_t)wuv + (uint64_t)mark[c] + (uint64_t)tg->ow[j];
                    }
                }
            } else {
                /* two-pointer merge on sorted rank lists */
                const uint32_t *rank = tg->rank;
                uint32_t k = i + 1, j = vs;
                while (k < ue && j < ve) {
                    uint32_t ck = tg->oto[k], cj = tg->oto[j];
                    uint32_t rk = rank[ck], rj = rank[cj];
                    if (rk == rj) {
                        tri_cnt++;
                        tri_wsum += (uint64_t)wuv + (uint64_t)tg->ow[k] + (uint64_t)tg->ow[j];
                        k++; j++;
                    } else if (rk < rj) k++;
                    else j++;
                }
            }
        }
    }
    free(mark); free(stamp);
    if (tri_cnt) {
        atomic_fetch_add(&ctx->cnt, tri_cnt);
        atomic_fetch_add(&ctx->wsum, tri_wsum);
    }
}

static void compute_triangles(const TriGraph *tg, int32_t nthreads,
                              GraphAnalyticsResult *out) {
    out->triangle_count = 0;
    out->triangle_weight_sum = 0;
    if (tg->N < 3 || !tg->ooff) return;
    TriCtx ctx;
    ctx.tg = tg;
    atomic_init(&ctx.cnt, 0);
    atomic_init(&ctx.wsum, 0);
    int32_t *start = (int32_t *)gra_alloc((size_t)(nthreads + 1) * sizeof(int32_t), 64);
    for (int32_t i = 0; i <= nthreads; ++i)
        start[i] = (int32_t)((int64_t)tg->N * i / nthreads);
    ctx.start = start;
    run_parallel(nthreads, tri_worker, &ctx);
    free(start);
    out->triangle_count = atomic_load(&ctx.cnt);
    out->triangle_weight_sum = atomic_load(&ctx.wsum);
}

/* ============================================================================
 *  Directed graph for shortest paths, split by tag
 * ========================================================================== */

typedef struct {
    int32_t N;
    uint32_t *off[NTAGS];   /* off[t] size N+1 */
    uint64_t *e[NTAGS];     /* packed: (to << 32) | weight */
    uint8_t  present_mask;
    uint32_t max_out[NTAGS];
} Digraph;

static inline uint32_t edge_to(uint64_t x) { return (uint32_t)(x >> 32); }
static inline uint32_t edge_w(uint64_t x)  { return (uint32_t)x; }

static void build_digraph(int32_t N, int32_t M, const GraphEdge *edges, Digraph *dg) {
    memset(dg, 0, sizeof(*dg));
    dg->N = N;
    if (N <= 0) return;

    uint32_t *cnt = (uint32_t *)gra_zalloc((size_t)N * NTAGS * sizeof(uint32_t), 64);
    uint8_t mask = 0;
    for (int32_t e = 0; e < M; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->u < 0 || ge->u >= N || ge->v < 0 || ge->v >= N) continue;
        if (ge->u == ge->v) continue;
        uint8_t t = ge->tag; if (t > 7) t = 7;
        cnt[(size_t)ge->u * NTAGS + t]++;
        mask |= (uint8_t)(1u << t);
    }
    dg->present_mask = mask;
    for (int t = 0; t < NTAGS; ++t) {
        dg->off[t] = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        uint32_t tot = 0;
        uint32_t *off = dg->off[t];
        off[0] = 0;
        for (int32_t u = 0; u < N; ++u) {
            tot += cnt[(size_t)u * NTAGS + t];
            off[u + 1] = tot;
        }
        uint32_t md = 0;
        for (int32_t u = 0; u < N; ++u) {
            uint32_t d = off[u + 1] - off[u];
            if (d > md) md = d;
        }
        dg->max_out[t] = md;
        dg->e[t] = (uint64_t *)gra_alloc(((size_t)tot + 4) * sizeof(uint64_t), 64);
    }
    uint32_t *cur = (uint32_t *)gra_alloc((size_t)N * NTAGS * sizeof(uint32_t), 64);
    for (int t = 0; t < NTAGS; ++t)
        for (int32_t u = 0; u < N; ++u)
            cur[(size_t)u * NTAGS + t] = dg->off[t][u];
    for (int32_t e = 0; e < M; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->u < 0 || ge->u >= N || ge->v < 0 || ge->v >= N) continue;
        if (ge->u == ge->v) continue;
        uint8_t t = ge->tag; if (t > 7) t = 7;
        uint32_t p = cur[(size_t)ge->u * NTAGS + t]++;
        dg->e[t][p] = ((uint64_t)(uint32_t)ge->v << 32) | (uint64_t)ge->w;
    }
    free(cur);
    free(cnt);
}

static void free_digraph(Digraph *dg) {
    for (int t = 0; t < NTAGS; ++t) {
        free(dg->off[t]); free(dg->e[t]);
    }
    memset(dg, 0, sizeof(*dg));
}

/* Reverse graph per tag for bidirectional Dijkstra */
typedef struct {
    int32_t N;
    uint32_t *off[NTAGS];
    uint64_t *e[NTAGS];
} RevGraph;

typedef struct {
    const Digraph *dg;
    RevGraph *rg;
    int t0, t1;   /* tag range [t0, t1) */
} RevTask;

static void rev_task_worker(void *vctx, int32_t tid) {
    (void)tid;
    RevTask *rt = (RevTask *)vctx;
    const Digraph *dg = rt->dg;
    RevGraph *rg = rt->rg;
    int32_t N = dg->N;
    for (int t = rt->t0; t < rt->t1; ++t) {
        uint32_t *cnt = (uint32_t *)gra_zalloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        uint32_t tot = dg->off[t][N];
        for (uint32_t i = 0; i < tot; ++i) cnt[edge_to(dg->e[t][i]) + 1]++;
        for (int32_t u = 0; u < N; ++u) cnt[u + 1] += cnt[u];
        uint32_t *off = (uint32_t *)gra_alloc(((size_t)N + 1) * sizeof(uint32_t), 64);
        memcpy(off, cnt, ((size_t)N + 1) * sizeof(uint32_t));
        uint64_t *ee = (uint64_t *)gra_alloc(((size_t)tot + 4) * sizeof(uint64_t), 64);
        uint32_t *cur = (uint32_t *)gra_alloc((size_t)N * sizeof(uint32_t), 64);
        memcpy(cur, off, (size_t)N * sizeof(uint32_t));
        for (int32_t u = 0; u < N; ++u) {
            for (uint32_t i = dg->off[t][u]; i < dg->off[t][u + 1]; ++i) {
                uint64_t ed = dg->e[t][i];
                uint32_t v = edge_to(ed);
                uint32_t p = cur[v]++;
                ee[p] = ((uint64_t)(uint32_t)u << 32) | (ed & 0xFFFFFFFFull);
            }
        }
        free(cur); free(cnt);
        rg->off[t] = off; rg->e[t] = ee;
    }
}

static void build_revgraph(const Digraph *dg, RevGraph *rg) {
    int32_t N = dg->N;
    memset(rg, 0, sizeof(*rg));
    rg->N = N;
    if (N <= 0) return;

    int32_t nth = gra_num_threads();
    if (nth > NTAGS) nth = NTAGS;
    if (nth > 1) {
        RevTask *ctxs = (RevTask *)gra_alloc((size_t)nth * sizeof(RevTask), 64);
        for (int32_t ti = 0; ti < nth; ++ti) {
            ctxs[ti].dg = dg;
            ctxs[ti].rg = rg;
            ctxs[ti].t0 = (int)((int64_t)NTAGS * ti / nth);
            ctxs[ti].t1 = (int)((int64_t)NTAGS * (ti + 1) / nth);
        }
        slab_dispatch((SlabItemFn)rev_task_worker, ctxs, nth, sizeof(RevTask));
        free(ctxs);
    } else {
        RevTask rt; rt.dg = dg; rt.rg = rg; rt.t0 = 0; rt.t1 = NTAGS;
        rev_task_worker(&rt, 0);
    }
}

static void free_revgraph(RevGraph *rg) {
    for (int t = 0; t < NTAGS; ++t) {
        free(rg->off[t]); free(rg->e[t]);
    }
    memset(rg, 0, sizeof(*rg));
}

/* ============================================================================
 *  Dijkstra workspace & routines
 * ========================================================================== */

typedef struct {
    uint64_t *dist;
    uint32_t *epoch;
    uint32_t cur_epoch;
    Heap heap;
} WS;

static void ws_init(WS *ws, int32_t N) {
    ws->dist = (uint64_t *)gra_alloc((size_t)N * sizeof(uint64_t), 64);
    ws->epoch = (uint32_t *)gra_zalloc((size_t)N * sizeof(uint32_t), 64);
    ws->cur_epoch = 0;
    heap_init(&ws->heap, 1024);
}

static void ws_destroy(WS *ws) {
    free(ws->dist); free(ws->epoch); heap_destroy(&ws->heap);
}

static inline uint32_t ws_next_epoch(WS *ws, int32_t N) {
    uint32_t ep = ++ws->cur_epoch;
    if (ep == 0) {
        memset(ws->epoch, 0, (size_t)N * sizeof(uint32_t));
        ep = ++ws->cur_epoch;
    }
    return ep;
}

/* Multi-target single-source: given src, and a set of target queries (each holds output slot),
   fill out[] for each, stop when all targets settled. */
typedef struct {
    uint32_t target;
    int32_t out_idx;
} DstEntry;

static void dijkstra_multi(const Digraph *dg, uint32_t src,
                           const DstEntry *entries, int32_t nent,
                           uint8_t forbid, WS *ws, uint64_t *out) {
    uint8_t mask = dg->present_mask & (uint8_t)(~forbid);
    int32_t N = dg->N;

    /* trivial: mark targets for quick lookup via small inbox */
    int32_t *tmap = (int32_t *)gra_alloc((size_t)nent * sizeof(int32_t), 64); (void)tmap;
    free(tmap);

    if (mask == 0) {
        for (int32_t i = 0; i < nent; ++i)
            out[entries[i].out_idx] = (entries[i].target == src) ? 0 : INF64;
        return;
    }

    /* Build target lookup: since nent small, we scan when popped. But scanning per pop
       is O(N*nent). Better: use a hash/epoch array mapping node->entry index.  Allocate
       node-indexed array once? For simplicity use a small open-addressed table. */

    /* Use flat array of target-node -> entry index with int32, reset via epoch. Costs N ints. */
    /* We'll maintain a local array sized nent and mark when settled; use a small linear scan
       (nent <= ~few dozens typically). */
    int32_t remaining = 0;
    uint8_t *done = (uint8_t *)gra_zalloc((size_t)nent, 64);
    for (int32_t i = 0; i < nent; ++i) {
        if (entries[i].target == src) { out[entries[i].out_idx] = 0; done[i] = 1; }
        else remaining++;
    }
    if (remaining == 0) { free(done); return; }

    uint32_t ep = ws_next_epoch(ws, N);
    uint64_t *dist = ws->dist;
    uint32_t *epoch = ws->epoch;
    Heap *heap = &ws->heap;
    heap->len = 0;
    epoch[src] = ep; dist[src] = 0;
    heap_push(heap, 0, src);

    while (heap->len > 0 && remaining > 0) {
        uint64_t d; uint32_t u;
        heap_pop(heap, &d, &u);
        if (epoch[u] != ep || dist[u] != d) continue;
        /* check if u is an unsettled target */
        for (int32_t i = 0; i < nent; ++i) {
            if (!done[i] && entries[i].target == u) {
                out[entries[i].out_idx] = d;
                done[i] = 1;
                remaining--;
            }
        }
        if (remaining == 0) goto finish;
        for (int t = 0; t < NTAGS; ++t) {
            if (!(mask & (1u << t))) continue;
            uint32_t s = dg->off[t][u], e = dg->off[t][u + 1];
            if (s == e) continue;
            const uint64_t *ed = dg->e[t];
            for (uint32_t i = s; i < e; ++i) {
                uint64_t x = ed[i];
                uint32_t v = edge_to(x);
                uint64_t nd = d + edge_w(x);
                if (epoch[v] != ep || nd < dist[v]) {
                    epoch[v] = ep; dist[v] = nd;
                    heap_push(heap, nd, v);
                }
            }
        }
    }
finish:
    for (int32_t i = 0; i < nent; ++i) {
        if (!done[i]) out[entries[i].out_idx] = INF64;
    }
    free(done);
    (void)mask;
}

/* Bidirectional Dijkstra for single query */
typedef struct {
    uint64_t *fdist, *bdist;
    uint32_t *fepoch, *bepoch;
    uint32_t cur_fep, cur_bep;
    Heap fheap, bheap;
} BiWS;

static void biws_init(BiWS *ws, int32_t N) {
    ws->fdist = (uint64_t *)gra_alloc((size_t)N * sizeof(uint64_t), 64);
    ws->bdist = (uint64_t *)gra_alloc((size_t)N * sizeof(uint64_t), 64);
    ws->fepoch = (uint32_t *)gra_zalloc((size_t)N * sizeof(uint32_t), 64);
    ws->bepoch = (uint32_t *)gra_zalloc((size_t)N * sizeof(uint32_t), 64);
    ws->cur_fep = 0; ws->cur_bep = 0;
    heap_init(&ws->fheap, 1024);
    heap_init(&ws->bheap, 1024);
}

static void biws_destroy(BiWS *ws) {
    free(ws->fdist); free(ws->bdist); free(ws->fepoch); free(ws->bepoch);
    heap_destroy(&ws->fheap); heap_destroy(&ws->bheap);
}

static uint64_t bidir_dijkstra(const Digraph *dg, const RevGraph *rg,
                               uint32_t src, uint32_t dst, uint8_t forbid,
                               BiWS *ws) {
    if (src == dst) return 0;
    uint8_t mask = dg->present_mask & (uint8_t)(~forbid);
    if (mask == 0) return INF64;
    int32_t N = dg->N;

    int tags[NTAGS];
    int ntags = 0;
    for (int t = 0; t < NTAGS; ++t)
        if (mask & (1u << t)) tags[ntags++] = t;

    uint32_t fep = ++ws->cur_fep;
    if (fep == 0) { memset(ws->fepoch, 0, (size_t)N * sizeof(uint32_t)); fep = ++ws->cur_fep; }
    uint32_t bep = ++ws->cur_bep;
    if (bep == 0) { memset(ws->bepoch, 0, (size_t)N * sizeof(uint32_t)); bep = ++ws->cur_bep; }

    Heap *fh = &ws->fheap, *bh = &ws->bheap;
    fh->len = 0; bh->len = 0;

    ws->fepoch[src] = fep; ws->fdist[src] = 0;
    ws->bepoch[dst] = bep; ws->bdist[dst] = 0;
    heap_push(fh, 0, src);
    heap_push(bh, 0, dst);

    uint64_t *fdist = ws->fdist, *bdist = ws->bdist;
    uint32_t *fepoch = ws->fepoch, *bepoch = ws->bepoch;
    uint64_t best = INF64;

    while (fh->len > 0 && bh->len > 0) {
        uint64_t top_f = fh->keys[0];
        uint64_t top_b = bh->keys[0];
        if (top_f + top_b >= best) break;

        if (top_f <= top_b) {
            uint64_t d; uint32_t u;
            heap_pop(fh, &d, &u);
            if (fepoch[u] != fep || fdist[u] != d) continue;
            if (bepoch[u] == bep) {
                uint64_t cand = d + bdist[u];
                if (cand < best) best = cand;
            }
            for (int ti = 0; ti < ntags; ++ti) {
                int t = tags[ti];
                uint32_t s = dg->off[t][u], e = dg->off[t][u + 1];
                if (s == e) continue;
                const uint64_t *ed = dg->e[t];
                for (uint32_t i = s; i < e; ++i) {
                    uint64_t x = ed[i];
                    uint32_t v = edge_to(x);
                    uint64_t nd = d + edge_w(x);
                    int imp = 0;
                    if (fepoch[v] != fep) { fepoch[v] = fep; fdist[v] = nd; imp = 1; }
                    else if (nd < fdist[v]) { fdist[v] = nd; imp = 1; }
                    if (imp) {
                        heap_push(fh, nd, v);
                        if (bepoch[v] == bep) {
                            uint64_t c2 = nd + bdist[v];
                            if (c2 < best) best = c2;
                        }
                    }
                }
            }
        } else {
            uint64_t d; uint32_t u;
            heap_pop(bh, &d, &u);
            if (bepoch[u] != bep || bdist[u] != d) continue;
            if (fepoch[u] == fep) {
                uint64_t cand = d + fdist[u];
                if (cand < best) best = cand;
            }
            for (int ti = 0; ti < ntags; ++ti) {
                int t = tags[ti];
                uint32_t s = rg->off[t][u], e = rg->off[t][u + 1];
                if (s == e) continue;
                const uint64_t *ed = rg->e[t];
                for (uint32_t i = s; i < e; ++i) {
                    uint64_t x = ed[i];
                    uint32_t v = edge_to(x);
                    uint64_t nd = d + edge_w(x);
                    int imp = 0;
                    if (bepoch[v] != bep) { bepoch[v] = bep; bdist[v] = nd; imp = 1; }
                    else if (nd < bdist[v]) { bdist[v] = nd; imp = 1; }
                    if (imp) {
                        heap_push(bh, nd, v);
                        if (fepoch[v] == fep) {
                            uint64_t c2 = nd + fdist[v];
                            if (c2 < best) best = c2;
                        }
                    }
                }
            }
        }
    }
    return best;
}

/* ============================================================================
 *  Query scheduling
 *
 *  Group queries by (forbidden_mask, src).  A group with >=2 queries runs one
 *  single-source Dijkstra that stops when all targets are settled; a singleton
 *  runs bidirectional Dijkstra.  Work items are distributed across threads.
 * ========================================================================== */

typedef struct {
    int32_t qidx;
    uint32_t src, dst;
    uint8_t mask;
} QItem;

typedef struct {
    int32_t *qidx;       /* query indices in this group */
    int32_t n;
    uint32_t src;
    uint8_t mask;
    int kind;            /* 0 = single (bidir), 1 = multi (single-source) */
} WorkItem;

typedef struct {
    const Digraph *dg;
    const RevGraph *rg;
    const PathQuery *queries;
    const WorkItem *items;
    int32_t nitems;
    uint64_t *out_dist;
    int32_t nthreads;
    _Atomic int32_t next;
} QueryCtx;

static void query_worker(void *vctx, int32_t tid) {
    QueryCtx *ctx = (QueryCtx *)vctx;
    int32_t N = ctx->dg->N;
    WS ws;
    ws_init(&ws, N);
    BiWS bws;
    biws_init(&bws, N);
    (void)tid;

    for (;;) {
        int32_t k = atomic_fetch_add(&ctx->next, 1);
        if (k >= ctx->nitems) break;
        const WorkItem *wi = &ctx->items[k];
        if (wi->kind == 0) {
            int32_t qidx = wi->qidx[0];
            const PathQuery *q = &ctx->queries[qidx];
            if ((uint32_t)q->src == (uint32_t)q->dst) {
                ctx->out_dist[qidx] = 0;
            } else {
                ctx->out_dist[qidx] = bidir_dijkstra(ctx->dg, ctx->rg,
                    (uint32_t)q->src, (uint32_t)q->dst, wi->mask, &bws);
            }
        } else {
            DstEntry *ent = (DstEntry *)gra_alloc((size_t)wi->n * sizeof(DstEntry), 64);
            for (int32_t j = 0; j < wi->n; ++j) {
                int32_t qidx = wi->qidx[j];
                ent[j].target = (uint32_t)ctx->queries[qidx].dst;
                ent[j].out_idx = qidx;
            }
            dijkstra_multi(ctx->dg, wi->src, ent, wi->n, wi->mask, &ws, ctx->out_dist);
            free(ent);
        }
    }
    ws_destroy(&ws);
    biws_destroy(&bws);
}

/* ============================================================================
 *  Top-level entry
 * ========================================================================== */

void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
) {
    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q)
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : INF64;
        out_result->triangle_count = 0;
        out_result->triangle_weight_sum = 0;
        return;
    }

    int32_t nthreads = gra_num_threads();

    /* ---- triangles ---- */
    {
        TriGraph tg;
        build_trigraph(num_nodes, num_edges, edges, &tg);
        build_trigraph_degen(&tg);
        compute_triangles(&tg, nthreads, out_result);
        free_trigraph(&tg);
    }

    /* ---- shortest paths ---- */
    if (num_queries <= 0) return;

    Digraph dg;
    build_digraph(num_nodes, num_edges, edges, &dg);
    RevGraph rg;
    build_revgraph(&dg, &rg);

    QItem *qitems = (QItem *)gra_alloc((size_t)num_queries * sizeof(QItem), 64);
    for (int32_t i = 0; i < num_queries; ++i) {
        qitems[i].qidx = i;
        qitems[i].src = (uint32_t)queries[i].src;
        qitems[i].dst = (uint32_t)queries[i].dst;
        qitems[i].mask = queries[i].forbidden_mask;
    }
    /* insertion sort by (mask, src, qidx) */
    for (int32_t i = 1; i < num_queries; ++i) {
        QItem key = qitems[i];
        int32_t j = i - 1;
        while (j >= 0) {
            const QItem *a = &qitems[j];
            int cmp;
            if (a->mask != key.mask) cmp = a->mask < key.mask ? -1 : 1;
            else if (a->src != key.src) cmp = a->src < key.src ? -1 : 1;
            else cmp = a->qidx < key.qidx ? -1 : 1;
            if (cmp <= 0) break;
            qitems[j + 1] = *a;
            j--;
        }
        qitems[j + 1] = key;
    }

    /* build work item list: consecutive runs of equal (mask, src) */
    WorkItem *items = (WorkItem *)gra_alloc((size_t)num_queries * sizeof(WorkItem), 64);
    int32_t *idxbuf = (int32_t *)gra_alloc((size_t)num_queries * sizeof(int32_t), 64);
    int32_t nitems = 0;
    int32_t i = 0;
    while (i < num_queries) {
        uint8_t m = qitems[i].mask;
        uint32_t s = qitems[i].src;
        int32_t j = i;
        int32_t cnt = 0;
        while (j < num_queries && qitems[j].mask == m && qitems[j].src == s) {
            idxbuf[j] = qitems[j].qidx;
            cnt++;
            j++;
        }
        /* if group has only self-queries, still handle via kind 0 path */
        items[nitems].qidx = &idxbuf[i];
        items[nitems].n = cnt;
        items[nitems].src = s;
        items[nitems].mask = m;
        items[nitems].kind = (cnt >= 2 && m == 0) ? 1 : ((cnt >= 2) ? 1 : 0);
        /* for nonzero mask with multiple queries, dijkstra_multi handles filtering */
        items[nitems].kind = (cnt >= 2) ? 1 : 0;
        nitems++;
        i = j;
    }

    /* Order work items by "hardness": fewer allowed tags (and nonzero mask) tends
       to explore more, so run those first to reduce the tail. */
    {
        uint8_t pm = dg.present_mask;
        uint32_t *score = (uint32_t *)gra_alloc((size_t)nitems * sizeof(uint32_t), 64);
        for (int32_t t = 0; t < nitems; ++t) {
            uint8_t allowed = (uint8_t)(pm & (uint8_t)(~items[t].mask));
            int cnt = 0;
            for (int b = 0; b < NTAGS; ++b) if (allowed & (1u << b)) cnt++;
            /* fewer allowed tags = harder (explores more of graph before giving up) */
            score[t] = (uint32_t)((NTAGS - cnt) * 8 + (items[t].kind == 0 ? 0 : 1));
        }
        /* stable-ish sort items by score descending; insertion sort (nitems ~ #queries) */
        for (int32_t a = 1; a < nitems; ++a) {
            WorkItem key = items[a];
            uint32_t ks = score[a];
            int32_t b = a - 1;
            while (b >= 0 && score[b] < ks) {
                items[b + 1] = items[b];
                score[b + 1] = score[b];
                b--;
            }
            items[b + 1] = key;
            score[b + 1] = ks;
        }
        free(score);
    }

    QueryCtx qctx;
    qctx.dg = &dg;
    qctx.rg = &rg;
    qctx.queries = queries;
    qctx.items = items;
    qctx.nitems = nitems;
    qctx.out_dist = out_dist;
    qctx.nthreads = nthreads;
    atomic_init(&qctx.next, 0);

    run_parallel(nthreads, query_worker, &qctx);

    free(items);
    free(idxbuf);
    free(qitems);
    free_digraph(&dg);
    free_revgraph(&rg);
}
