#include "contract.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

/* ------------------------------------------------------------------ */
/* 数据结构                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t to;
    uint32_t w;
    uint8_t tag;
} PEdge; /* 12B, 路径 CSR（正向/反向共用） */

typedef struct {
    int32_t u, v;
    uint32_t w;
    uint8_t tag;
} TEdge; /* 路径去重用（按 u,v,tag,w 排序） */

typedef struct {
    int32_t to;
    uint32_t w;
} MEdge; /* 8B, 按 mask 预过滤/去重后的 CSR 边（无 tag） */

typedef struct {
    int32_t src, dst, qidx;
    uint8_t mask;
} AQ; /* 活跃 query */

typedef struct {
    uint8_t mask;
    int32_t src, lo, hi;
    uint64_t cost; /* LPT 成本估计，仅用于调度 */
} Group; /* AQ 数组上的区间 [lo,hi) */

typedef struct {
    int32_t a, b;
    uint32_t w;
} SEdge; /* 三角形简单边 a<b */

typedef struct {
    int32_t node;
    uint32_t w;
} FEdge; /* 8B, forward 邻接 */

typedef struct {
    int32_t deg, id;
} DegId; /* 度排序用 */

/* 每个 distinct mask 的过滤图（并行预构建） */
typedef struct {
    int32_t *fstart;
    MEdge   *fedges;
    int32_t *rstart;
    MEdge   *redges;
    int32_t nfedges;
    int32_t nredges;
    int32_t *comp;      /* V, 并查集根标签（路径压缩后） */
    uint8_t *outdeg_nz; /* V, 1=该节点有出边 */
    uint8_t *indeg_nz;  /* V, 1=该节点有入边 */
} MaskGraph;

typedef struct { /* Dijkstra 私有 scratch（每线程一份） */
    uint64_t *distF, *distB;   /* V */
    int32_t *posF, *posB;      /* V, -1=不在堆, -2=已settle, >=0=堆下标 */
    int32_t *nodeF, *nodeB;    /* V, 堆节点 id */
    uint64_t *keyF, *keyB;     /* V, 堆键（内联，sift 只读连续内存） */
    int32_t *touchF, *touchB;  /* V, 本轮触碰记录（惰性复位） */
    int32_t ntF, ntB;
    int32_t hsizeF, hsizeB;
    int32_t *want;             /* V, calloc 0；stamp 标记目标点 */
} Scratch;

static void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) {
        abort();
    }
    return p;
}

static void *xcalloc(size_t n, size_t size) {
    if (n == 0 || size == 0) {
        return xmalloc(1);
    }
    void *p = calloc(n, size);
    if (!p) {
        abort();
    }
    return p;
}

/* ------------------------------------------------------------------ */
/* 比较器                                                              */
/* ------------------------------------------------------------------ */

static int cmp_aq(const void *pa, const void *pb) {
    const AQ *a = (const AQ *)pa;
    const AQ *b = (const AQ *)pb;
    if (a->mask != b->mask) return a->mask < b->mask ? -1 : 1;
    if (a->src != b->src) return a->src < b->src ? -1 : 1;
    return 0;
}

static int cmp_degid(const void *pa, const void *pb) {
    const DegId *a = (const DegId *)pa;
    const DegId *b = (const DegId *)pb;
    if (a->deg != b->deg) return a->deg < b->deg ? -1 : 1;
    if (a->id != b->id) return a->id < b->id ? -1 : 1;
    return 0;
}

/* LPT：按成本降序 */
static int cmp_group_cost(const void *pa, const void *pb) {
    const Group *a = (const Group *)pa;
    const Group *b = (const Group *)pb;
    if (a->cost != b->cost) return a->cost < b->cost ? 1 : -1;
    if (a->mask != b->mask) return a->mask < b->mask ? -1 : 1;
    if (a->src != b->src) return a->src < b->src ? -1 : 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 4-ary 索引堆（key 内联，pos/键/节点平行数组）                        */
/* ------------------------------------------------------------------ */

static inline void sift_up(int32_t * restrict node, uint64_t * restrict key,
                           int32_t * restrict pos, int32_t i) {
    int32_t n = node[i];
    uint64_t k = key[i];
    while (i > 0) {
        int32_t p = (i - 1) >> 2;
        if (key[p] <= k) break;
        node[i] = node[p];
        key[i] = key[p];
        pos[node[p]] = i;
        i = p;
    }
    node[i] = n;
    key[i] = k;
    pos[n] = i;
}

static inline void sift_down(int32_t * restrict node, uint64_t * restrict key,
                             int32_t * restrict pos, int32_t i, int32_t hsize) {
    int32_t n = node[i];
    uint64_t k = key[i];
    for (;;) {
        int32_t c = 4 * i + 1;
        if (c >= hsize) break;
        int32_t best = c;
        uint64_t bk = key[c];
        int32_t end = c + 4 < hsize ? c + 4 : hsize;
        for (int32_t j = c + 1; j < end; j++) {
            if (key[j] < bk) {
                bk = key[j];
                best = j;
            }
        }
        if (bk >= k) break;
        node[i] = node[best];
        key[i] = bk;
        pos[node[i]] = i;
        i = best;
    }
    node[i] = n;
    key[i] = k;
    pos[n] = i;
}

/* ------------------------------------------------------------------ */
/* 单目标双向 Dijkstra（group.hi - lo == 1）                            */
/* 在 mask 预过滤 CSR 上运行：无 tag 分支、无平行边。                     */
/* 预预热 mu（src 直达 dst）、nd>=mu 剪枝、pop du>=mu 即止、            */
/* 扩展堆元素更少的一侧。                                               */
/* ------------------------------------------------------------------ */

#define BIDIR_BODY()                                                            \
    int32_t hF = 0, hB = 0;                                                     \
    uint64_t mu = UINT64_MAX;                                                   \
                                                                                \
    /* 预热 mu: 扫描 src 的过滤邻接表，直达 dst 的边给上界 */                     \
    {                                                                           \
        int32_t es = fstart[src], ee = fstart[src + 1];                         \
        for (int32_t ei = es; ei < ee; ei++) {                                  \
            if (fedges[ei].to == dst) {                                         \
                uint64_t c = (uint64_t)fedges[ei].w;                            \
                if (c < mu) mu = c;                                             \
                break;                                                          \
            }                                                                   \
        }                                                                       \
    }                                                                           \
                                                                                \
    s->distF[src] = 0;                                                          \
    s->keyF[0] = 0;                                                             \
    s->nodeF[0] = src;                                                          \
    s->posF[src] = 0;                                                           \
    s->touchF[s->ntF++] = src;                                                  \
    hF = 1;                                                                     \
                                                                                \
    s->distB[dst] = 0;                                                          \
    s->keyB[0] = 0;                                                             \
    s->nodeB[0] = dst;                                                          \
    s->posB[dst] = 0;                                                           \
    s->touchB[s->ntB++] = dst;                                                  \
    hB = 1;                                                                     \
                                                                                \
    while (hF > 0 && hB > 0) {                                                  \
        uint64_t topF = s->keyF[0];                                             \
        uint64_t topB = s->keyB[0];                                             \
        if (mu != UINT64_MAX && topF + topB >= mu) break;                       \
                                                                                \
        if (hF <= hB && topF < mu) {                                            \
            int32_t u = s->nodeF[0];                                            \
            uint64_t du = topF;                                                 \
            hF--;                                                               \
            if (hF > 0) {                                                       \
                int32_t ln = s->nodeF[hF];                                      \
                uint64_t lk = s->keyF[hF];                                      \
                s->nodeF[0] = ln;                                               \
                s->keyF[0] = lk;                                                \
                s->posF[ln] = 0;                                                \
                sift_down(s->nodeF, s->keyF, s->posF, 0, hF);                   \
            }                                                                   \
            s->posF[u] = -2;                                                    \
            if (s->posB[u] == -2) {                                             \
                uint64_t c = du + s->distB[u];                                  \
                if (c < mu) mu = c;                                             \
            }                                                                   \
            int32_t es = fstart[u], ee = fstart[u + 1];                         \
            if (mu == UINT64_MAX || du < mu) {                                  \
                for (int32_t ei = es; ei < ee; ei++) {                          \
                    int32_t v = fedges[ei].to;                                  \
                    uint64_t nd = du + (uint64_t)fedges[ei].w;                  \
                    if (nd >= mu) continue;                                     \
                    if (nd < s->distF[v]) {                                     \
                        if (s->posF[v] == -1) {                                 \
                            s->distF[v] = nd;                                   \
                            s->touchF[s->ntF++] = v;                            \
                            s->nodeF[hF] = v;                                   \
                            s->keyF[hF] = nd;                                   \
                            s->posF[v] = hF;                                    \
                            hF++;                                               \
                            sift_up(s->nodeF, s->keyF, s->posF, hF - 1);        \
                        } else if (s->posF[v] >= 0) {                           \
                            s->distF[v] = nd;                                   \
                            int32_t pi = s->posF[v];                            \
                            s->keyF[pi] = nd;                                   \
                            sift_up(s->nodeF, s->keyF, s->posF, pi);            \
                        } else {                                                \
                            /* settled */                                       \
                        }                                                       \
                    }                                                           \
                    if (s->distB[v] != UINT64_MAX) {                            \
                        uint64_t c = nd + s->distB[v];                          \
                        if (c < mu) mu = c;                                     \
                    }                                                           \
                }                                                               \
            }                                                                   \
        } else if (hB <= hF && topB < mu) {                                     \
            int32_t u = s->nodeB[0];                                            \
            uint64_t du = topB;                                                 \
            hB--;                                                               \
            if (hB > 0) {                                                       \
                int32_t ln = s->nodeB[hB];                                      \
                uint64_t lk = s->keyB[hB];                                      \
                s->nodeB[0] = ln;                                               \
                s->keyB[0] = lk;                                                \
                s->posB[ln] = 0;                                                \
                sift_down(s->nodeB, s->keyB, s->posB, 0, hB);                   \
            }                                                                   \
            s->posB[u] = -2;                                                    \
            if (s->posF[u] == -2) {                                             \
                uint64_t c = du + s->distF[u];                                  \
                if (c < mu) mu = c;                                             \
            }                                                                   \
            int32_t es = rstart[u], ee = rstart[u + 1];                         \
            if (mu == UINT64_MAX || du < mu) {                                  \
                for (int32_t ei = es; ei < ee; ei++) {                          \
                    int32_t v = redges[ei].to;                                  \
                    uint64_t nd = du + (uint64_t)redges[ei].w;                  \
                    if (nd >= mu) continue;                                     \
                    if (nd < s->distB[v]) {                                     \
                        if (s->posB[v] == -1) {                                 \
                            s->distB[v] = nd;                                   \
                            s->touchB[s->ntB++] = v;                            \
                            s->nodeB[hB] = v;                                   \
                            s->keyB[hB] = nd;                                   \
                            s->posB[v] = hB;                                    \
                            hB++;                                               \
                            sift_up(s->nodeB, s->keyB, s->posB, hB - 1);        \
                        } else if (s->posB[v] >= 0) {                           \
                            s->distB[v] = nd;                                   \
                            int32_t pi = s->posB[v];                            \
                            s->keyB[pi] = nd;                                   \
                            sift_up(s->nodeB, s->keyB, s->posB, pi);            \
                        } else {                                                \
                            /* settled */                                       \
                        }                                                       \
                    }                                                           \
                    if (s->distF[v] != UINT64_MAX) {                            \
                        uint64_t c = nd + s->distF[v];                          \
                        if (c < mu) mu = c;                                     \
                    }                                                           \
                }                                                               \
            }                                                                   \
        } else {                                                                \
            break; /* topF >= mu 且 topB >= mu：无法改进 */                     \
        }                                                                       \
    }                                                                           \
                                                                                \
    /* 惰性复位 */                                                              \
    for (int32_t i = 0; i < s->ntF; i++) {                                      \
        int32_t v = s->touchF[i];                                               \
        s->distF[v] = UINT64_MAX;                                               \
        s->posF[v] = -1;                                                        \
    }                                                                           \
    for (int32_t i = 0; i < s->ntB; i++) {                                      \
        int32_t v = s->touchB[i];                                               \
        s->distB[v] = UINT64_MAX;                                               \
        s->posB[v] = -1;                                                        \
    }                                                                           \
    s->ntF = 0;                                                                 \
    s->ntB = 0;                                                                 \
    return mu;

typedef struct {
    const int32_t * restrict fstart;
    const MEdge * restrict fedges;
    const int32_t * restrict rstart;
    const MEdge * restrict redges;
    int32_t src, dst;
} QJob;

static uint64_t run_single_job(Scratch *s, const QJob *j) {
    const int32_t * restrict fstart = j->fstart;
    const MEdge * restrict fedges = j->fedges;
    const int32_t * restrict rstart = j->rstart;
    const MEdge * restrict redges = j->redges;
    const int32_t src = j->src;
    const int32_t dst = j->dst;
    BIDIR_BODY()
}

/* ------------------------------------------------------------------ */
/* 多目标单向 Dijkstra（group 内 >=2 个 dst），mask 过滤 CSR 上运行      */
/* ------------------------------------------------------------------ */

static void dijkstra_group(
    Scratch *s,
    const int32_t * restrict pstart,
    const MEdge * restrict pedges,
    const AQ *aq,
    const Group *grp,
    const MaskGraph *mg,
    uint64_t *out_dist,
    int32_t stamp
) {
    int32_t hsize = 0;
    int32_t * restrict node = s->nodeF;
    uint64_t * restrict key = s->keyF;
    int32_t * restrict pos = s->posF;
    uint64_t * restrict dist = s->distF;
    int32_t * restrict touch = s->touchF;
    int32_t nt = 0;

    int32_t src = grp->src;

    /* 先按 mask 连通性剪掉不可达 dst；若无一个可达则直接返回 */
    int32_t remaining = 0;
    for (int32_t k = grp->lo; k < grp->hi; k++) {
        int32_t d = aq[k].dst;
        if (mg != NULL) {
            if (mg->outdeg_nz[src] == 0 || mg->indeg_nz[d] == 0 ||
                mg->comp[src] != mg->comp[d]) {
                continue;
            }
        }
        if (s->want[d] != stamp) {
            s->want[d] = stamp;
            remaining++;
        }
    }

    dist[src] = 0;
    touch[nt++] = src;
    node[0] = src;
    key[0] = 0;
    pos[src] = 0;
    hsize = 1;

    if (remaining == 0) {
        /* 全部 dst 在 mask 下不可达：无需搜索 */
        for (int32_t k = grp->lo; k < grp->hi; k++) {
            out_dist[aq[k].qidx] = UINT64_MAX;
        }
        dist[src] = UINT64_MAX;
        pos[src] = -1;
        return;
    }

    while (hsize > 0) {
        int32_t u = node[0];
        uint64_t du = key[0];
        hsize--;
        if (hsize > 0) {
            int32_t ln = node[hsize];
            uint64_t lk = key[hsize];
            node[0] = ln;
            key[0] = lk;
            pos[ln] = 0;
            sift_down(node, key, pos, 0, hsize);
        }
        pos[u] = -2;

        if (s->want[u] == stamp) {
            if (--remaining == 0) break;
        }
        for (int32_t ei = pstart[u]; ei < pstart[u + 1]; ei++) {
            int32_t v = pedges[ei].to;
            uint64_t nd = du + (uint64_t)pedges[ei].w;
            if (nd < dist[v]) {
                if (pos[v] == -1) {
                    dist[v] = nd;
                    touch[nt++] = v;
                    node[hsize] = v;
                    key[hsize] = nd;
                    pos[v] = hsize;
                    hsize++;
                    sift_up(node, key, pos, hsize - 1);
                } else if (pos[v] >= 0) {
                    dist[v] = nd;
                    key[pos[v]] = nd;
                    sift_up(node, key, pos, pos[v]);
                }
                /* pos[v]==-2: 已 settle，不可能更优 */
            }
        }
    }

    s->ntF = nt;
    for (int32_t k = grp->lo; k < grp->hi; k++) {
        out_dist[aq[k].qidx] = dist[aq[k].dst];
    }
    for (int32_t i = 0; i < nt; i++) {
        int32_t v = touch[i];
        dist[v] = UINT64_MAX;
        pos[v] = -1;
    }
    s->ntF = 0;
}

/* ------------------------------------------------------------------ */
/* 回退路径：直接在 base PEdge CSR 上内联 mask 过滤                     */
/* 用于「轻 mask」（每组 query 很少，预构建不划算）。                      */
/* ------------------------------------------------------------------ */

static uint64_t bidir_query_pedge(
    Scratch *s,
    const int32_t * restrict fstart, const PEdge * restrict fedges,
    const int32_t * restrict rstart, const PEdge * restrict redges,
    int32_t src, int32_t dst, uint8_t mask
) {
    int32_t hF = 0, hB = 0;
    uint64_t mu = UINT64_MAX;

    /* 预热 mu（扫描 src 邻接，允许 tag 的直达 dst 边；PEdge 有平行边，不能提前 break） */
    for (int32_t ei = fstart[src]; ei < fstart[src + 1]; ei++) {
        const PEdge *e = &fedges[ei];
        if ((1u << e->tag) & mask) continue;
        if (e->to == dst) {
            uint64_t c = (uint64_t)e->w;
            if (c < mu) mu = c;
        }
    }

    s->distF[src] = 0;
    s->keyF[0] = 0;
    s->nodeF[0] = src;
    s->posF[src] = 0;
    s->touchF[s->ntF++] = src;
    hF = 1;

    s->distB[dst] = 0;
    s->keyB[0] = 0;
    s->nodeB[0] = dst;
    s->posB[dst] = 0;
    s->touchB[s->ntB++] = dst;
    hB = 1;

    while (hF > 0 && hB > 0) {
        uint64_t topF = s->keyF[0];
        uint64_t topB = s->keyB[0];
        if (mu != UINT64_MAX && topF + topB >= mu) break;

        if (hF <= hB && topF < mu) {
            int32_t u = s->nodeF[0];
            uint64_t du = topF;
            hF--;
            if (hF > 0) {
                int32_t ln = s->nodeF[hF];
                uint64_t lk = s->keyF[hF];
                s->nodeF[0] = ln;
                s->keyF[0] = lk;
                s->posF[ln] = 0;
                sift_down(s->nodeF, s->keyF, s->posF, 0, hF);
            }
            s->posF[u] = -2;
            if (s->posB[u] == -2) {
                uint64_t c = du + s->distB[u];
                if (c < mu) mu = c;
            }
            for (int32_t ei = fstart[u]; ei < fstart[u + 1]; ei++) {
                const PEdge *e = &fedges[ei];
                if ((1u << e->tag) & mask) continue;
                int32_t v = e->to;
                uint64_t nd = du + (uint64_t)e->w;
                if (nd >= mu) continue;
                if (nd < s->distF[v]) {
                    if (s->posF[v] == -1) {
                        s->distF[v] = nd;
                        s->touchF[s->ntF++] = v;
                        s->nodeF[hF] = v;
                        s->keyF[hF] = nd;
                        s->posF[v] = hF;
                        hF++;
                        sift_up(s->nodeF, s->keyF, s->posF, hF - 1);
                    } else if (s->posF[v] >= 0) {
                        s->distF[v] = nd;
                        int32_t pi = s->posF[v];
                        s->keyF[pi] = nd;
                        sift_up(s->nodeF, s->keyF, s->posF, pi);
                    }
                }
                if (s->distB[v] != UINT64_MAX) {
                    uint64_t c = nd + s->distB[v];
                    if (c < mu) mu = c;
                }
            }
        } else if (hB <= hF && topB < mu) {
            int32_t u = s->nodeB[0];
            uint64_t du = topB;
            hB--;
            if (hB > 0) {
                int32_t ln = s->nodeB[hB];
                uint64_t lk = s->keyB[hB];
                s->nodeB[0] = ln;
                s->keyB[0] = lk;
                s->posB[ln] = 0;
                sift_down(s->nodeB, s->keyB, s->posB, 0, hB);
            }
            s->posB[u] = -2;
            if (s->posF[u] == -2) {
                uint64_t c = du + s->distF[u];
                if (c < mu) mu = c;
            }
            for (int32_t ei = rstart[u]; ei < rstart[u + 1]; ei++) {
                const PEdge *e = &redges[ei];
                if ((1u << e->tag) & mask) continue;
                int32_t v = e->to;
                uint64_t nd = du + (uint64_t)e->w;
                if (nd >= mu) continue;
                if (nd < s->distB[v]) {
                    if (s->posB[v] == -1) {
                        s->distB[v] = nd;
                        s->touchB[s->ntB++] = v;
                        s->nodeB[hB] = v;
                        s->keyB[hB] = nd;
                        s->posB[v] = hB;
                        hB++;
                        sift_up(s->nodeB, s->keyB, s->posB, hB - 1);
                    } else if (s->posB[v] >= 0) {
                        s->distB[v] = nd;
                        int32_t pi = s->posB[v];
                        s->keyB[pi] = nd;
                        sift_up(s->nodeB, s->keyB, s->posB, pi);
                    }
                }
                if (s->distF[v] != UINT64_MAX) {
                    uint64_t c = nd + s->distF[v];
                    if (c < mu) mu = c;
                }
            }
        } else {
            break;
        }
    }

    for (int32_t i = 0; i < s->ntF; i++) {
        int32_t v = s->touchF[i];
        s->distF[v] = UINT64_MAX;
        s->posF[v] = -1;
    }
    for (int32_t i = 0; i < s->ntB; i++) {
        int32_t v = s->touchB[i];
        s->distB[v] = UINT64_MAX;
        s->posB[v] = -1;
    }
    s->ntF = 0;
    s->ntB = 0;
    return mu;
}

static void dijkstra_group_pedge(
    Scratch *s,
    const int32_t * restrict pstart,
    const PEdge * restrict pedges,
    const AQ *aq,
    const Group *grp,
    uint64_t *out_dist,
    int32_t stamp
) {
    int32_t hsize = 0;
    int32_t * restrict node = s->nodeF;
    uint64_t * restrict key = s->keyF;
    int32_t * restrict pos = s->posF;
    uint64_t * restrict dist = s->distF;
    int32_t * restrict touch = s->touchF;
    int32_t nt = 0;
    const uint8_t mask = grp->mask;

    int32_t src = grp->src;
    dist[src] = 0;
    touch[nt++] = src;
    node[0] = src;
    key[0] = 0;
    pos[src] = 0;
    hsize = 1;

    int32_t remaining = 0;
    for (int32_t k = grp->lo; k < grp->hi; k++) {
        int32_t d = aq[k].dst;
        if (s->want[d] != stamp) {
            s->want[d] = stamp;
            remaining++;
        }
    }

    while (hsize > 0) {
        int32_t u = node[0];
        uint64_t du = key[0];
        hsize--;
        if (hsize > 0) {
            int32_t ln = node[hsize];
            uint64_t lk = key[hsize];
            node[0] = ln;
            key[0] = lk;
            pos[ln] = 0;
            sift_down(node, key, pos, 0, hsize);
        }
        pos[u] = -2;
        if (s->want[u] == stamp) {
            if (--remaining == 0) break;
        }
        for (int32_t ei = pstart[u]; ei < pstart[u + 1]; ei++) {
            const PEdge *e = &pedges[ei];
            if ((1u << e->tag) & mask) continue;
            int32_t v = e->to;
            uint64_t nd = du + (uint64_t)e->w;
            if (nd < dist[v]) {
                if (pos[v] == -1) {
                    dist[v] = nd;
                    touch[nt++] = v;
                    node[hsize] = v;
                    key[hsize] = nd;
                    pos[v] = hsize;
                    hsize++;
                    sift_up(node, key, pos, hsize - 1);
                } else if (pos[v] >= 0) {
                    dist[v] = nd;
                    key[pos[v]] = nd;
                    sift_up(node, key, pos, pos[v]);
                }
            }
        }
    }

    s->ntF = nt;
    for (int32_t k = grp->lo; k < grp->hi; k++) {
        out_dist[aq[k].qidx] = dist[aq[k].dst];
    }
    for (int32_t i = 0; i < nt; i++) {
        int32_t v = touch[i];
        dist[v] = UINT64_MAX;
        pos[v] = -1;
    }
    s->ntF = 0;
}

/* ------------------------------------------------------------------ */
/* mask 过滤 CSR + DSU 的构建（每 distinct mask 一次，并行）             */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t V;
    const int32_t *fstart;
    const PEdge *fedges;
    const int32_t *rstart;
    const PEdge *redges;
    MaskGraph *mg;
    uint8_t mask;
} MaskBuildTask;

static inline int32_t dsu_find(int32_t *restrict dsu, int32_t x) {
    for (;;) {
        int32_t p = dsu[x];
        if (p == x) return x;
        int32_t gp = dsu[p];
        if (gp == p) {
            dsu[x] = p;
            return p;
        }
        dsu[x] = gp;
        x = gp;
    }
}

static inline void dsu_union(int32_t *restrict dsu, int32_t a, int32_t b) {
    int32_t ra = dsu_find(dsu, a);
    int32_t rb = dsu_find(dsu, b);
    if (ra != rb) {
        if (ra < rb) dsu[rb] = ra;
        else dsu[ra] = rb;
    }
}

/* 基座 fstart/fedges 的每个 u 区间已按 (v,tag,w) 排序（tag 在 v 内升序）。
 * 对给定 mask 过滤后，同一 v 的边按 tag 升序仍连续（中间可能夹杂被过滤的 tag），
 * 因此可用「扫描一次、按 to 去重取 min w」避免逐节点排序。
 * 注意：由于排序键是 (v, tag, w)，过滤掉部分 tag 后同一 v 的剩余边仍连续，且
 * 其 w 不一定单调（不同 tag 的 w 交错），故需在连续段内取 min。实现：
 * 遍历区间内被允许的边，若 to 与当前段 to 相同则更新 min，否则发射上一段。 */
static void build_mask_graph(const MaskBuildTask *t, MaskGraph *restrict mg) {
    const int32_t V = t->V;
    const int32_t * restrict bfstart = t->fstart;
    const PEdge * restrict bfedges = t->fedges;
    const int32_t * restrict brstart = t->rstart;
    const PEdge * restrict bredges = t->redges;
    const uint8_t mask = t->mask;

    int32_t *outdeg = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    int32_t *indeg = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));

    /* 第一遍：过滤 + 按 to 连续去重计数（基座按 v 排序，允许边同 v 连续） */
    for (int32_t u = 0; u < V; u++) {
        int32_t es = bfstart[u], ee = bfstart[u + 1];
        int32_t deg = 0;
        int32_t last = -1;
        for (int32_t ei = es; ei < ee; ei++) {
            const PEdge *e = &bfedges[ei];
            if ((1u << e->tag) & mask) continue;
            if (e->to != last) {
                last = e->to;
                deg++;
            }
        }
        outdeg[u] = deg;
    }
    for (int32_t u = 0; u < V; u++) {
        int32_t es = brstart[u], ee = brstart[u + 1];
        int32_t deg = 0;
        int32_t last = -1;
        for (int32_t ei = es; ei < ee; ei++) {
            const PEdge *e = &bredges[ei];
            if ((1u << e->tag) & mask) continue;
            if (e->to != last) {
                last = e->to;
                deg++;
            }
        }
        indeg[u] = deg;
    }

    int32_t *fstart = (int32_t *)xmalloc((size_t)(V + 1) * sizeof(int32_t));
    int32_t *rstart = (int32_t *)xmalloc((size_t)(V + 1) * sizeof(int32_t));
    fstart[0] = 0;
    rstart[0] = 0;
    for (int32_t u = 0; u < V; u++) {
        fstart[u + 1] = fstart[u] + outdeg[u];
        rstart[u + 1] = rstart[u] + indeg[u];
    }
    const int32_t nf = fstart[V];
    const int32_t nr = rstart[V];
    MEdge *fedges = (MEdge *)xmalloc((size_t)(nf ? nf : 1) * sizeof(MEdge));
    MEdge *redges = (MEdge *)xmalloc((size_t)(nr ? nr : 1) * sizeof(MEdge));

    int32_t *dsu = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < V; i++) dsu[i] = i;

    /* 第二遍：发射（同 v 连续段取 min w） */
    for (int32_t u = 0; u < V; u++) {
        int32_t es = bfstart[u], ee = bfstart[u + 1];
        int32_t out = fstart[u];
        int32_t last = -1;
        uint32_t minw = 0;
        for (int32_t ei = es; ei < ee; ei++) {
            const PEdge *e = &bfedges[ei];
            if ((1u << e->tag) & mask) continue;
            int32_t v = e->to;
            if (v != last) {
                if (last >= 0) {
                    fedges[out].to = last;
                    fedges[out].w = minw;
                    out++;
                    dsu_union(dsu, u, last);
                }
                last = v;
                minw = e->w;
            } else if (e->w < minw) {
                minw = e->w;
            }
        }
        if (last >= 0) {
            fedges[out].to = last;
            fedges[out].w = minw;
            out++;
            dsu_union(dsu, u, last);
        }
    }
    for (int32_t u = 0; u < V; u++) {
        int32_t es = brstart[u], ee = brstart[u + 1];
        int32_t out = rstart[u];
        int32_t last = -1;
        uint32_t minw = 0;
        for (int32_t ei = es; ei < ee; ei++) {
            const PEdge *e = &bredges[ei];
            if ((1u << e->tag) & mask) continue;
            int32_t v = e->to;
            if (v != last) {
                if (last >= 0) {
                    redges[out].to = last;
                    redges[out].w = minw;
                    out++;
                }
                last = v;
                minw = e->w;
            } else if (e->w < minw) {
                minw = e->w;
            }
        }
        if (last >= 0) {
            redges[out].to = last;
            redges[out].w = minw;
            out++;
        }
    }

    int32_t *comp = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    uint8_t *outdeg_nz = (uint8_t *)xmalloc((size_t)V * sizeof(uint8_t));
    uint8_t *indeg_nz = (uint8_t *)xmalloc((size_t)V * sizeof(uint8_t));
    for (int32_t i = 0; i < V; i++) {
        comp[i] = dsu_find(dsu, i);
        outdeg_nz[i] = (uint8_t)(outdeg[i] > 0);
        indeg_nz[i] = (uint8_t)(indeg[i] > 0);
    }

    mg->fstart = fstart;
    mg->fedges = fedges;
    mg->rstart = rstart;
    mg->redges = redges;
    mg->nfedges = nf;
    mg->nredges = nr;
    mg->comp = comp;
    mg->outdeg_nz = outdeg_nz;
    mg->indeg_nz = indeg_nz;

    free(outdeg);
    free(indeg);
    free(dsu);
}

/* ------------------------------------------------------------------ */
/* 三角形统计（forward algorithm + LSD 计数排序）                       */
/* ------------------------------------------------------------------ */

/* 稳定 LSD 计数排序：先按 b 再按 a，最终 (a,b) 升序（w 仅在去重时保留首次出现的
 * 即我们在输入顺序中先收集的最小 w —— 但为了与旧行为一致，去重时保留每对
 * (a,b) 的 min w，因此排序后按 (a,b) 分组取 min w）。 */
static void lsd_sort_se(SEdge *se, int32_t n, int32_t V, SEdge *tmp) {
    if (n <= 1) return;
    int32_t *cnt = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    /* pass 1: 按 b */
    for (int32_t i = 0; i < n; i++) cnt[se[i].b + 1]++;
    for (int32_t i = 0; i < V; i++) cnt[i + 1] += cnt[i];
    for (int32_t i = 0; i < n; i++) tmp[cnt[se[i].b]++] = se[i];
    memset(cnt, 0, (size_t)(V + 1) * sizeof(int32_t));
    /* pass 2: 按 a */
    for (int32_t i = 0; i < n; i++) cnt[tmp[i].a + 1]++;
    for (int32_t i = 0; i < V; i++) cnt[i + 1] += cnt[i];
    for (int32_t i = 0; i < n; i++) se[cnt[tmp[i].a]++] = tmp[i];
    free(cnt);
}

static void compute_triangles(
    int32_t V,
    int32_t num_edges,
    const GraphEdge *edges,
    GraphAnalyticsResult *out_result
) {
    out_result->triangle_count = 0;
    out_result->triangle_weight_sum = 0;

    if (V < 3 || num_edges < 3) {
        return;
    }

    /* 4a. 收集 */
    SEdge *se = (SEdge *)xmalloc((size_t)num_edges * sizeof(SEdge));
    int32_t nse = 0;
    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag == 7 || ge->u == ge->v) continue;
        int32_t a = ge->u < ge->v ? ge->u : ge->v;
        int32_t b = ge->u < ge->v ? ge->v : ge->u;
        se[nse].a = a;
        se[nse].b = b;
        se[nse].w = ge->w;
        nse++;
    }
    if (nse < 2) {
        free(se);
        return;
    }

    SEdge *tmp_se = (SEdge *)xmalloc((size_t)nse * sizeof(SEdge));
    lsd_sort_se(se, nse, V, tmp_se);
    free(tmp_se);

    /* 按 (a,b) 去重，取 min w（与旧逻辑等价：旧逻辑排序含 w 后跳过后续重复，保留最小 w） */
    int32_t m = 0;
    for (int32_t i = 0; i < nse; ++i) {
        if (m > 0 && se[m - 1].a == se[i].a && se[m - 1].b == se[i].b) {
            if (se[i].w < se[m - 1].w) se[m - 1].w = se[i].w;
            continue;
        }
        se[m++] = se[i];
    }
    if (m < 3 || V < 3) {
        free(se);
        return;
    }

    /* 4b. 度排序定向 */
    int32_t *deg = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
    for (int32_t i = 0; i < m; ++i) {
        deg[se[i].a]++;
        deg[se[i].b]++;
    }

    DegId *order = (DegId *)xmalloc((size_t)V * sizeof(DegId));
    for (int32_t i = 0; i < V; ++i) {
        order[i].deg = deg[i];
        order[i].id = i;
    }
    qsort(order, (size_t)V, sizeof(DegId), cmp_degid);

    int32_t *rank = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < V; ++i) {
        rank[order[i].id] = i;
    }
    free(order);

    int32_t *fstart = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    for (int32_t i = 0; i < m; ++i) {
        int32_t from;
        if (rank[se[i].a] < rank[se[i].b]) {
            from = se[i].a;
        } else {
            from = se[i].b;
        }
        fstart[from + 1]++;
    }
    for (int32_t i = 0; i < V; ++i) {
        fstart[i + 1] += fstart[i];
    }

    FEdge *fwd = (FEdge *)xmalloc((size_t)(fstart[V] ? fstart[V] : 1) * sizeof(FEdge));
    int32_t *cursor = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < V; ++i) cursor[i] = fstart[i];

    for (int32_t i = 0; i < m; ++i) {
        int32_t from, to;
        if (rank[se[i].a] < rank[se[i].b]) {
            from = se[i].a;
            to = se[i].b;
        } else {
            from = se[i].b;
            to = se[i].a;
        }
        fwd[cursor[from]].node = to;
        fwd[cursor[from]].w = se[i].w;
        cursor[from]++;
    }

    free(cursor);
    free(deg);
    free(rank);
    free(se);

    /* 4c. 标记法枚举 */
    int32_t *mark = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
    uint32_t *markw = (uint32_t *)xmalloc((size_t)V * sizeof(uint32_t));
    int32_t stamp = 1;
    uint64_t cnt = 0, wsum = 0;

    for (int32_t u = 0; u < V; u++) {
        int32_t st = fstart[u], en = fstart[u + 1];
        if (en - st < 2) continue;
        for (int32_t i = st; i < en; i++) {
            mark[fwd[i].node] = stamp;
            markw[fwd[i].node] = fwd[i].w;
        }
        for (int32_t i = st; i < en; i++) {
            int32_t v = fwd[i].node;
            uint64_t wuv = (uint64_t)fwd[i].w;
            for (int32_t k = fstart[v]; k < fstart[v + 1]; k++) {
                int32_t w = fwd[k].node;
                if (mark[w] == stamp) {
                    cnt++;
                    wsum += wuv + (uint64_t)markw[w] + (uint64_t)fwd[k].w;
                }
            }
        }
        stamp++;
    }

    free(mark);
    free(markw);
    free(fwd);
    free(fstart);

    out_result->triangle_count = cnt;
    out_result->triangle_weight_sum = wsum;
}

/* ------------------------------------------------------------------ */
/* Scratch                                                             */
/* ------------------------------------------------------------------ */

static Scratch scratch_alloc(int32_t V) {
    Scratch s;
    s.distF = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
    s.distB = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
    memset(s.distF, 0xFF, (size_t)V * sizeof(uint64_t));
    memset(s.distB, 0xFF, (size_t)V * sizeof(uint64_t));
    s.posF = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    s.posB = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    memset(s.posF, 0xFF, (size_t)V * sizeof(int32_t));
    memset(s.posB, 0xFF, (size_t)V * sizeof(int32_t));
    s.nodeF = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    s.nodeB = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    s.keyF = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
    s.keyB = (uint64_t *)xmalloc((size_t)V * sizeof(uint64_t));
    s.touchF = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    s.touchB = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    s.ntF = 0;
    s.ntB = 0;
    s.hsizeF = 0;
    s.hsizeB = 0;
    s.want = (int32_t *)xcalloc((size_t)V, sizeof(int32_t));
    return s;
}

static void scratch_free(Scratch *s) {
    free(s->distF);
    free(s->distB);
    free(s->posF);
    free(s->posB);
    free(s->nodeF);
    free(s->nodeB);
    free(s->keyF);
    free(s->keyB);
    free(s->touchF);
    free(s->touchB);
    free(s->want);
    s->distF = s->distB = NULL;
    s->posF = s->posB = NULL;
    s->nodeF = s->nodeB = NULL;
    s->keyF = s->keyB = NULL;
    s->touchF = s->touchB = NULL;
    s->want = NULL;
}

/* ------------------------------------------------------------------ */
/* Worker                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t V;
    const MaskGraph *mgs;
    const uint8_t *mask_to_idx; /* 0..255 -> mg 下标；255=未预构建 */
    const int32_t *base_fstart, *base_rstart;
    const PEdge *base_fedges, *base_redges;
    const AQ *aq;
    const Group *groups;
    int32_t ngroups;
    uint64_t *out_dist;
    atomic_int *cursor;
} QWorker;

static inline void run_one_group(
    Scratch *s,
    const QWorker *w,
    int32_t g,
    uint64_t *out_dist
) {
    const Group *grp = &w->groups[g];
    uint8_t midx = w->mask_to_idx[grp->mask];
    if (midx != 255) {
        const MaskGraph *mg = &w->mgs[midx];
        if (grp->hi - grp->lo == 1) {
            const AQ *q = &w->aq[grp->lo];
            /* O(1) 连通性剪枝 */
            if (mg->outdeg_nz[q->src] == 0 || mg->indeg_nz[q->dst] == 0 ||
                mg->comp[q->src] != mg->comp[q->dst]) {
                out_dist[q->qidx] = UINT64_MAX;
                return;
            }
            QJob job;
            job.fstart = mg->fstart;
            job.fedges = mg->fedges;
            job.rstart = mg->rstart;
            job.redges = mg->redges;
            job.src = q->src;
            job.dst = q->dst;
            out_dist[q->qidx] = run_single_job(s, &job);
        } else {
            dijkstra_group(s, mg->fstart, mg->fedges, w->aq, grp, mg, out_dist, g + 1);
        }
    } else {
        /* 回退：base PEdge CSR 内联 mask 过滤 */
        if (grp->hi - grp->lo == 1) {
            const AQ *q = &w->aq[grp->lo];
            out_dist[q->qidx] = bidir_query_pedge(s,
                w->base_fstart, w->base_fedges, w->base_rstart, w->base_redges,
                q->src, q->dst, q->mask);
        } else {
            dijkstra_group_pedge(s, w->base_fstart, w->base_fedges, w->aq, grp, out_dist, g + 1);
        }
    }
}

static void *qworker(void *arg) {
    QWorker *w = (QWorker *)arg;
    Scratch s = scratch_alloc(w->V);
    for (;;) {
        int32_t g = atomic_fetch_add(w->cursor, 1);
        if (g >= w->ngroups) break;
        run_one_group(&s, w, g, w->out_dist);
    }
    scratch_free(&s);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* base path CSR                                                       */
/* ------------------------------------------------------------------ */

/* 按 (u,v,tag) 升序的稳定 LSD 基数排序。
 * 用 11-bit 桶（2048）无需额外内存压力：6 趟 * O(N)。 */
static void radix_sort_tedge(TEdge *te, int32_t n, int32_t V) {
    (void)V;
    TEdge *buf = (TEdge *)xmalloc((size_t)n * sizeof(TEdge));
    TEdge *a = te, *b = buf;
    /* 键位宽：u,v 各 <= 2^31；tag 8 bit。打包：key = (u<<40)|(v<<8)|tag 可能溢出
     * uint64（u 22 位即可）。用 11-bit 桶对 (u, v, tag) 的三个 32/8 位分段排序。 */
    /* 分段：tag(8b) 一趟，然后 v 的 4 趟（11b），u 的 4 趟（11b）。 */
    const int BITS = 11, NB = 1 << BITS, MASK = NB - 1;
    int32_t *cnt = (int32_t *)xmalloc((size_t)(NB + 1) * sizeof(int32_t));
    TEdge *t;
    /* pass: tag */
    memset(cnt, 0, (size_t)(NB + 1) * sizeof(int32_t));
    for (int32_t i = 0; i < n; i++) cnt[(unsigned)a[i].tag & MASK]++;
    { int32_t sum = 0; for (int32_t i = 0; i < NB; i++) { int32_t c = cnt[i]; cnt[i] = sum; sum += c; } }
    for (int32_t i = 0; i < n; i++) {
        unsigned d = (unsigned)a[i].tag & MASK;
        b[cnt[d]++] = a[i];
    }
    t = a; a = b; b = t;
    /* pass: v 4 趟 */
    for (int shift = 0; shift < 32; shift += BITS) {
        memset(cnt, 0, (size_t)(NB + 1) * sizeof(int32_t));
        for (int32_t i = 0; i < n; i++) cnt[((unsigned)a[i].v >> shift) & MASK]++;
        int32_t sum = 0;
        for (int32_t i = 0; i < NB; i++) { int32_t c = cnt[i]; cnt[i] = sum; sum += c; }
        for (int32_t i = 0; i < n; i++) {
            unsigned d = ((unsigned)a[i].v >> shift) & MASK;
            b[cnt[d]++] = a[i];
        }
        t = a; a = b; b = t;
    }
    /* pass: u 4 趟 */
    for (int shift = 0; shift < 32; shift += BITS) {
        memset(cnt, 0, (size_t)(NB + 1) * sizeof(int32_t));
        for (int32_t i = 0; i < n; i++) cnt[((unsigned)a[i].u >> shift) & MASK]++;
        int32_t sum = 0;
        for (int32_t i = 0; i < NB; i++) { int32_t c = cnt[i]; cnt[i] = sum; sum += c; }
        for (int32_t i = 0; i < n; i++) {
            unsigned d = ((unsigned)a[i].u >> shift) & MASK;
            b[cnt[d]++] = a[i];
        }
        t = a; a = b; b = t;
    }
    if (a != te) {
        memcpy(te, a, (size_t)n * sizeof(TEdge));
    }
    free(cnt);
    free(buf);
}

static void build_path_csr(
    int32_t V,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t **fstart_out,
    PEdge **fedges_out,
    int32_t **rstart_out,
    PEdge **redges_out
) {
    TEdge *te = (TEdge *)xmalloc((size_t)num_edges * sizeof(TEdge));
    int32_t nte = 0;
    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->u == ge->v) continue;
        te[nte].u = ge->u;
        te[nte].v = ge->v;
        te[nte].w = ge->w;
        te[nte].tag = ge->tag;
        nte++;
    }

    if (nte > 1) {
        /* LSD 基数排序：键 (u, v, tag) 打包为 uint64，按 11-bit 桶 6 趟；
         * 稳定性用于后续「同 (u,v,tag) 取最小 w」去重。 */
        radix_sort_tedge(te, nte, V);
    }

    int32_t uniq = 0;
    for (int32_t i = 0; i < nte; ++i) {
        if (uniq > 0 && te[uniq - 1].u == te[i].u && te[uniq - 1].v == te[i].v &&
            te[uniq - 1].tag == te[i].tag) {
            if (te[i].w < te[uniq - 1].w) te[uniq - 1].w = te[i].w;
            continue;
        }
        te[uniq++] = te[i];
    }

    int32_t *fstart = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    int32_t *rstart = (int32_t *)xcalloc((size_t)V + 1, sizeof(int32_t));
    for (int32_t i = 0; i < uniq; ++i) {
        fstart[te[i].u + 1]++;
        rstart[te[i].v + 1]++;
    }
    for (int32_t i = 0; i < V; ++i) {
        fstart[i + 1] += fstart[i];
        rstart[i + 1] += rstart[i];
    }

    PEdge *fedges = (PEdge *)xmalloc((size_t)(uniq ? uniq : 1) * sizeof(PEdge));
    PEdge *redges = (PEdge *)xmalloc((size_t)(uniq ? uniq : 1) * sizeof(PEdge));
    int32_t *fcursor = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    int32_t *rcursor = (int32_t *)xmalloc((size_t)V * sizeof(int32_t));
    for (int32_t i = 0; i < V; ++i) {
        fcursor[i] = fstart[i];
        rcursor[i] = rstart[i];
    }

    for (int32_t i = 0; i < uniq; ++i) {
        int32_t idx = fcursor[te[i].u]++;
        fedges[idx].to = te[i].v;
        fedges[idx].w = te[i].w;
        fedges[idx].tag = te[i].tag;
        int32_t ridx = rcursor[te[i].v]++;
        redges[ridx].to = te[i].u;
        redges[ridx].w = te[i].w;
        redges[ridx].tag = te[i].tag;
    }

    free(fcursor);
    free(rcursor);
    free(te);

    *fstart_out = fstart;
    *fedges_out = fedges;
    *rstart_out = rstart;
    *redges_out = redges;
}

/* ------------------------------------------------------------------ */
/* 并行预构建 distinct mask 过滤图                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    const MaskBuildTask *tasks;
    MaskGraph *mgs;
    int32_t n;
    atomic_int *cursor;
} MBWorker;

static void *mb_worker(void *arg) {
    MBWorker *w = (MBWorker *)arg;
    for (;;) {
        int32_t i = atomic_fetch_add(w->cursor, 1);
        if (i >= w->n) break;
        build_mask_graph(&w->tasks[i], &w->mgs[i]);
    }
    return NULL;
}

static void build_mask_graphs_parallel(
    const MaskBuildTask *tasks,
    MaskGraph *mgs,
    int32_t n
) {
    if (n <= 0) return;
    if (n == 1) {
        build_mask_graph(&tasks[0], &mgs[0]);
        return;
    }
    int32_t T = n < 10 ? n : 10;
    atomic_int cursor;
    atomic_init(&cursor, 0);
    MBWorker w;
    w.tasks = tasks;
    w.mgs = mgs;
    w.n = n;
    w.cursor = &cursor;

    pthread_t tids[10];
    int32_t created[10];
    int32_t ncreated = 0;
    for (int32_t t = 1; t < T; ++t) {
        if (pthread_create(&tids[t], NULL, mb_worker, &w) == 0) {
            created[ncreated++] = t;
        }
    }
    mb_worker(&w);
    for (int32_t i = 0; i < ncreated; ++i) {
        pthread_join(tids[created[i]], NULL);
    }
}

/* ------------------------------------------------------------------ */
/* 顶层编排                                                            */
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
    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        out_result->triangle_count = 0;
        out_result->triangle_weight_sum = 0;
        return;
    }

    const int32_t V = num_nodes;

    /* Step 2: 平凡 query + 收集 AQ */
    AQ *aq = (AQ *)xmalloc((size_t)(num_queries ? num_queries : 1) * sizeof(AQ));
    int32_t naq = 0;
    for (int32_t q = 0; q < num_queries; ++q) {
        const PathQuery *pq = &queries[q];
        if (pq->src == pq->dst) {
            out_dist[q] = 0;
        } else if (pq->forbidden_mask == 0xFF) {
            out_dist[q] = UINT64_MAX;
        } else {
            aq[naq].src = pq->src;
            aq[naq].dst = pq->dst;
            aq[naq].qidx = q;
            aq[naq].mask = pq->forbidden_mask;
            naq++;
        }
    }

    Group *groups = NULL;
    int32_t ngroups = 0;
    int32_t *fstart = NULL, *rstart = NULL;
    PEdge *fedges = NULL, *redges = NULL;

    /* distinct mask 列表 */
    uint8_t distinct_masks[256];
    int32_t nmask = 0;
    uint8_t mask_to_idx[256];
    memset(mask_to_idx, 0, sizeof(mask_to_idx));

    if (naq > 0) {
        uint8_t seen_mask[256];
        memset(seen_mask, 0, sizeof(seen_mask));
        for (int32_t i = 0; i < naq; i++) {
            uint8_t mm = aq[i].mask;
            if (!seen_mask[mm]) {
                seen_mask[mm] = 1;
                mask_to_idx[mm] = (uint8_t)nmask;
                distinct_masks[nmask++] = mm;
            }
        }

        if (naq > 1) {
            qsort(aq, (size_t)naq, sizeof(AQ), cmp_aq);
        }
        groups = (Group *)xmalloc((size_t)naq * sizeof(Group));
        for (int32_t i = 0; i < naq; ) {
            int32_t j = i + 1;
            while (j < naq && aq[j].mask == aq[i].mask && aq[j].src == aq[i].src) j++;
            groups[ngroups].mask = aq[i].mask;
            groups[ngroups].src = aq[i].src;
            groups[ngroups].lo = i;
            groups[ngroups].hi = j;
            groups[ngroups].cost = 0;
            ngroups++;
            i = j;
        }

        build_path_csr(V, num_edges, edges, &fstart, &fedges, &rstart, &redges);
    }

    if (ngroups <= 0) {
        compute_triangles(V, num_edges, edges, out_result);
        free(groups);
        free(fstart);
        free(fedges);
        free(rstart);
        free(redges);
        free(aq);
        return;
    }

    /* 统计每个 mask 的 query 数：只有 query 足够多的 mask 才值得预构建 */
    int32_t mask_qcnt[256];
    memset(mask_qcnt, 0, sizeof(mask_qcnt));
    for (int32_t i = 0; i < naq; i++) mask_qcnt[aq[i].mask]++;

    /* 阈值：预构建约 ~0.8ms/mask（并行）；单个 query 的 bidir 约 0.01-0.05ms。
     * 取 qcnt >= 24 或总 mask 少（<=16）时全部预构建。 */
    int32_t nheavy = 0;
    uint8_t heavy_idx[256];
    for (int32_t i = 0; i < 256; i++) heavy_idx[i] = 255;
    for (int32_t i = 0; i < nmask; i++) {
        uint8_t mm = distinct_masks[i];
        if (nmask <= 16 || mask_qcnt[mm] >= 24) {
            heavy_idx[mm] = (uint8_t)nheavy;
            nheavy++;
        }
    }
    /* mask_to_idx 只保留 heavy；light 置 255 */
    memset(mask_to_idx, 255, sizeof(mask_to_idx));
    for (int32_t i = 0; i < 256; i++) {
        if (heavy_idx[i] != 255) mask_to_idx[i] = heavy_idx[i];
    }

    /* Phase 1: 并行构建每个 heavy mask 的过滤 CSR + DSU */
    MaskGraph *mgs = (MaskGraph *)xmalloc((size_t)(nheavy ? nheavy : 1) * sizeof(MaskGraph));
    MaskBuildTask *tasks = (MaskBuildTask *)xmalloc((size_t)(nheavy ? nheavy : 1) * sizeof(MaskBuildTask));
    for (int32_t i = 0; i < 256; i++) {
        if (heavy_idx[i] == 255) continue;
        int32_t k = heavy_idx[i];
        tasks[k].V = V;
        tasks[k].fstart = fstart;
        tasks[k].fedges = fedges;
        tasks[k].rstart = rstart;
        tasks[k].redges = redges;
        tasks[k].mg = &mgs[k];
        tasks[k].mask = (uint8_t)i;
    }
    build_mask_graphs_parallel(tasks, mgs, nheavy);

    /* Phase 4: LPT 成本估计 = deg(src)+deg(dst) 之和（用 mask 过滤后的度数） */
    for (int32_t g = 0; g < ngroups; g++) {
        Group *grp = &groups[g];
        uint8_t midx = mask_to_idx[grp->mask];
        uint64_t cost = 0;
        for (int32_t k = grp->lo; k < grp->hi; k++) {
            int32_t s = aq[k].src, d = aq[k].dst;
            if (midx != 255) {
                const MaskGraph *mg = &mgs[midx];
                cost += (uint64_t)(mg->fstart[s + 1] - mg->fstart[s])
                      + (uint64_t)(mg->rstart[d + 1] - mg->rstart[d]);
            } else {
                cost += (uint64_t)(fstart[s + 1] - fstart[s])
                      + (uint64_t)(rstart[d + 1] - rstart[d]);
            }
        }
        grp->cost = cost;
    }
    if (ngroups > 1) {
        qsort(groups, (size_t)ngroups, sizeof(Group), cmp_group_cost);
    }

    if (ngroups == 1) {
        /* 纯串行 */
        Scratch s = scratch_alloc(V);
        QWorker w;
        w.V = V;
        w.mgs = mgs;
        w.mask_to_idx = mask_to_idx;
        w.aq = aq;
        w.groups = groups;
        w.ngroups = ngroups;
        w.base_fstart = fstart; w.base_rstart = rstart;
        w.base_fedges = fedges; w.base_redges = redges;
        w.out_dist = out_dist;
        w.cursor = NULL;
        run_one_group(&s, &w, 0, out_dist);
        scratch_free(&s);
        compute_triangles(V, num_edges, edges, out_result);
    } else {
        int32_t T = ngroups < 10 ? ngroups : 10;
        QWorker workers[10];
        pthread_t tids[10];
        int32_t created[10];
        int32_t ncreated = 0;
        atomic_int cursor;
        atomic_init(&cursor, 0);

        for (int32_t t = 1; t < T; ++t) {
            workers[t].V = V;
            workers[t].mgs = mgs;
            workers[t].mask_to_idx = mask_to_idx;
            workers[t].aq = aq;
            workers[t].groups = groups;
            workers[t].ngroups = ngroups;
            workers[t].base_fstart = fstart; workers[t].base_rstart = rstart;
            workers[t].base_fedges = fedges; workers[t].base_redges = redges;
            workers[t].out_dist = out_dist;
            workers[t].cursor = &cursor;

            int rc = pthread_create(&tids[t], NULL, qworker, &workers[t]);
            if (rc == 0) {
                created[ncreated++] = t;
            }
        }

        /* 主线程：算三角形后参与同一窃取循环 */
        compute_triangles(V, num_edges, edges, out_result);

        Scratch s = scratch_alloc(V);
        QWorker self;
        self.V = V;
        self.mgs = mgs;
        self.mask_to_idx = mask_to_idx;
        self.aq = aq;
        self.groups = groups;
        self.ngroups = ngroups;
        self.base_fstart = fstart; self.base_rstart = rstart;
        self.base_fedges = fedges; self.base_redges = redges;
        self.out_dist = out_dist;
        self.cursor = &cursor;
        for (;;) {
            int32_t g = atomic_fetch_add(&cursor, 1);
            if (g >= ngroups) break;
            run_one_group(&s, &self, g, out_dist);
        }
        scratch_free(&s);

        for (int32_t i = 0; i < ncreated; ++i) {
            pthread_join(tids[created[i]], NULL);
        }
    }

    for (int32_t i = 0; i < nheavy; i++) {
        free(mgs[i].fstart);
        free(mgs[i].fedges);
        free(mgs[i].rstart);
        free(mgs[i].redges);
        free(mgs[i].comp);
        free(mgs[i].outdeg_nz);
        free(mgs[i].indeg_nz);
    }
    free(mgs);
    free(tasks);
    free(groups);
    free(fstart);
    free(fedges);
    free(rstart);
    free(redges);
    free(aq);
}
