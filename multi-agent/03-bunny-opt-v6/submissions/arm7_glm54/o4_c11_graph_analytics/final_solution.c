#include "contract.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/sysctl.h>

typedef struct { uint64_t d; int32_t v; } HItem;
typedef struct { int32_t a; int32_t b; uint32_t w; } SE;

typedef struct { HItem *h; int32_t n, cap; } Heap;

static void hp_push(Heap *H, uint64_t d, int32_t v) {
    if (H->n == H->cap) {
        H->cap = H->cap ? H->cap * 2 : 4096;
        H->h = (HItem *)realloc(H->h, (size_t)H->cap * sizeof(HItem));
        if (!H->h) abort();
    }
    HItem *h = H->h;
    int32_t i = H->n++;
    while (i > 0) {
        int32_t p = (i - 1) >> 2;
        if (h[p].d <= d) break;
        h[i] = h[p];
        i = p;
    }
    h[i].d = d;
    h[i].v = v;
}

static HItem hp_pop(Heap *H) {
    HItem *h = H->h;
    HItem top = h[0];
    int32_t m = --H->n;
    if (m > 0) {
        HItem last = h[m];
        int32_t i = 0;
        for (;;) {
            int32_t cst = (i << 2) + 1;
            if (cst >= m) break;
            int32_t end = cst + 4;
            if (end > m) end = m;
            int32_t best = cst;
            for (int32_t k = cst + 1; k < end; ++k) {
                if (h[k].d < h[best].d) best = k;
            }
            if (h[best].d >= last.d) break;
            h[i] = h[best];
            i = best;
        }
        h[i] = last;
    }
    return top;
}

typedef struct {
    /* 共享只读 */
    int32_t V, ngroups;
    const int32_t *row, *adj_to;
    const uint32_t *adj_w;
    const uint8_t *adj_tb;
    /* 反向 CSR */
    const int32_t *rrow, *radj_from;
    const uint32_t *radj_w;
    const uint8_t *radj_tb;
    const int32_t *fro_ptr, *fro_to;
    const uint32_t *fro_w;
    const int32_t *gq0, *gptr, *gmem;
    const PathQuery *queries;
    uint64_t *out_dist;
    atomic_uint *next_group, *next_u;
    /* 每线程私有 */
    uint64_t *dist_f, *dist_b;
    uint32_t *fstamp, *bstamp;
    uint32_t fe, be;
    int8_t *is_target;
    int32_t *tgt;
    Heap hf, hb;
    uint64_t lcnt, lwsum;
} Ctx;

static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) abort(); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s ? s : 1); if (!p) abort(); return p; }

static uint32_t next_epoch(uint32_t *e, uint32_t *st, int32_t V) {
    uint32_t ne = ++*e;
    if (ne == 0) {
        memset(st, 0, (size_t)V * sizeof(uint32_t));
        ne = 1;
        *e = 1;
    }
    return ne;
}

/* 稳定计数排序辅助：按键 use_a?a:b 排序到 [0..V) 的独占前缀和 */
static void cnt_sort(const SE *in, SE *out, int32_t *cnt, int32_t V, int32_t n, int use_a) {
    memset(cnt, 0, (size_t)(V + 1) * sizeof(int32_t));
    for (int32_t i = 0; i < n; ++i) {
        int32_t k = use_a ? in[i].a : in[i].b;
        cnt[k]++;
    }
    int32_t sum = 0;
    for (int32_t v = 0; v < V; ++v) {
        int32_t c = cnt[v];
        cnt[v] = sum;
        sum += c;
    }
    for (int32_t i = 0; i < n; ++i) {
        int32_t k = use_a ? in[i].a : in[i].b;
        out[cnt[k]++] = in[i];
    }
}

static void run_group(Ctx *c, int32_t g) {
    int32_t V = c->V;
    int32_t q0 = c->gq0[g];
    int32_t src = c->queries[q0].src;
    uint32_t mask = c->queries[q0].forbidden_mask;
    int32_t nt = 0;
    int32_t m0 = c->gptr[g], m1 = c->gptr[g + 1];

    for (int32_t mi = m0; mi < m1; ++mi) {
        int32_t q = c->gmem[mi];
        int32_t dst = c->queries[q].dst;
        if (dst == src) {
            c->out_dist[q] = 0;
        } else if (dst < 0 || dst >= V || src < 0 || src >= V) {
            c->out_dist[q] = UINT64_MAX;
        } else if (!c->is_target[dst]) {
            c->is_target[dst] = 1;
            c->tgt[nt++] = dst;
        }
    }
    if (nt > 0) {
        if (mask == 0xFFu) {
            for (int32_t mi = m0; mi < m1; ++mi) {
                int32_t q = c->gmem[mi];
                int32_t dst = c->queries[q].dst;
                if (dst != src) c->out_dist[q] = UINT64_MAX;
            }
        } else if (src < 0 || src >= V) {
            for (int32_t mi = m0; mi < m1; ++mi) {
                int32_t q = c->gmem[mi];
                int32_t dst = c->queries[q].dst;
                if (dst != src) c->out_dist[q] = UINT64_MAX;
            }
        } else {
            /* 双向 Dijkstra；前向状态在同组多目标间复用 */
            c->fe = next_epoch(&c->fe, c->fstamp, V);
            c->hf.n = 0;
            c->fstamp[src] = c->fe;
            c->dist_f[src] = 0;
            hp_push(&c->hf, 0, src);

            for (int32_t ti = 0; ti < nt; ++ti) {
                int32_t t = c->tgt[ti];
                uint64_t mu = UINT64_MAX;
                c->be = next_epoch(&c->be, c->bstamp, V);
                c->hb.n = 0;
                c->bstamp[t] = c->be;
                c->dist_b[t] = 0;
                hp_push(&c->hb, 0, t);
                if (c->fstamp[t] == c->fe) mu = c->dist_f[t];

                for (;;) {
                    uint64_t tf = c->hf.n ? c->hf.h[0].d : UINT64_MAX;
                    uint64_t tb = c->hb.n ? c->hb.h[0].d : UINT64_MAX;
                    if (tf == UINT64_MAX && tb == UINT64_MAX) break;
                    if (mu != UINT64_MAX && (tf == UINT64_MAX || tb == UINT64_MAX || tf + tb >= mu)) break;
                    if (tf <= tb) {
                        HItem it = hp_pop(&c->hf);
                        int32_t u = it.v;
                        if (c->fstamp[u] != c->fe || it.d != c->dist_f[u]) continue;
                        if (c->bstamp[u] == c->be) {
                            uint64_t m = it.d + c->dist_b[u];
                            if (m < mu) mu = m;
                        }
                        uint64_t du = it.d;
                        for (int32_t e = c->row[u]; e < c->row[u + 1]; ++e) {
                            if (c->adj_tb[e] & mask) continue;
                            int32_t v = c->adj_to[e];
                            uint64_t nd = du + (uint64_t)c->adj_w[e];
                            if (c->bstamp[v] == c->be) {
                                uint64_t m = nd + c->dist_b[v];
                                if (m < mu) mu = m;
                            }
                            if (c->fstamp[v] != c->fe || nd < c->dist_f[v]) {
                                c->fstamp[v] = c->fe;
                                c->dist_f[v] = nd;
                                hp_push(&c->hf, nd, v);
                            }
                        }
                    } else {
                        HItem it = hp_pop(&c->hb);
                        int32_t u = it.v;
                        if (c->bstamp[u] != c->be || it.d != c->dist_b[u]) continue;
                        if (c->fstamp[u] == c->fe) {
                            uint64_t m = it.d + c->dist_f[u];
                            if (m < mu) mu = m;
                        }
                        uint64_t du = it.d;
                        for (int32_t e = c->rrow[u]; e < c->rrow[u + 1]; ++e) {
                            if (c->radj_tb[e] & mask) continue;
                            int32_t p = c->radj_from[e];
                            uint64_t nd = du + (uint64_t)c->radj_w[e];
                            if (c->fstamp[p] == c->fe) {
                                uint64_t m = nd + c->dist_f[p];
                                if (m < mu) mu = m;
                            }
                            if (c->bstamp[p] != c->be || nd < c->dist_b[p]) {
                                c->bstamp[p] = c->be;
                                c->dist_b[p] = nd;
                                hp_push(&c->hb, nd, p);
                            }
                        }
                    }
                }

                for (int32_t mi = m0; mi < m1; ++mi) {
                    int32_t q = c->gmem[mi];
                    if (c->queries[q].dst == t) c->out_dist[q] = mu;
                }
            }
        }
        for (int32_t i = 0; i < nt; ++i) c->is_target[c->tgt[i]] = 0;
    }
}

static void run_tri(Ctx *c, int32_t u0, int32_t u1) {
    const int32_t *fro_ptr = c->fro_ptr;
    const int32_t *fro_to = c->fro_to;
    const uint32_t *fro_w = c->fro_w;
    uint64_t lcnt = c->lcnt, lwsum = c->lwsum;
    for (int32_t u = u0; u < u1; ++u) {
        int32_t uend = fro_ptr[u + 1];
        for (int32_t i = fro_ptr[u]; i < uend; ++i) {
            int32_t v = fro_to[i];
            uint64_t wuv = fro_w[i];
            int32_t ii = i + 1, jj = fro_ptr[v], i1 = uend, j1 = fro_ptr[v + 1];
            while (ii < i1 && jj < j1) {
                int32_t x = fro_to[ii], y = fro_to[jj];
                if (x == y) {
                    lcnt++;
                    lwsum += wuv + (uint64_t)fro_w[ii] + (uint64_t)fro_w[jj];
                    ii++;
                    jj++;
                } else if (x < y) {
                    ii++;
                } else {
                    jj++;
                }
            }
        }
    }
    c->lcnt = lcnt;
    c->lwsum = lwsum;
}

static void *worker(void *arg) {
    Ctx *c = (Ctx *)arg;
    /* 阶段 A：查询分组 */
    for (;;) {
        unsigned g = atomic_fetch_add(c->next_group, 1u);
        if (g >= (unsigned)c->ngroups) break;
        run_group(c, (int32_t)g);
    }
    /* 阶段 B：三角形统计，每次取 16 个秩 */
    for (;;) {
        unsigned u = atomic_fetch_add(c->next_u, 16u);
        if (u >= (unsigned)c->V) break;
        int32_t u1 = (int32_t)u + 16;
        if (u1 > c->V) u1 = c->V;
        run_tri(c, (int32_t)u, u1);
    }
    return NULL;
}

static int detect_threads(int32_t E, int32_t Q) {
    if (E < 20000 && Q < 8) return 1;
    int ncpu = 0;
    size_t len = sizeof(ncpu);
    if (sysctlbyname("hw.activecpu", &ncpu, &len, NULL, 0) != 0 || ncpu < 1) ncpu = 1;
    if (ncpu > 16) ncpu = 16;
    return ncpu;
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
    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        out_result->triangle_count = 0;
        out_result->triangle_weight_sum = 0;
        return;
    }
    if (num_edges < 0) num_edges = 0;
    if (num_queries < 0) num_queries = 0;

    const int32_t V = num_nodes;
    const int32_t E = num_edges;
    const int32_t Q = num_queries;

    /* ---------- 1. Dijkstra CSR (正向) ---------- */
    int32_t *row = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    int32_t *cnt = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    if (E > 0 && edges) {
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u;
            if (u >= 0 && u < V) cnt[u]++;
        }
    }
    row[0] = 0;
    for (int32_t i = 0; i < V; ++i) row[i + 1] = row[i] + cnt[i];
    int32_t total_adj = row[V];
    int32_t *adj_to = (int32_t *)xmalloc((size_t)(total_adj ? total_adj : 1) * sizeof(int32_t));
    uint32_t *adj_w = (uint32_t *)xmalloc((size_t)(total_adj ? total_adj : 1) * sizeof(uint32_t));
    uint8_t *adj_tb = (uint8_t *)xmalloc((size_t)(total_adj ? total_adj : 1) * sizeof(uint8_t));
    if (total_adj > 0) {
        memcpy(cnt, row, (size_t)V * sizeof(int32_t));
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u;
            if (u < 0 || u >= V) continue;
            int32_t v = edges[e].v;
            if (v < 0 || v >= V) continue;
            int32_t p = cnt[u]++;
            adj_to[p] = v;
            adj_w[p] = edges[e].w;
            adj_tb[p] = (uint8_t)(1u << (edges[e].tag & 7u));
        }
    }

    /* ---------- 1b. 反向 CSR（用于双向 Dijkstra 后向搜索） ---------- */
    int32_t *rrow = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    memset(cnt, 0, (size_t)(V + 1) * sizeof(int32_t));
    if (E > 0 && edges) {
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u;
            int32_t v = edges[e].v;
            if (u >= 0 && u < V && v >= 0 && v < V) cnt[v]++;
        }
    }
    rrow[0] = 0;
    for (int32_t i = 0; i < V; ++i) rrow[i + 1] = rrow[i] + cnt[i];
    int32_t *radj_from = (int32_t *)xmalloc((size_t)(total_adj ? total_adj : 1) * sizeof(int32_t));
    uint32_t *radj_w = (uint32_t *)xmalloc((size_t)(total_adj ? total_adj : 1) * sizeof(uint32_t));
    uint8_t *radj_tb = (uint8_t *)xmalloc((size_t)(total_adj ? total_adj : 1) * sizeof(uint8_t));
    if (total_adj > 0) {
        memcpy(cnt, rrow, (size_t)V * sizeof(int32_t));
        for (int32_t e = 0; e < E; ++e) {
            int32_t u = edges[e].u;
            int32_t v = edges[e].v;
            if (u < 0 || u >= V || v < 0 || v >= V) continue;
            int32_t p = cnt[v]++;
            radj_from[p] = u;
            radj_w[p] = edges[e].w;
            radj_tb[p] = (uint8_t)(1u << (edges[e].tag & 7u));
        }
    }

    /* ---------- 2. 三角形：简单无向边去重 ---------- */
    SE *se = NULL, *tmp = NULL;
    int32_t A = 0;
    if (E > 0 && edges) {
        se = (SE *)xmalloc((size_t)E * sizeof(SE));
        tmp = (SE *)xmalloc((size_t)E * sizeof(SE));
        for (int32_t e = 0; e < E; ++e) {
            const GraphEdge *ge = &edges[e];
            if (ge->tag == 7) continue;
            if (ge->u == ge->v) continue;
            if (ge->u < 0 || ge->u >= V || ge->v < 0 || ge->v >= V) continue;
            int32_t a = ge->u < ge->v ? ge->u : ge->v;
            int32_t b = ge->u < ge->v ? ge->v : ge->u;
            se[A].a = a;
            se[A].b = b;
            se[A].w = ge->w;
            A++;
        }
    }
    int32_t M = 0;
    if (A > 0) {
        int32_t *sortcnt = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
        cnt_sort(se, tmp, sortcnt, V, A, 0);
        cnt_sort(tmp, se, sortcnt, V, A, 1);
        free(sortcnt);
        M = 0;
        for (int32_t e = 0; e < A; ++e) {
            if (M > 0 && se[M - 1].a == se[e].a && se[M - 1].b == se[e].b) {
                if (se[e].w < se[M - 1].w) se[M - 1].w = se[e].w;
            } else {
                se[M++] = se[e];
            }
        }
    }

    int32_t *fro_ptr = NULL, *fro_to = NULL;
    uint32_t *fro_w = NULL;
    if (M >= 3 && V >= 3) {
        int32_t *deg = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
        int32_t *rk = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
        int32_t *pc = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
        for (int32_t e = 0; e < M; ++e) {
            deg[se[e].a]++;
            deg[se[e].b]++;
        }
        memset(pc, 0, (size_t)(V + 1) * sizeof(int32_t));
        for (int32_t u = 0; u < V; ++u) pc[deg[u]]++;
        int32_t sum = 0;
        for (int32_t d = 0; d < V; ++d) {
            int32_t c = pc[d];
            pc[d] = sum;
            sum += c;
        }
        for (int32_t u = 0; u < V; ++u) rk[u] = pc[deg[u]]++;
        for (int32_t e = 0; e < M; ++e) {
            int32_t ra = rk[se[e].a], rb = rk[se[e].b];
            if (ra < rb) {
                tmp[e].a = ra;
                tmp[e].b = rb;
            } else {
                tmp[e].a = rb;
                tmp[e].b = ra;
            }
            tmp[e].w = se[e].w;
        }
        cnt_sort(tmp, se, pc, V, M, 0);
        cnt_sort(se, tmp, pc, V, M, 1);
        fro_ptr = (int32_t *)xmalloc(((size_t)V + 1) * sizeof(int32_t));
        fro_to = (int32_t *)xmalloc((size_t)M * sizeof(int32_t));
        fro_w = (uint32_t *)xmalloc((size_t)M * sizeof(uint32_t));
        int32_t e = 0;
        for (int32_t u = 0; u < V; ++u) {
            fro_ptr[u] = e;
            while (e < M && tmp[e].a == u) {
                fro_to[e] = tmp[e].b;
                fro_w[e] = tmp[e].w;
                e++;
            }
        }
        fro_ptr[V] = M;
        free(deg);
        free(rk);
        free(pc);
    } else {
        fro_ptr = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
        fro_to = (int32_t *)xmalloc(sizeof(int32_t));
        fro_w = (uint32_t *)xmalloc(sizeof(uint32_t));
        for (int32_t u = 0; u <= V; ++u) fro_ptr[u] = 0;
    }
    free(se);
    free(tmp);

    /* ---------- 3. 查询分组 ---------- */
    int32_t *qcount = (int32_t *)xcalloc((size_t)(Q > 0 ? Q : 1), sizeof(int32_t));
    int32_t *leader_q = (int32_t *)xmalloc((size_t)(Q > 0 ? Q : 1) * sizeof(int32_t));
    int32_t *qgroup = (int32_t *)xmalloc((size_t)(Q > 0 ? Q : 1) * sizeof(int32_t));
    int32_t ngroups = 0;
    for (int32_t q = 0; q < Q; ++q) {
        int32_t lead = -1;
        for (int32_t p = 0; p < q; ++p) {
            if (queries[p].src == queries[q].src &&
                (uint32_t)queries[p].forbidden_mask == (uint32_t)queries[q].forbidden_mask) {
                lead = p;
                break;
            }
        }
        if (lead < 0) {
            lead = q;
            leader_q[ngroups] = q;
            qgroup[q] = ngroups;
            ngroups++;
        } else {
            qgroup[q] = qgroup[lead];
        }
        qcount[qgroup[q]]++;
    }
    int32_t *gq0 = (int32_t *)xmalloc((size_t)(ngroups > 0 ? ngroups : 1) * sizeof(int32_t));
    int32_t *gptr = (int32_t *)xmalloc((size_t)(ngroups + 1) * sizeof(int32_t));
    int32_t *gmem = (int32_t *)xmalloc((size_t)(Q > 0 ? Q : 1) * sizeof(int32_t));
    int32_t acc = 0;
    for (int32_t g = 0; g < ngroups; ++g) {
        gq0[g] = leader_q[g];
        gptr[g] = acc;
        acc += qcount[g];
    }
    gptr[ngroups] = acc;
    for (int32_t g = 0; g < ngroups; ++g) qcount[g] = 0;
    for (int32_t q = 0; q < Q; ++q) {
        int32_t g = qgroup[q];
        gmem[gptr[g] + qcount[g]++] = q;
    }
    free(leader_q);
    free(qgroup);
    free(qcount);
    free(cnt);

    /* ---------- 4. 线程执行 ---------- */
    int T = detect_threads(E, Q);
    if (T < 1) T = 1;

    Ctx *ctxs = (Ctx *)xcalloc((size_t)T, sizeof(Ctx));
    pthread_t *th = (pthread_t *)xmalloc((size_t)T * sizeof(pthread_t));
    atomic_uint next_group = 0, next_u = 0;
    atomic_init(&next_group, 0u);
    atomic_init(&next_u, 0u);
    for (int t = 0; t < T; ++t) {
        Ctx *c = &ctxs[t];
        c->V = V;
        c->row = row;
        c->adj_to = adj_to;
        c->adj_w = adj_w;
        c->adj_tb = adj_tb;
        c->rrow = rrow;
        c->radj_from = radj_from;
        c->radj_w = radj_w;
        c->radj_tb = radj_tb;
        c->fro_ptr = fro_ptr;
        c->fro_to = fro_to;
        c->fro_w = fro_w;
        c->gq0 = gq0;
        c->gptr = gptr;
        c->gmem = gmem;
        c->ngroups = ngroups;
        c->queries = queries;
        c->out_dist = out_dist;
        c->next_group = &next_group;
        c->next_u = &next_u;
        c->dist_f = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
        c->dist_b = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
        c->fstamp = (uint32_t *)xcalloc((size_t)V, sizeof(uint32_t));
        c->bstamp = (uint32_t *)xcalloc((size_t)V, sizeof(uint32_t));
        c->fe = 0;
        c->be = 0;
        c->is_target = (int8_t *)xcalloc((size_t)V, sizeof(int8_t));
        c->tgt = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
        c->hf.h = NULL;
        c->hf.n = 0;
        c->hf.cap = 0;
        c->hb.h = NULL;
        c->hb.n = 0;
        c->hb.cap = 0;
        c->lcnt = 0;
        c->lwsum = 0;
    }
    for (int t = 1; t < T; ++t) {
        if (pthread_create(&th[t], NULL, worker, &ctxs[t]) != 0) abort();
    }
    worker(&ctxs[0]);
    for (int t = 1; t < T; ++t) pthread_join(th[t], NULL);

    uint64_t tri_cnt = 0, tri_sum = 0;
    for (int t = 0; t < T; ++t) {
        tri_cnt += ctxs[t].lcnt;
        tri_sum += ctxs[t].lwsum;
        free(ctxs[t].dist_f);
        free(ctxs[t].dist_b);
        free(ctxs[t].fstamp);
        free(ctxs[t].bstamp);
        free(ctxs[t].is_target);
        free(ctxs[t].tgt);
        free(ctxs[t].hf.h);
        free(ctxs[t].hb.h);
    }
    out_result->triangle_count = tri_cnt;
    out_result->triangle_weight_sum = tri_sum;

    free(ctxs);
    free(th);
    free(gq0);
    free(gptr);
    free(gmem);
    free(row);
    free(adj_to);
    free(adj_w);
    free(adj_tb);
    free(rrow);
    free(radj_from);
    free(radj_w);
    free(radj_tb);
    free(fro_ptr);
    free(fro_to);
    free(fro_w);
}
