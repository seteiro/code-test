#include "contract.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sched.h>

/* ================= 数据结构 ================= */

typedef struct {
    int32_t src;
    int32_t dst;
    int32_t original_index;
    uint8_t mask;
} QItem;

typedef struct {
    int32_t first, last; /* QItem 半开区间 */
    int32_t src;
    uint8_t mask;
    uint8_t single; /* 组内唯一目标数 == 1 */
} QueryGroup;

/* 每节点一份搜索状态（代际懒初始化，避免每组 O(N) 清零） */
typedef struct {
    uint64_t dist;
    int32_t heap_pos;
    uint32_t generation;
} SearchState;

/* 4-ary decrease-key 堆元素：缓存 key，堆比较不随机访问 dist[] */
typedef struct {
    uint64_t key;
    int32_t node;
} HeapEntry;

/* 标签分块 CSR 弧 */
typedef struct {
    int32_t to;
    uint32_t w;
} Arc;

/* 一个方向的搜索工作区 */
typedef struct {
    SearchState *state;
    uint32_t gen;
    uint32_t *tstamp; /* target_generation */
    uint32_t tgen;
    HeapEntry *heap;
    int32_t hsize;
} DirSearch;

typedef struct {
    DirSearch fwd;
    DirSearch bwd;
} Workspace;

typedef struct {
    int32_t to;
    uint32_t w;
} TriArc;

typedef struct {
    int32_t n;

    /* node-major, tag-minor CSR: 节点 u、标签 t 弧区间 [off[8*u+t], off[8*u+t+1]) */
    int32_t *off;   /* 8*n + 1 */
    Arc *arcs;
    int32_t *roff;  /* 反向 CSR，同布局 */
    Arc *rarcs;     /* rarcs[].to 为原边的 u */

    QItem *items;
    QueryGroup *groups;
    int32_t group_count;
    uint64_t *out_dist;
    _Atomic int next_group;

    /* 三角形阶段 */
    _Atomic int tri_ready;
    _Atomic int tri_next_heavy; /* 重节点（cost 降序，单节点领取）游标 */
    _Atomic int tri_next_light; /* 轻节点（原顺序，成批领取）游标 */
    int32_t *tri_off;
    TriArc *tri_arcs;
    /* 工作量感知调度列表（build_triangle_csr 填充） */
    int32_t *tri_heavy;
    int32_t tri_heavy_n;
    int32_t *tri_light;
    int32_t tri_light_n;
    uint64_t tri_count_partial[32];
    uint64_t tri_wsum_partial[32];
} SharedState;

/* ================= 内存工具 ================= */

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) abort();
    return p;
}

static void *xcalloc(size_t c, size_t s) {
    void *p = calloc(c ? c : 1, s ? s : 1);
    if (!p) abort();
    return p;
}

static int qitem_cmp(const void *a, const void *b) {
    const QItem *x = (const QItem *)a;
    const QItem *y = (const QItem *)b;
    if (x->src != y->src) return x->src < y->src ? -1 : 1;
    if (x->mask != y->mask) return x->mask < y->mask ? -1 : 1;
    if (x->dst != y->dst) return x->dst < y->dst ? -1 : 1;
    if (x->original_index != y->original_index)
        return x->original_index < y->original_index ? -1 : 1;
    return 0;
}

/* ================= 掩码布局表 ================= */

/* 允许标签区间端点列表（相对 8*u 的标签索引） */
typedef struct {
    int32_t cnt;
    int32_t a[4];
    int32_t b[4];
    int32_t total;
} MixLayout;

static MixLayout g_mix_layout[256];
static int g_mix_init_done = 0;

static void init_mix_layouts(void) {
    if (g_mix_init_done) return;
    for (int m = 0; m < 256; ++m) {
        MixLayout *L = &g_mix_layout[m];
        int ns = 0, total = 0;
        int t = 0;
        while (t < 8) {
            if (((1u << t) & (uint32_t)m) == 0) {
                int s = t;
                while (t < 8 && ((1u << t) & (uint32_t)m) == 0) t++;
                L->a[ns] = s;
                L->b[ns] = t;
                ns++;
                total += t - s;
            } else {
                t++;
            }
        }
        L->cnt = ns;
        L->total = total;
    }
    g_mix_init_done = 1;
}

/* ================= 4-ary decrease-key 堆 ================= */

static inline int heap_less(uint64_t ka, int32_t na, uint64_t kb, int32_t nb) {
    if (ka != kb) return ka < kb;
    return na < nb;
}

static inline void hsift_up(HeapEntry *h, SearchState *st, int32_t idx) {
    HeapEntry v = h[idx];
    while (idx > 0) {
        int32_t parent = (idx - 1) >> 2;
        HeapEntry p = h[parent];
        if (!heap_less(v.key, v.node, p.key, p.node)) break;
        h[idx] = p;
        st[p.node].heap_pos = idx;
        idx = parent;
    }
    h[idx] = v;
    st[v.node].heap_pos = idx;
}

static inline void hsift_down(HeapEntry *h, SearchState *st, int32_t idx, int32_t size) {
    HeapEntry v = h[idx];
    for (;;) {
        int32_t first = (idx << 2) + 1;
        if (first >= size) break;
        int32_t best = first;
        uint64_t bk = h[first].key;
        int32_t bn = h[first].node;
        int32_t end = first + 4;
        if (end > size) end = size;
        for (int32_t c = first + 1; c < end; ++c) {
            HeapEntry e = h[c];
            if (heap_less(e.key, e.node, bk, bn)) {
                bk = e.key;
                bn = e.node;
                best = c;
            }
        }
        if (!heap_less(bk, bn, v.key, v.node)) break;
        h[idx] = h[best];
        st[h[best].node].heap_pos = idx;
        idx = best;
    }
    h[idx] = v;
    st[v.node].heap_pos = idx;
}

static inline void heap_insert(DirSearch *d, int32_t node, uint64_t key) {
    int32_t i = d->hsize++;
    d->heap[i].key = key;
    d->heap[i].node = node;
    d->state[node].heap_pos = i;
    hsift_up(d->heap, d->state, i);
}

static inline int32_t heap_pop_min(DirSearch *d) {
    int32_t top = d->heap[0].node;
    d->state[top].heap_pos = -2; /* settled */
    int32_t ns = --d->hsize;
    if (ns > 0) {
        d->heap[0] = d->heap[ns];
        d->state[d->heap[0].node].heap_pos = 0;
        hsift_down(d->heap, d->state, 0, ns);
    }
    return top;
}

/* ================= 代际状态 ================= */

static inline uint32_t next_gen(DirSearch *d, int32_t N) {
    d->gen++;
    if (d->gen == 0) {
        memset(d->state, 0, (size_t)N * sizeof(SearchState));
        d->gen = 1;
    }
    d->hsize = 0; /* 新一次搜索从空堆开始 */
    return d->gen;
}

static inline uint32_t next_tgen(DirSearch *d, int32_t N) {
    d->tgen++;
    if (d->tgen == 0) {
        memset(d->tstamp, 0, (size_t)N * sizeof(uint32_t));
        d->tgen = 1;
    }
    return d->tgen;
}

/* heap_pos 语义：>=0 在堆中；-1 未入堆或已弹出且可再入堆；特殊值 -2 已定型 */
static inline void state_relax(DirSearch *d, int32_t v, uint64_t cand, uint32_t gen) {
    SearchState *s = &d->state[v];
    if (s->generation != gen) {
        s->generation = gen;
        s->dist = cand;
        s->heap_pos = -1;
        heap_insert(d, v, cand);
        return;
    }
    if (cand >= s->dist) return;
    s->dist = cand;
    if (s->heap_pos >= 0) {
        d->heap[s->heap_pos].key = cand;
        hsift_up(d->heap, d->state, s->heap_pos);
    } else if (s->heap_pos == -1) {
        heap_insert(d, v, cand);
    }
    /* heap_pos == -2：已定型，正权下不会更小 */
}

static inline uint64_t state_get(const DirSearch *d, int32_t v, uint32_t gen) {
    const SearchState *s = &d->state[v];
    return (s->generation == gen) ? s->dist : UINT64_MAX;
}

/* ================= 掩码布局访问 ================= */

static inline const MixLayout *mix_of(uint8_t mask) {
    return &g_mix_layout[mask];
}

/* 圈出允许的 [e_begin,e_end) 区间列表（相对 off 基址 8*u） */
static inline int layout_segs(const MixLayout *L, const int32_t *base,
                              int32_t eb[4], int32_t ee[4]) {
    for (int i = 0; i < L->cnt; ++i) {
        eb[i] = base[L->a[i]];
        ee[i] = base[L->b[i]];
    }
    return L->cnt;
}

/* ================= 双向 Dijkstra（单目标） ================= */

static uint64_t bidir_dijkstra(const SharedState *st, Workspace *ws,
                               int32_t src, int32_t dst, uint8_t mask) {
    const int32_t N = st->n;
    const int zero_mask = (mask == 0);

    DirSearch *F = &ws->fwd;
    DirSearch *B = &ws->bwd;
    const uint32_t gf = next_gen(F, N);
    const uint32_t gb = next_gen(B, N);

    state_relax(F, src, 0, gf);
    state_relax(B, dst, 0, gb);

    uint64_t mu = UINT64_MAX;

    for (;;) {
        if (F->hsize == 0 || B->hsize == 0) break;
        uint64_t ft = F->heap[0].key;
        uint64_t bt = B->heap[0].key;
        /* 精确停止：ft + bt >= mu，写成无下溢形式（bt >= mu 时也停） */
        if (mu != UINT64_MAX && (bt >= mu || ft >= mu - bt)) break;

        if (ft <= bt) {
            int32_t u = heap_pop_min(F);
            uint64_t du = F->state[u].dist;
            if (u == dst) return du; /* 目标已定型 */
            const int32_t *base = st->off + ((size_t)u << 3);
            if (zero_mask) {
                int32_t eb = base[0], ee = base[8];
                for (int32_t e = eb; e < ee; ++e) {
                    const Arc *a = &st->arcs[e];
                    int32_t v = a->to;
                    uint64_t cand = du + (uint64_t)a->w;
                    SearchState *sv = &F->state[v];
                    if (sv->generation != gf || cand < sv->dist) state_relax(F, v, cand, gf);
                    if (cand < mu) {
                        uint64_t od = state_get(B, v, gb);
                        if (od != UINT64_MAX && od < mu - cand) mu = cand + od;
                    }
                }
            } else {
                const MixLayout *L = mix_of(mask);
                int32_t eb[4], ee[4];
                int ns = layout_segs(L, base, eb, ee);
                for (int i = 0; i < ns; ++i) {
                    for (int32_t e = eb[i]; e < ee[i]; ++e) {
                        const Arc *a = &st->arcs[e];
                        int32_t v = a->to;
                        uint64_t cand = du + (uint64_t)a->w;
                        SearchState *sv = &F->state[v];
                        if (sv->generation != gf || cand < sv->dist) state_relax(F, v, cand, gf);
                        if (cand < mu) {
                            uint64_t od = state_get(B, v, gb);
                            if (od != UINT64_MAX && od < mu - cand) mu = cand + od;
                        }
                    }
                }
            }
        } else {
            int32_t u = heap_pop_min(B);
            uint64_t du = B->state[u].dist;
            if (u == src) return du; /* 目标已定型 */
            const int32_t *base = st->roff + ((size_t)u << 3);
            if (zero_mask) {
                int32_t eb = base[0], ee = base[8];
                for (int32_t e = eb; e < ee; ++e) {
                    const Arc *a = &st->rarcs[e];
                    int32_t v = a->to;
                    uint64_t cand = du + (uint64_t)a->w;
                    SearchState *sv = &B->state[v];
                    if (sv->generation != gb || cand < sv->dist) state_relax(B, v, cand, gb);
                    if (cand < mu) {
                        uint64_t od = state_get(F, v, gf);
                        if (od != UINT64_MAX && od < mu - cand) mu = cand + od;
                    }
                }
            } else {
                const MixLayout *L = mix_of(mask);
                int32_t eb[4], ee[4];
                int ns = layout_segs(L, base, eb, ee);
                for (int i = 0; i < ns; ++i) {
                    for (int32_t e = eb[i]; e < ee[i]; ++e) {
                        const Arc *a = &st->rarcs[e];
                        int32_t v = a->to;
                        uint64_t cand = du + (uint64_t)a->w;
                        SearchState *sv = &B->state[v];
                        if (sv->generation != gb || cand < sv->dist) state_relax(B, v, cand, gb);
                        if (cand < mu) {
                            uint64_t od = state_get(F, v, gf);
                            if (od != UINT64_MAX && od < mu - cand) mu = cand + od;
                        }
                    }
                }
            }
        }
    }
    return mu;
}

/* ================= 多目标：一次前向搜索 ================= */

static void run_group_forward(const SharedState *st, Workspace *ws, const QueryGroup *g) {
    const int32_t N = st->n;
    const MixLayout *L = mix_of(g->mask);
    const int zero_mask = (g->mask == 0);
    DirSearch *F = &ws->fwd;

    const uint32_t gs = next_gen(F, N);
    const uint32_t tg = next_tgen(F, N);
    int32_t remaining = 0;
    for (int32_t i = g->first; i < g->last; ++i) {
        int32_t d = st->items[i].dst;
        if (F->tstamp[d] != tg) {
            F->tstamp[d] = tg;
            remaining++;
        }
    }

    state_relax(F, g->src, 0, gs);

    while (F->hsize > 0 && remaining > 0) {
        int32_t u = heap_pop_min(F);
        uint64_t du = F->state[u].dist;
        if (F->tstamp[u] == tg) {
            if (--remaining == 0) break;
        }
        if (zero_mask) {
            const int32_t *base = st->off + ((size_t)u << 3);
            int32_t eb = base[0], ee = base[8];
            for (int32_t e = eb; e < ee; ++e) {
                const Arc *a = &st->arcs[e];
                int32_t v = a->to;
                uint64_t cand = du + (uint64_t)a->w;
                SearchState *sv = &F->state[v];
                if (sv->generation == gs && cand >= sv->dist) continue;
                state_relax(F, v, cand, gs);
            }
        } else {
            const int32_t *base = st->off + ((size_t)u << 3);
            int32_t eb[4], ee[4];
            int ns = layout_segs(L, base, eb, ee);
            for (int i = 0; i < ns; ++i) {
                for (int32_t e = eb[i]; e < ee[i]; ++e) {
                    const Arc *a = &st->arcs[e];
                    int32_t v = a->to;
                    uint64_t cand = du + (uint64_t)a->w;
                    SearchState *sv = &F->state[v];
                    if (sv->generation == gs && cand >= sv->dist) continue;
                    state_relax(F, v, cand, gs);
                }
            }
        }
    }

    for (int32_t i = g->first; i < g->last; ++i) {
        const QItem *it = &st->items[i];
        st->out_dist[it->original_index] = state_get(F, it->dst, gs);
    }
}

/* ================= 度数辅助 ================= */

static inline int32_t out_deg_allowed(const SharedState *st, int32_t u, uint8_t mask) {
    const MixLayout *L = mix_of(mask);
    const int32_t *base = st->off + ((size_t)u << 3);
    int32_t s = 0;
    for (int i = 0; i < L->cnt; ++i) s += base[L->b[i]] - base[L->a[i]];
    return s;
}

static inline int32_t in_deg_allowed(const SharedState *st, int32_t u, uint8_t mask) {
    const MixLayout *L = mix_of(mask);
    const int32_t *base = st->roff + ((size_t)u << 3);
    int32_t s = 0;
    for (int i = 0; i < L->cnt; ++i) s += base[L->b[i]] - base[L->a[i]];
    return s;
}

/* ================= 组调度 ================= */

static void run_group(const SharedState *st, Workspace *ws, const QueryGroup *g) {
    if (g->single) {
        const int32_t src = g->src;
        const int32_t dst = st->items[g->first].dst;
        const uint8_t mask = g->mask;
        if (src == dst) {
            for (int32_t i = g->first; i < g->last; ++i)
                st->out_dist[st->items[i].original_index] = 0;
            return;
        }
        if (out_deg_allowed(st, src, mask) == 0 || in_deg_allowed(st, dst, mask) == 0) {
            for (int32_t i = g->first; i < g->last; ++i)
                st->out_dist[st->items[i].original_index] = UINT64_MAX;
            return;
        }
        uint64_t ans = bidir_dijkstra(st, ws, src, dst, mask);
        for (int32_t i = g->first; i < g->last; ++i)
            st->out_dist[st->items[i].original_index] = ans;
        return;
    }
    run_group_forward(st, ws, g);
}

static void run_paths_part(SharedState *st, Workspace *ws) {
    for (;;) {
        int g = atomic_fetch_add_explicit(&st->next_group, 1, memory_order_relaxed);
        if (g >= st->group_count) break;
        run_group(st, ws, &st->groups[g]);
    }
}

/* ================= 三角形 CSR 构建 ================= */

static inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static void build_triangle_csr(SharedState *st, int32_t num_nodes, int32_t num_edges,
                               const GraphEdge *edges) {
    st->tri_off = NULL;
    st->tri_arcs = NULL;

    int64_t active = 0;
    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag == 7 || ge->u == ge->v) continue;
        active++;
    }
    if (num_nodes < 3 || active < 3) {
        st->tri_off = (int32_t *)xcalloc((size_t)num_nodes + 1, sizeof(int32_t));
        st->tri_arcs = NULL;
        st->tri_heavy = NULL; st->tri_heavy_n = 0;
        st->tri_light = NULL; st->tri_light_n = 0;
        return;
    }

    size_t cap = 16;
    while (cap < (size_t)active * 2) cap <<= 1;
    const size_t mask_h = cap - 1;

    uint64_t *keys = (uint64_t *)xmalloc(cap * sizeof(uint64_t));
    memset(keys, 0xFF, cap * sizeof(uint64_t));
    uint32_t *min_w = (uint32_t *)xmalloc(cap * sizeof(uint32_t));
    /* 记录首次写入的槽位，后续只需遍历此处而非整张稀疏哈希表 */
    uint32_t *used = (uint32_t *)xmalloc((size_t)active * sizeof(uint32_t));
    int64_t used_n = 0;

    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag == 7 || ge->u == ge->v) continue;
        int32_t a = ge->u < ge->v ? ge->u : ge->v;
        int32_t b = ge->u < ge->v ? ge->v : ge->u;
        uint64_t key = ((uint64_t)(uint32_t)a << 32) | (uint64_t)(uint32_t)b;
        size_t slot = (size_t)mix64(key) & mask_h;
        for (;;) {
            uint64_t k = keys[slot];
            if (k == UINT64_MAX) {
                keys[slot] = key;
                min_w[slot] = ge->w;
                used[used_n++] = (uint32_t)slot;
                break;
            }
            if (k == key) {
                if (ge->w < min_w[slot]) min_w[slot] = ge->w;
                break;
            }
            slot = (slot + 1) & mask_h;
        }
    }

    /* 压缩唯一边，计算 deg：只遍历实际写入的槽 */
    uint64_t *c_keys = (uint64_t *)xmalloc((size_t)used_n * sizeof(uint64_t));
    uint32_t *c_w = (uint32_t *)xmalloc((size_t)used_n * sizeof(uint32_t));
    int32_t *deg = (int32_t *)xcalloc((size_t)num_nodes, sizeof(int32_t));
    int64_t M = 0;
    for (int64_t u_i = 0; u_i < used_n; ++u_i) {
        uint32_t s = used[u_i];
        uint64_t k = keys[s];
        int32_t a = (int32_t)(uint32_t)(k >> 32);
        int32_t b = (int32_t)(uint32_t)(k & 0xFFFFFFFFu);
        deg[a]++;
        deg[b]++;
        c_keys[M] = k;
        c_w[M] = min_w[s];
        M++;
    }
    free(used);
    free(keys);
    free(min_w);

    if (M < 3) {
        free(deg); free(c_keys); free(c_w);
        st->tri_off = (int32_t *)xcalloc((size_t)num_nodes + 1, sizeof(int32_t));
        st->tri_arcs = NULL;
        st->tri_heavy = NULL; st->tri_heavy_n = 0;
        st->tri_light = NULL; st->tri_light_n = 0;
        return;
    }

    /* counting sort (deg, id) */
    int32_t maxd = 0;
    for (int32_t i = 0; i < num_nodes; ++i)
        if (deg[i] > maxd) maxd = deg[i];
    int32_t *cnt = (int32_t *)xcalloc((size_t)maxd + 2, sizeof(int32_t));
    for (int32_t i = 0; i < num_nodes; ++i) cnt[deg[i] + 1]++;
    for (int32_t i = 1; i <= maxd + 1; ++i) cnt[i] += cnt[i - 1];
    int32_t *order = (int32_t *)xmalloc((size_t)num_nodes * sizeof(int32_t));
    int32_t *rank = (int32_t *)xmalloc((size_t)num_nodes * sizeof(int32_t));
    for (int32_t i = 0; i < num_nodes; ++i) {
        int32_t pos = cnt[deg[i]]++;
        order[pos] = i;
    }
    for (int32_t i = 0; i < num_nodes; ++i) rank[order[i]] = i;
    free(cnt);
    free(order);

    int32_t *out_off = (int32_t *)xcalloc((size_t)num_nodes + 1, sizeof(int32_t));
    for (int64_t i = 0; i < M; ++i) {
        uint64_t k = c_keys[i];
        int32_t a = (int32_t)(uint32_t)(k >> 32);
        int32_t b = (int32_t)(uint32_t)(k & 0xFFFFFFFFu);
        int32_t from = (rank[a] < rank[b]) ? a : b;
        out_off[from + 1]++;
    }
    for (int32_t i = 0; i < num_nodes; ++i) out_off[i + 1] += out_off[i];
    int32_t *cursor = (int32_t *)xmalloc((size_t)num_nodes * sizeof(int32_t));
    memcpy(cursor, out_off, (size_t)num_nodes * sizeof(int32_t));
    TriArc *out = (TriArc *)xmalloc((size_t)M * sizeof(TriArc));
    for (int64_t i = 0; i < M; ++i) {
        uint64_t k = c_keys[i];
        int32_t a = (int32_t)(uint32_t)(k >> 32);
        int32_t b = (int32_t)(uint32_t)(k & 0xFFFFFFFFu);
        int32_t from, to;
        if (rank[a] < rank[b]) { from = a; to = b; }
        else { from = b; to = a; }
        int32_t p = cursor[from]++;
        out[p].to = to;
        out[p].w = c_w[i];
    }
    free(cursor);
    free(rank);
    free(c_keys);
    free(c_w);
    free(deg);

    st->tri_off = out_off;
    st->tri_arcs = out;

    /* 枚举工作量估计：cost[u] = 2*out_degree(u) + sum_{v in N+(u)} out_degree(v)
       （标注一遍 + 扫描 out_degree(v) 弧；2*out_degree 为标注与遍历两遍）。 */
    uint64_t *cost = (uint64_t *)xcalloc((size_t)num_nodes, sizeof(uint64_t));
    uint64_t total_cost = 0;
    for (int32_t u = 0; u < num_nodes; ++u) {
        int32_t ou_b = out_off[u], ou_e = out_off[u + 1];
        uint64_t c = 2ULL * (uint64_t)(ou_e - ou_b);
        for (int32_t p = ou_b; p < ou_e; ++p) {
            int32_t v = out[p].to;
            c += (uint64_t)(out_off[v + 1] - out_off[v]);
        }
        cost[u] = c;
        total_cost += c;
    }

    /* 阈值：平均成本的 1/2（至少 64），高于阈值的节点进入重列表单独排序并按单节点
       动态领取，优先启动大任务；其余节点保持原序成批领取，减少原子开销。 */
    uint64_t thresh = total_cost / (uint64_t)(num_nodes > 0 ? num_nodes : 1);
    if (thresh < 64) thresh = 64;
    int32_t heavy_n = 0;
    for (int32_t u = 0; u < num_nodes; ++u)
        if (cost[u] >= thresh && out_off[u] < out_off[u + 1]) heavy_n++;
    int32_t *heavy = (int32_t *)xmalloc((size_t)(heavy_n > 0 ? heavy_n : 1) * sizeof(int32_t));
    int32_t *light = (int32_t *)xmalloc((size_t)(num_nodes > 0 ? num_nodes : 1) * sizeof(int32_t));
    int32_t hn = 0, ln = 0;
    for (int32_t u = 0; u < num_nodes; ++u) {
        if (cost[u] >= thresh && out_off[u] < out_off[u + 1]) heavy[hn++] = u;
        else light[ln++] = u;
    }
    /* 只对数量少的重列表按 cost 降序做堆排序（避免 qsort 回调开销） */
    if (hn > 1) {
        for (int32_t i = (hn >> 1) - 1; i >= 0; --i) {
            int32_t p = i;
            for (;;) {
                int32_t l = (p << 1) + 1;
                if (l >= hn) break;
                int32_t r = l + 1;
                int32_t b = (r < hn && cost[heavy[r]] > cost[heavy[l]]) ? r : l;
                if (cost[heavy[b]] <= cost[heavy[p]]) break;
                int32_t t = heavy[b]; heavy[b] = heavy[p]; heavy[p] = t;
                p = b;
            }
        }
        for (int32_t end = hn - 1; end > 0; --end) {
            int32_t t = heavy[0]; heavy[0] = heavy[end]; heavy[end] = t;
            int32_t p = 0;
            for (;;) {
                int32_t l = (p << 1) + 1;
                if (l >= end) break;
                int32_t r = l + 1;
                int32_t b = (r < end && cost[heavy[r]] > cost[heavy[l]]) ? r : l;
                if (cost[heavy[b]] <= cost[heavy[p]]) break;
                int32_t t2 = heavy[b]; heavy[b] = heavy[p]; heavy[p] = t2;
                p = b;
            }
        }
    }
    free(cost);
    st->tri_heavy = heavy;
    st->tri_heavy_n = hn;
    st->tri_light = light;
    st->tri_light_n = ln;
}

/* ================= 三角形枚举 ================= */

typedef struct {
    uint32_t stamp;
    uint32_t w;
} TriMark;

typedef struct {
    TriMark *marks;
    uint64_t count;
    uint64_t wsum;
    uint32_t stamp;
    int32_t slot;
} TriLocal;

/* 枚举最低 rank 节点 u 自己的三角形：先标准邻接点，再扫每个邻点的出弧复查 */
static inline void tri_enum_one(const int32_t *off, const TriArc *arcs,
                                TriLocal *tl, int32_t u) {
    int32_t ou_b = off[u], ou_e = off[u + 1];
    if (ou_b == ou_e) return;
    uint32_t stamp = ++tl->stamp;
    TriMark *marks = tl->marks;
    for (int32_t p = ou_b; p < ou_e; ++p) {
        int32_t x = arcs[p].to;
        marks[x].stamp = stamp;
        marks[x].w = arcs[p].w;
    }
    uint64_t lc = 0, lw = 0;
    for (int32_t p = ou_b; p < ou_e; ++p) {
        int32_t v = arcs[p].to;
        uint32_t w_uv = arcs[p].w;
        int32_t ov_b = off[v], ov_e = off[v + 1];
        for (int32_t q = ov_b; q < ov_e; ++q) {
            int32_t x = arcs[q].to;
            if (marks[x].stamp == stamp) {
                lc++;
                lw += (uint64_t)w_uv + (uint64_t)arcs[q].w + (uint64_t)marks[x].w;
            }
        }
    }
    tl->count += lc;
    tl->wsum += lw;
}

static void tri_enum_loop(SharedState *st, TriLocal *tl) {
    const int32_t *off = st->tri_off;
    const TriArc *arcs = st->tri_arcs;
    if (!off) return;

    /* 重节点：单节点动态领取，按 cost 降序优先启动大任务 */
    const int32_t hn = st->tri_heavy_n;
    const int32_t *heavy = st->tri_heavy;
    if (hn > 0 && heavy) {
        for (;;) {
            int32_t idx = atomic_fetch_add_explicit(&st->tri_next_heavy, 1,
                                                    memory_order_relaxed);
            if (idx >= hn) break;
            tri_enum_one(off, arcs, tl, heavy[idx]);
        }
    }

    /* 轻节点：保留原顺序，成批领取减少原子操作 */
    const int32_t ln = st->tri_light_n;
    const int32_t *light = st->tri_light;
    if (ln > 0 && light) {
        const int32_t BLK = 16;
        for (;;) {
            int32_t base = atomic_fetch_add_explicit(&st->tri_next_light, BLK,
                                                     memory_order_relaxed);
            if (base >= ln) break;
            int32_t end = base + BLK;
            if (end > ln) end = ln;
            for (int32_t i = base; i < end; ++i)
                tri_enum_one(off, arcs, tl, light[i]);
        }
    }
    st->tri_count_partial[tl->slot] = tl->count;
    st->tri_wsum_partial[tl->slot] = tl->wsum;
}

static void tri_worker(SharedState *st, int slot) {
    TriLocal tl;
    tl.marks = (TriMark *)xmalloc((size_t)(st->n > 0 ? st->n : 1) * sizeof(TriMark));
    memset(tl.marks, 0, (size_t)(st->n > 0 ? st->n : 1) * sizeof(TriMark));
    tl.count = 0;
    tl.wsum = 0;
    tl.stamp = 0;
    tl.slot = slot;
    tri_enum_loop(st, &tl);
    free(tl.marks);
}

/* ================= 工作区 ================= */

static void dir_init(DirSearch *d, int32_t N) {
    d->state = (SearchState *)xcalloc((size_t)N, sizeof(SearchState));
    d->gen = 0;
    d->tstamp = (uint32_t *)xcalloc((size_t)N, sizeof(uint32_t));
    d->tgen = 0;
    d->heap = (HeapEntry *)xmalloc((size_t)N * sizeof(HeapEntry));
    d->hsize = 0;
}

static void dir_free(DirSearch *d) {
    free(d->state);
    free(d->tstamp);
    free(d->heap);
}

static void ws_init(Workspace *ws, int32_t N) {
    dir_init(&ws->fwd, N);
    dir_init(&ws->bwd, N);
}

static void ws_free(Workspace *ws) {
    dir_free(&ws->fwd);
    dir_free(&ws->bwd);
}

/* ================= 线程入口 ================= */

typedef struct {
    SharedState *st;
    Workspace ws;
    int slot;
    uint64_t count;
    uint64_t wsum;
} ThreadArg;

/* 路径 worker：自建工作区（并发分配）-> 消费路径组 -> 等待 tri_ready -> 帮助枚举 */
static void *worker_entry(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    SharedState *st = ta->st;

    ws_init(&ta->ws, st->n);
    run_paths_part(st, &ta->ws);
    ws_free(&ta->ws);

    while (!atomic_load_explicit(&st->tri_ready, memory_order_acquire)) {
        sched_yield();
    }
    TriLocal tl;
    tl.marks = (TriMark *)xmalloc((size_t)(st->n > 0 ? st->n : 1) * sizeof(TriMark));
    memset(tl.marks, 0, (size_t)(st->n > 0 ? st->n : 1) * sizeof(TriMark));
    tl.count = 0;
    tl.wsum = 0;
    tl.stamp = 0;
    tl.slot = ta->slot;
    tri_enum_loop(st, &tl);
    ta->count = tl.count;
    ta->wsum = tl.wsum;
    free(tl.marks);
    return NULL;
}

/* 纯路径 worker（不参与三角形） */
static void *path_only_entry(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    ws_init(&ta->ws, ta->st->n);
    run_paths_part(ta->st, &ta->ws);
    ws_free(&ta->ws);
    return NULL;
}

/* 纯三角形 worker */
static void *tri_only_entry(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    tri_worker(ta->st, ta->slot);
    return NULL;
}

/* 三角形 CSR 构建线程（与路径并行）；发布 tri_ready 后参与枚举 */
typedef struct {
    SharedState *st;
    int32_t num_nodes;
    int32_t num_edges;
    const GraphEdge *edges;
    int slot;        /* 发布后枚举使用；<0 表示不参与枚举 */
    uint64_t count;
    uint64_t wsum;
} TriBuildArg;

static void *tri_build_entry(void *arg) {
    TriBuildArg *tb = (TriBuildArg *)arg;
    SharedState *st = tb->st;
    build_triangle_csr(st, tb->num_nodes, tb->num_edges, tb->edges);
    atomic_store_explicit(&st->tri_next_heavy, 0, memory_order_relaxed);
    atomic_store_explicit(&st->tri_next_light, 0, memory_order_relaxed);
    atomic_store_explicit(&st->tri_ready, 1, memory_order_release);
    if (tb->slot >= 0) {
        TriLocal tl;
        tl.marks = (TriMark *)xmalloc((size_t)(st->n > 0 ? st->n : 1) * sizeof(TriMark));
        memset(tl.marks, 0, (size_t)(st->n > 0 ? st->n : 1) * sizeof(TriMark));
        tl.count = 0;
        tl.wsum = 0;
        tl.stamp = 0;
        tl.slot = tb->slot;
        tri_enum_loop(st, &tl);
        tb->count = tl.count;
        tb->wsum = tl.wsum;
        free(tl.marks);
    }
    return NULL;
}

/* ================= 主入口 ================= */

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
        for (int32_t q = 0; q < num_queries; ++q)
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        return;
    }

    init_mix_layouts();

    /* 1. node-major × tag-minor 正反向 CSR */
    int32_t *off = (int32_t *)xcalloc((size_t)8 * (size_t)num_nodes + 1, sizeof(int32_t));
    int32_t *roff = (int32_t *)xcalloc((size_t)8 * (size_t)num_nodes + 1, sizeof(int32_t));

    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->u == ge->v) continue;
        off[8 * ge->u + (int32_t)ge->tag + 1]++;
        roff[8 * ge->v + (int32_t)ge->tag + 1]++;
    }
    int64_t total_slots = (int64_t)8 * num_nodes;
    for (int64_t i = 0; i < total_slots; ++i) {
        off[i + 1] += off[i];
        roff[i + 1] += roff[i];
    }
    int32_t P = off[total_slots];
    Arc *arcs = (Arc *)xmalloc((size_t)(P > 0 ? P : 1) * sizeof(Arc));
    Arc *rarcs = (Arc *)xmalloc((size_t)(P > 0 ? P : 1) * sizeof(Arc));
    int32_t *cur = (int32_t *)xmalloc((size_t)total_slots * sizeof(int32_t));
    int32_t *rcur = (int32_t *)xmalloc((size_t)total_slots * sizeof(int32_t));
    memcpy(cur, off, (size_t)total_slots * sizeof(int32_t));
    memcpy(rcur, roff, (size_t)total_slots * sizeof(int32_t));
    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->u == ge->v) continue;
        int32_t p = cur[8 * ge->u + (int32_t)ge->tag]++;
        arcs[p].to = ge->v;
        arcs[p].w = ge->w;
        int32_t op = rcur[8 * ge->v + (int32_t)ge->tag]++;
        rarcs[op].to = ge->u;
        rarcs[op].w = ge->w;
    }
    free(cur);
    free(rcur);

    /* 2. 查询预处理 */
    for (int32_t q = 0; q < num_queries; ++q)
        if (queries[q].src == queries[q].dst) out_dist[q] = 0;

    QItem *items = (QItem *)xmalloc((size_t)(num_queries > 0 ? num_queries : 1) * sizeof(QItem));
    int32_t item_count = 0;
    for (int32_t q = 0; q < num_queries; ++q) {
        const PathQuery *pq = &queries[q];
        if (pq->src == pq->dst) continue;
        if (pq->forbidden_mask == 0xFF || P == 0) {
            out_dist[q] = UINT64_MAX;
            continue;
        }
        items[item_count].src = pq->src;
        items[item_count].dst = pq->dst;
        items[item_count].original_index = q;
        items[item_count].mask = pq->forbidden_mask;
        item_count++;
    }

    SharedState st;
    st.n = num_nodes;
    st.off = off;
    st.arcs = arcs;
    st.roff = roff;
    st.rarcs = rarcs;
    st.items = items;
    st.groups = NULL;
    st.group_count = 0;
    st.out_dist = out_dist;
    atomic_init(&st.next_group, 0);
    atomic_init(&st.tri_ready, 0);
    atomic_init(&st.tri_next_heavy, 0);
    atomic_init(&st.tri_next_light, 0);
    st.tri_off = NULL;
    st.tri_arcs = NULL;
    st.tri_heavy = NULL;
    st.tri_heavy_n = 0;
    st.tri_light = NULL;
    st.tri_light_n = 0;
    for (int i = 0; i < 32; ++i) { st.tri_count_partial[i] = 0; st.tri_wsum_partial[i] = 0; }

    /* 线程规划（提前量：需在 CSR 构好前启动 builder 时还不能依赖 group_count，
       先用保守条件判断是否启动 builder，分组完成后再定最终编排）。 */
    long hw = sysconf(_SC_NPROCESSORS_ONLN);
    if (hw < 1) hw = 1;
    int max_threads = (int)(hw < 12 ? hw : 12);

    int use_parallel_tri = (num_nodes >= 2048 && num_edges >= 8192);
    const char *env_ov = getenv("SOL_NO_OVERLAP");
    int no_overlap = (env_ov && env_ov[0] == '1');
    int overlap_capable = use_parallel_tri && !no_overlap &&
                          num_nodes >= 512 && P >= 4096 && num_queries > 1;

    /* 若可重叠：SharedState 就绪后立即启动 builder，使三角形哈希去重
       与主线程的查询分组、工作区初始化及路径搜索真正重叠。 */
    TriBuildArg tb;
    pthread_t btid;
    int builder_spawned = 0;
    if (overlap_capable) {
        tb.st = &st;
        tb.num_nodes = num_nodes;
        tb.num_edges = num_edges;
        tb.edges = edges;
        tb.slot = -1; /* 占位；若走重叠分支再写入真实槽位 */
        tb.count = 0;
        tb.wsum = 0;
        builder_spawned = (pthread_create(&btid, NULL, tri_build_entry, &tb) == 0);
    }

    /* 3. 分组 */
    QueryGroup *groups = NULL;
    int32_t group_count = 0;
    if (item_count > 0) {
        qsort(items, (size_t)item_count, sizeof(QItem), qitem_cmp);
        groups = (QueryGroup *)xmalloc((size_t)item_count * sizeof(QueryGroup));
        int32_t i = 0;
        while (i < item_count) {
            int32_t j = i + 1;
            while (j < item_count && items[j].src == items[i].src && items[j].mask == items[i].mask) j++;
            groups[group_count].first = i;
            groups[group_count].last = j;
            groups[group_count].src = items[i].src;
            groups[group_count].mask = items[i].mask;
            uint8_t single = 1;
            int32_t fd = items[i].dst;
            for (int32_t k = i + 1; k < j; ++k) {
                if (items[k].dst != fd) { single = 0; break; }
            }
            groups[group_count].single = single;
            group_count++;
            i = j;
        }
    }
    st.groups = groups;
    st.group_count = group_count;

    /* 4. 线程规划（基于真实 group_count） */
    int use_parallel_paths = (num_nodes >= 512 && P >= 4096 && group_count > 1);
    int path_threads = 1;
    if (use_parallel_paths) {
        path_threads = group_count < max_threads ? group_count : max_threads;
        if (path_threads < 1) path_threads = 1;
    }
    int do_overlap = builder_spawned && use_parallel_paths;

    uint64_t total_tri_count = 0, total_tri_wsum = 0;

    if (do_overlap) {
        /* 统一为总共 max_threads 个线程：
           slot 0 = 主线程；slot 1..worker_n = 路径 worker；slot worker_n+1 = builder。
           builder 发布后参与枚举，worker 完成路径后也参与枚举。 */
        int worker_n = path_threads - 1;
        if (worker_n < 1) worker_n = 1;
        if (worker_n + 1 > max_threads) worker_n = max_threads - 1;
        int builder_slot = worker_n + 1;
        if (builder_slot > 31) builder_slot = 31;
        tb.slot = builder_slot;

        ThreadArg *args = (ThreadArg *)xmalloc((size_t)worker_n * sizeof(ThreadArg));
        pthread_t *tids = (pthread_t *)xmalloc((size_t)worker_n * sizeof(pthread_t));
        int *spawned = (int *)xcalloc((size_t)worker_n, sizeof(int));
        for (int t = 0; t < worker_n; ++t) {
            args[t].st = &st;
            args[t].slot = t + 1;
            args[t].count = 0;
            args[t].wsum = 0;
            args[t].ws.fwd.state = NULL;
            args[t].ws.bwd.state = NULL;
        }

        for (int t = 0; t < worker_n; ++t) {
            if (pthread_create(&tids[t], NULL, worker_entry, &args[t]) == 0)
                spawned[t] = 1;
        }

        {
            Workspace mainws;
            ws_init(&mainws, num_nodes);
            run_paths_part(&st, &mainws);
            ws_free(&mainws);
        }
        /* 等待三角形 CSR 就绪再参与枚举 */
        while (!atomic_load_explicit(&st.tri_ready, memory_order_acquire)) sched_yield();
        tri_worker(&st, 0);

        pthread_join(btid, NULL);
        for (int t = 0; t < worker_n; ++t)
            if (spawned[t]) pthread_join(tids[t], NULL);

        total_tri_count = st.tri_count_partial[0];
        total_tri_wsum = st.tri_wsum_partial[0];
        for (int t = 0; t < worker_n; ++t) {
            if (spawned[t]) {
                total_tri_count += args[t].count;
                total_tri_wsum += args[t].wsum;
            } else {
                /* 线程创建失败：主线程补做该槽位的工作 */
                ws_init(&args[t].ws, num_nodes);
                run_paths_part(&st, &args[t].ws);
                ws_free(&args[t].ws);
                tri_worker(&st, t + 1);
                total_tri_count += st.tri_count_partial[t + 1];
                total_tri_wsum += st.tri_wsum_partial[t + 1];
            }
        }
        /* builder 发布后参与枚举，将其部分和纳入总计 */
        total_tri_count += tb.count;
        total_tri_wsum += tb.wsum;

        out_result->triangle_count = total_tri_count;
        out_result->triangle_weight_sum = total_tri_wsum;

        free(spawned); free(tids); free(args);
    } else {
        /* 若前面已在 overlap_capable 下启动 builder 但此处不重叠，先收割 */
        if (builder_spawned) {
            pthread_join(btid, NULL);
        }
        /* 顺序：先路径 */
        if (group_count > 0) {
            if (path_threads <= 1) {
                Workspace ws;
                ws_init(&ws, num_nodes);
                run_paths_part(&st, &ws);
                ws_free(&ws);
            } else {
                ThreadArg *args = (ThreadArg *)xmalloc((size_t)path_threads * sizeof(ThreadArg));
                pthread_t *tids = (pthread_t *)xmalloc((size_t)path_threads * sizeof(pthread_t));
                int *spawned = (int *)xcalloc((size_t)path_threads, sizeof(int));
                for (int t = 0; t < path_threads; ++t) {
                    args[t].st = &st;
                    args[t].slot = 0;
                    args[t].count = 0;
                    args[t].wsum = 0;
                    ws_init(&args[t].ws, num_nodes);
                }
                for (int t = 1; t < path_threads; ++t)
                    if (pthread_create(&tids[t], NULL, path_only_entry, &args[t]) == 0)
                        spawned[t] = 1;
                run_paths_part(&st, &args[0].ws);
                for (int t = 1; t < path_threads; ++t)
                    if (spawned[t]) pthread_join(tids[t], NULL);
                for (int t = 0; t < path_threads; ++t) ws_free(&args[t].ws);
                free(spawned); free(tids); free(args);
            }
        }

        /* 再三角形 */
        if (!builder_spawned) {
            build_triangle_csr(&st, num_nodes, num_edges, edges);
            atomic_store_explicit(&st.tri_next_heavy, 0, memory_order_relaxed);
            atomic_store_explicit(&st.tri_next_light, 0, memory_order_relaxed);
            atomic_store_explicit(&st.tri_ready, 1, memory_order_release);
        }

        if (use_parallel_tri) {
            int TT = max_threads;
            ThreadArg *args = (ThreadArg *)xmalloc((size_t)TT * sizeof(ThreadArg));
            pthread_t *tids = (pthread_t *)xmalloc((size_t)TT * sizeof(pthread_t));
            int *spawned = (int *)xcalloc((size_t)TT, sizeof(int));
            for (int t = 0; t < TT; ++t) {
                args[t].st = &st;
                args[t].slot = t;
                args[t].count = 0;
                args[t].wsum = 0;
            }
            for (int t = 1; t < TT; ++t)
                if (pthread_create(&tids[t], NULL, tri_only_entry, &args[t]) == 0)
                    spawned[t] = 1;
            tri_worker(&st, 0);
            for (int t = 1; t < TT; ++t)
                if (spawned[t]) pthread_join(tids[t], NULL);
            uint64_t tc = 0, ts = 0;
            for (int t = 0; t < TT; ++t) {
                if (t == 0 || spawned[t]) {
                    tc += st.tri_count_partial[t];
                    ts += st.tri_wsum_partial[t];
                } else {
                    /* 线程创建失败：主线程补做 */
                    tri_worker(&st, t);
                    tc += st.tri_count_partial[t];
                    ts += st.tri_wsum_partial[t];
                }
            }
            out_result->triangle_count = tc;
            out_result->triangle_weight_sum = ts;
            free(spawned); free(tids); free(args);
        } else {
            tri_worker(&st, 0);
            out_result->triangle_count = st.tri_count_partial[0];
            out_result->triangle_weight_sum = st.tri_wsum_partial[0];
        }
    }

    free(st.tri_off);
    free(st.tri_arcs);
    free(st.tri_heavy);
    free(st.tri_light);
    free(groups);
    free(items);
    free(arcs);
    free(rarcs);
    free(off);
    free(roff);
}
