#include "contract.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#define NEO_HAVE_NEON 1
#else
#define NEO_HAVE_NEON 0
#endif

/* ---------- 兜底：无分配、去 sqrt/pow 的 O(n^2)，仅用于 n 很小 / 网格过大 / 分配失败 ---------- */
static double brute_force(int32_t n, const Particle *p, const SimParams *pa, Force3D *out) {
    for (int32_t i = 0; i < n; ++i) { out[i].fx = 0.0; out[i].fy = 0.0; out[i].fz = 0.0; }
    const double L = pa->box_len, half_L = 0.5 * L;
    const double cutoff2 = pa->cutoff * pa->cutoff, inv_c2 = 1.0 / cutoff2;
    const double eps2 = pa->eps2, k_rep = pa->k_rep, k_att = pa->k_att;
    double E = 0.0;
    for (int32_t i = 0; i < n; ++i) {
        for (int32_t j = i + 1; j < n; ++j) {
            double dx = p[i].x - p[j].x, dy = p[i].y - p[j].y, dz = p[i].z - p[j].z;
            if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
            if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
            if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;
            double r2 = dx*dx + dy*dy + dz*dz;
            if (r2 >= cutoff2) continue;
            double u = r2 * inv_c2, s = 1.0 - u, s2 = s * s;
            double id2 = 1.0 / (r2 + eps2), id4 = id2 * id2, id6 = id4 * id2;
            double cp = (p[i].kind == p[j].kind) ? 1.0 : -0.5;
            double A = k_rep * p[i].mass * p[j].mass;
            double B = k_att * p[i].charge * p[j].charge * cp;
            double phi = s2 * (A * id4 - B * id2);
            E += phi;
            double fr = (4.0 * s * inv_c2) * (A * id4 - B * id2)
                      + 2.0 * s2 * (2.0 * A * id6 - B * id4);
            double fx = fr * dx, fy = fr * dy, fz = fr * dz;
            out[i].fx += fx; out[i].fy += fy; out[i].fz += fz;
            out[j].fx -= fx; out[j].fy -= fy; out[j].fz -= fz;
        }
    }
    return E;
}

/* ---------- 邻居表项：去重后的 (nid, 常数 wrap 修正) ---------- */
typedef struct {
    int nid;
    double shx, shy, shz;   /* 固定 wrap 平移量，∈ {-L, 0, +L}（use_shift 快速路径） */
} Nbr;

/* ---------- 工作项（按 i 粒子切块，实现细粒度动态调度） ---------- */
#define NEO_CHUNK 32
typedef struct {
    int cell;
    int beg, end;   /* i 粒子区间 [beg, end) */
} WorkItem;

/* ---------- 共享上下文（持久化，静态复用） ---------- */
typedef struct {
    int n, nc, cells, T;
    const int *cell_start;
    const double *sx, *sy, *sz, *sm, *sq;
    const int *skind;
    int *lo, *hi;            /* wrap 表 */
    int offs[3]; int noff;   /* 去重后的偏移集合 */
    double L, half_L, cutoff2, inv_c2, eps2, k_rep, k_att;
    double *buf;             /* [T][3][n] */
    double *energy;          /* [T] */
    const Nbr *nbr;          /* 邻居表按 cell 展开（扁平） */
    const int *nbr_start;    /* [cells+1] */
    const WorkItem *items;   /* 工作项数组 */
    int nitems;
    int use_shift;           /* 1 => 常数 wrap 快速路径 */
    int *next_item;          /* atomic 游标 */
} Ctx;

static inline int coord(double v, double inv_cell, int nc) {
    int c = (int)(v * inv_cell);
    if (c < 0) c = 0;
    if (c >= nc) c = nc - 1;
    return c;
}

/* ================================================================
 *  核心内核：处理一个工作项（cell c 的 [beg,end) 片段）
 *  - use_shift=1: 每邻居用预计算常数 wrap 偏移，内循环零分支
 *  - use_shift=0: 保留逐对 wrap 分支（nc ∈ {2,3} 或骨感安全路径）
 * ================================================================ */
static void run_item(const Ctx *g, int tid, const WorkItem *it) {
    const int c = it->cell;
    const double *sx = g->sx, *sy = g->sy, *sz = g->sz, *sm = g->sm, *sq = g->sq;
    const int *sk = g->skind;
    const double hL = g->half_L, L = g->L, c2 = g->cutoff2, ic2 = g->inv_c2;
    const double eps2 = g->eps2, kr = g->k_rep, ka = g->k_att;
    const size_t n = (size_t)g->n;
    double *fx = g->buf + (size_t)tid * 3 * n;
    double *fy = fx + n, *fz = fy + n;
    double e = 0.0;

    const Nbr *nb = g->nbr + g->nbr_start[c];
    const int nn = g->nbr_start[c + 1] - g->nbr_start[c];
    const int shift = g->use_shift;

    for (int ip = it->beg; ip < it->end; ++ip) {
        const double xi0 = sx[ip], yi0 = sy[ip], zi0 = sz[ip];
        const double mi = sm[ip], qi = sq[ip];
        const int ki = sk[ip];
        double fix = 0.0, fiy = 0.0, fiz = 0.0;

        for (int t = 0; t < nn; ++t) {
            const int nid = nb[t].nid;
            const int js = (nid == c) ? ip + 1 : g->cell_start[nid];
            const int je = g->cell_start[nid + 1];
            if (js >= je) continue;
            /* 预计算 wrap 修正后的 i 坐标（use_shift 路径） */
            const double xsh = xi0 + (shift ? nb[t].shx : 0.0);
            const double ysh = yi0 + (shift ? nb[t].shy : 0.0);
            const double zsh = zi0 + (shift ? nb[t].shz : 0.0);

            int jp = js;
#if NEO_HAVE_NEON
            if (shift) {
                const float64x2_t xiv = vdupq_n_f64(xsh);
                const float64x2_t yiv = vdupq_n_f64(ysh);
                const float64x2_t ziv = vdupq_n_f64(zsh);
                const float64x2_t c2v = vdupq_n_f64(c2);
                const float64x2_t epsv = vdupq_n_f64(eps2);
                const float64x2_t icv = vdupq_n_f64(ic2);
                const float64x2_t krv = vdupq_n_f64(kr * mi);
                const float64x2_t kav = vdupq_n_f64(ka * qi);
                const float64x2_t twov = vdupq_n_f64(2.0);
                const float64x2_t onev = vdupq_n_f64(1.0);
                const float64x2_t halfv = vdupq_n_f64(-0.5);
                float64x2_t accx = vdupq_n_f64(0.0), accy = vdupq_n_f64(0.0), accz = vdupq_n_f64(0.0);
                for (; jp + 1 < je; jp += 2) {
                    float64x2_t xj = vld1q_f64(sx + jp);
                    float64x2_t yj = vld1q_f64(sy + jp);
                    float64x2_t zj = vld1q_f64(sz + jp);
                    float64x2_t dx = vsubq_f64(xiv, xj);
                    float64x2_t dy = vsubq_f64(yiv, yj);
                    float64x2_t dz = vsubq_f64(ziv, zj);
                    float64x2_t r2 = vmlaq_f64(vmlaq_f64(vmulq_f64(dx, dx), dy, dy), dz, dz);
                    uint64x2_t mask = vcltq_f64(r2, c2v);
                    if (!(vgetq_lane_u64(mask, 0) | vgetq_lane_u64(mask, 1))) continue;
                    float64x2_t mj = vld1q_f64(sm + jp);
                    float64x2_t qj = vld1q_f64(sq + jp);
                    /* cp = (ki==kj) ? 1.0 : -0.5 (标量比较，避免跨 lane 宽度问题) */
                    int32_t e0 = (ki == sk[jp]) ? -1 : 0;
                    int32_t e1 = (ki == sk[jp + 1]) ? -1 : 0;
                    int64x2_t eq64 = vcombine_s64(vdup_n_s64(e0), vdup_n_s64(e1));
                    float64x2_t cpv = vbslq_f64(vreinterpretq_u64_s64(eq64), onev, halfv);
                    float64x2_t A = vmulq_f64(krv, mj);
                    float64x2_t B = vmulq_f64(vmulq_f64(kav, qj), cpv);
                    float64x2_t d = vaddq_f64(r2, epsv);
                    float64x2_t id2 = vrecpeq_f64(d);
                    id2 = vmulq_f64(id2, vsubq_f64(twov, vmulq_f64(d, id2)));
                    id2 = vmulq_f64(id2, vsubq_f64(twov, vmulq_f64(d, id2)));
                    id2 = vmulq_f64(id2, vsubq_f64(twov, vmulq_f64(d, id2)));
                    float64x2_t id4 = vmulq_f64(id2, id2);
                    float64x2_t s = vsubq_f64(onev, vmulq_f64(r2, icv));
                    float64x2_t s2 = vmulq_f64(s, s);
                    float64x2_t Q = vmulq_f64(A, id4);
                    float64x2_t R = vmulq_f64(B, id2);
                    float64x2_t P = vsubq_f64(Q, R);
                    float64x2_t phi = vmulq_f64(s2, P);
                    phi = vbslq_f64(mask, phi, vdupq_n_f64(0.0));
                    float64x2_t fr = vaddq_f64(
                        vmulq_f64(vmulq_f64(vdupq_n_f64(4.0 * ic2), s), P),
                        vmulq_f64(vmulq_f64(vmulq_f64(twov, s2), id2),
                                  vsubq_f64(vaddq_f64(Q, Q), R)));
                    /* 屏蔽非命中 lane（虽 r2>=? 不必要，但安全） */
                    float64x2_t mx = vbslq_f64(mask, dx, vdupq_n_f64(0.0));
                    float64x2_t my = vbslq_f64(mask, dy, vdupq_n_f64(0.0));
                    float64x2_t mz = vbslq_f64(mask, dz, vdupq_n_f64(0.0));
                    float64x2_t fxv = vmulq_f64(fr, mx);
                    float64x2_t fyv = vmulq_f64(fr, my);
                    float64x2_t fzv = vmulq_f64(fr, mz);
                    e += vgetq_lane_f64(phi, 0) + vgetq_lane_f64(phi, 1);
                    accx = vaddq_f64(accx, fxv);
                    accy = vaddq_f64(accy, fyv);
                    accz = vaddq_f64(accz, fzv);
                    fx[jp] -= vgetq_lane_f64(fxv, 0);
                    fy[jp] -= vgetq_lane_f64(fyv, 0);
                    fz[jp] -= vgetq_lane_f64(fzv, 0);
                    fx[jp + 1] -= vgetq_lane_f64(fxv, 1);
                    fy[jp + 1] -= vgetq_lane_f64(fyv, 1);
                    fz[jp + 1] -= vgetq_lane_f64(fzv, 1);
                }
                fix += vgetq_lane_f64(accx, 0) + vgetq_lane_f64(accx, 1);
                fiy += vgetq_lane_f64(accy, 0) + vgetq_lane_f64(accy, 1);
                fiz += vgetq_lane_f64(accz, 0) + vgetq_lane_f64(accz, 1);
            }
#endif
            /* 标量尾部 / 非 NEON / non-shift 路径 */
            for (; jp < je; ++jp) {
                double dx, dy, dz;
                if (shift) {
                    dx = xsh - sx[jp]; dy = ysh - sy[jp]; dz = zsh - sz[jp];
                } else {
                    dx = xi0 - sx[jp]; dy = yi0 - sy[jp]; dz = zi0 - sz[jp];
                    if (dx >= hL) dx -= L; else if (dx < -hL) dx += L;
                    if (dy >= hL) dy -= L; else if (dy < -hL) dy += L;
                    if (dz >= hL) dz -= L; else if (dz < -hL) dz += L;
                }
                double r2 = dx*dx + dy*dy + dz*dz;
                if (r2 >= c2) continue;
                double u = r2 * ic2, s = 1.0 - u, s2 = s * s;
                double id2 = 1.0 / (r2 + eps2), id4 = id2 * id2, id6 = id4 * id2;
                double cp = (ki == sk[jp]) ? 1.0 : -0.5;
                double A = kr * mi * sm[jp];
                double B = ka * qi * sq[jp] * cp;
                double phi = s2 * (A * id4 - B * id2);
                e += phi;
                double fr = (4.0 * s * ic2) * (A * id4 - B * id2)
                          + 2.0 * s2 * (2.0 * A * id6 - B * id4);
                double fxv = fr * dx, fyv = fr * dy, fzv = fr * dz;
                fix += fxv; fiy += fyv; fiz += fzv;
                fx[jp] -= fxv; fy[jp] -= fyv; fz[jp] -= fzv;
            }
        }
        fx[ip] += fix; fy[ip] += fiy; fz[ip] += fiz;
    }
    g->energy[tid] += e;
}

/* ================================================================
 *  持久线程池
 * ================================================================ */
#define NEO_MAX_T 16

typedef struct {
    pthread_t th;
    int started;
} PoolWorker;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv_go;
    pthread_cond_t cv_done;
    int inited;
    int nworkers;        /* = T - 1 */
    int gen;             /* generation 计数 */
    int done_count;
    const Ctx *ctx;
    int shutdown;
    PoolWorker w[NEO_MAX_T - 1];
} Pool;

static Pool g_pool = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv_go = PTHREAD_COND_INITIALIZER,
    .cv_done = PTHREAD_COND_INITIALIZER,
    .inited = 0, .nworkers = 0, .gen = 0, .done_count = 0, .ctx = NULL, .shutdown = 0
};

typedef struct { int tid; } WArg;
static WArg g_warg[NEO_MAX_T - 1];

static void *pool_worker(void *arg) {
    WArg *wa = (WArg *)arg;
    const int tid = wa->tid;
    int mygen = 0;
    for (;;) {
        pthread_mutex_lock(&g_pool.mu);
        while (g_pool.gen == mygen && !g_pool.shutdown)
            pthread_cond_wait(&g_pool.cv_go, &g_pool.mu);
        if (g_pool.shutdown) { pthread_mutex_unlock(&g_pool.mu); return NULL; }
        mygen = g_pool.gen;
        const Ctx *ctx = g_pool.ctx;
        pthread_mutex_unlock(&g_pool.mu);
        if (ctx != NULL) {
            /* 动态工作队列 */
            for (;;) {
                int idx = __atomic_fetch_add(&((Ctx *)ctx)->next_item[0], 1, __ATOMIC_RELAXED);
                if (idx >= ctx->nitems) break;
                run_item(ctx, tid, &ctx->items[idx]);
            }
        }
        pthread_mutex_lock(&g_pool.mu);
        g_pool.done_count++;
        if (g_pool.done_count >= g_pool.nworkers)
            pthread_cond_signal(&g_pool.cv_done);
        pthread_mutex_unlock(&g_pool.mu);
    }
}

static int pool_init(int nworkers) {
    if (g_pool.inited) return 0;
    pthread_mutex_lock(&g_pool.mu);
    int ok = 0;
    int created = 0;
    for (int i = 0; i < nworkers; ++i) {
        g_warg[i].tid = i + 1;
        if (pthread_create(&g_pool.w[i].th, NULL, pool_worker, &g_warg[i]) == 0) {
            g_pool.w[i].started = 1;
            created++;
        } else {
            g_pool.w[i].started = 0;
            break;
        }
    }
    g_pool.nworkers = created;
    g_pool.inited = 1;
    ok = created;
    pthread_mutex_unlock(&g_pool.mu);
    return ok;
}

/* ================================================================
 *  持久化工作区（grow-only）
 * ================================================================ */
typedef struct {
    int n; int cells; int nc; int T;
    int *cell_count, *cell_start, *orig, *skind;
    double *sx, *sy, *sz, *sm, *sq;
    int *lo, *hi;
    int *cell_id;            /* pass1 存每粒子 cell */
    Nbr *nbr;
    size_t nbr_cap;
    int *nbr_start;
    WorkItem *items;
    size_t items_cap;
    double *buf;
    size_t buf_cap;          /* 已分配的 buf 元素容量 (= T*3*nmax) */
    double *energy;
    int *next_item;
    size_t energy_cap;
} Scratch;

static Scratch g_sc = {0};

static int sc_ensure(Scratch *s, int n, int cells, int nc, int T) {
    int ok = 1;
    if (s->n < n) {
        ok &= (s->orig = (int *)realloc(s->orig, (size_t)n * sizeof(int))) != NULL;
        ok &= (s->skind = (int *)realloc(s->skind, (size_t)n * sizeof(int))) != NULL;
        ok &= (s->sx = (double *)realloc(s->sx, (size_t)n * sizeof(double))) != NULL;
        ok &= (s->sy = (double *)realloc(s->sy, (size_t)n * sizeof(double))) != NULL;
        ok &= (s->sz = (double *)realloc(s->sz, (size_t)n * sizeof(double))) != NULL;
        ok &= (s->sm = (double *)realloc(s->sm, (size_t)n * sizeof(double))) != NULL;
        ok &= (s->sq = (double *)realloc(s->sq, (size_t)n * sizeof(double))) != NULL;
        ok &= (s->cell_id = (int *)realloc(s->cell_id, (size_t)n * sizeof(int))) != NULL;
        if (ok) s->n = n;
    }
    if (s->cells < cells) {
        ok &= (s->cell_count = (int *)realloc(s->cell_count, (size_t)cells * sizeof(int))) != NULL;
        ok &= (s->cell_start = (int *)realloc(s->cell_start, ((size_t)cells + 1) * sizeof(int))) != NULL;
        ok &= (s->nbr_start = (int *)realloc(s->nbr_start, ((size_t)cells + 1) * sizeof(int))) != NULL;
        if (ok) s->cells = cells;
    }
    if (s->nc < nc) {
        ok &= (s->lo = (int *)realloc(s->lo, (size_t)nc * sizeof(int))) != NULL;
        ok &= (s->hi = (int *)realloc(s->hi, (size_t)nc * sizeof(int))) != NULL;
        if (ok) s->nc = nc;
    }
    size_t need_buf = (size_t)T * 3u * (size_t)n;
    if (s->buf_cap < need_buf) {
        ok &= (s->buf = (double *)realloc(s->buf, need_buf * sizeof(double))) != NULL;
        if (ok) s->buf_cap = need_buf;
    }
    if (s->energy_cap < (size_t)T) {
        ok &= (s->energy = (double *)realloc(s->energy, (size_t)T * sizeof(double))) != NULL;
        ok &= (s->next_item = (int *)realloc(s->next_item, (size_t)T * sizeof(int))) != NULL;
        if (ok) s->energy_cap = (size_t)T;
    }
    /* nbr / items 容量预算：nbr ≤ 27*cells（每 cell 最多 27 项），items ≤ n/NEO_CHUNK + n */
    size_t need_nbr = (size_t)27u * (size_t)cells + 64u;
    size_t need_it = (size_t)n + (size_t)n / NEO_CHUNK + 64u;
    if (s->nbr_cap < need_nbr) {
        ok &= (s->nbr = (Nbr *)realloc(s->nbr, need_nbr * sizeof(Nbr))) != NULL;
        if (ok) s->nbr_cap = need_nbr;
    }
    if (s->items_cap < need_it) {
        ok &= (s->items = (WorkItem *)realloc(s->items, need_it * sizeof(WorkItem))) != NULL;
        if (ok) s->items_cap = need_it;
    }
    return ok;
}

/* ================================================================
 *  主入口
 * ================================================================ */
static pthread_mutex_t g_entry_mu = PTHREAD_MUTEX_INITIALIZER;

double compute_short_range_forces(int32_t n, const Particle *particles,
                                  const SimParams *params, Force3D *out_forces) {
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL) return 0.0;

    const double L = params->box_len, cutoff = params->cutoff;
    const double cutoff2 = cutoff * cutoff, inv_c2 = 1.0 / cutoff2;
    const double half_L = 0.5 * L, eps2 = params->eps2;
    const double k_rep = params->k_rep, k_att = params->k_att;

    if (n <= 64) return brute_force(n, particles, params, out_forces);

    int nc = (int)(L / cutoff);
    if (nc < 1) nc = 1;
    if ((double)nc * nc * nc > 2.0e6) return brute_force(n, particles, params, out_forces);
    const int cells = nc * nc * nc;
    const double inv_cell = (double)nc / L;

    pthread_mutex_lock(&g_entry_mu);

    int T = 1;
    if (n >= 6000) {
        long cores = sysconf(_SC_NPROCESSORS_ONLN);
        if (cores < 1) cores = 4;
        T = (int)cores; if (T > 10) T = 10; if (T > NEO_MAX_T) T = NEO_MAX_T; if (T < 1) T = 1;
    }

    Scratch *s = &g_sc;
    if (!sc_ensure(s, n, cells, nc, T)) { pthread_mutex_unlock(&g_entry_mu); return brute_force(n, particles, params, out_forces); }

    /* ---- pass1：计数 + 记录 cell_id ---- */
    memset(s->cell_count, 0, (size_t)cells * sizeof(int));
    for (int k = 0; k < n; ++k) {
        int cx = coord(particles[k].x, inv_cell, nc);
        int cy = coord(particles[k].y, inv_cell, nc);
        int cz = coord(particles[k].z, inv_cell, nc);
        int cell = (cx * nc + cy) * nc + cz;
        s->cell_id[k] = cell;
        s->cell_count[cell]++;
    }
    s->cell_start[0] = 0;
    for (int c = 0; c < cells; ++c) s->cell_start[c + 1] = s->cell_start[c] + s->cell_count[c];
    for (int c = 0; c < cells; ++c) s->cell_count[c] = s->cell_start[c]; /* 游标 */

    /* ---- pass2：按 cell_id 放置（无需重算坐标） ---- */
    for (int k = 0; k < n; ++k) {
        int cell = s->cell_id[k];
        int pos = s->cell_count[cell]++;
        s->orig[pos] = k;
        s->sx[pos] = particles[k].x; s->sy[pos] = particles[k].y; s->sz[pos] = particles[k].z;
        s->sm[pos] = particles[k].mass; s->sq[pos] = particles[k].charge; s->skind[pos] = particles[k].kind;
    }

    for (int c = 0; c < nc; ++c) { s->lo[c] = (c + nc - 1) % nc; s->hi[c] = (c + 1) % nc; }

    Ctx g;
    g.n = n; g.nc = nc; g.cells = cells; g.T = T;
    g.cell_start = s->cell_start;
    g.sx = s->sx; g.sy = s->sy; g.sz = s->sz; g.sm = s->sm; g.sq = s->sq; g.skind = s->skind;
    g.lo = s->lo; g.hi = s->hi;
    if (nc == 1)      { g.offs[0] = 0; g.noff = 1; }
    else if (nc == 2) { g.offs[0] = 0; g.offs[1] = 1; g.noff = 2; }
    else              { g.offs[0] = -1; g.offs[1] = 0; g.offs[2] = 1; g.noff = 3; }
    g.L = L; g.half_L = half_L; g.cutoff2 = cutoff2; g.inv_c2 = inv_c2;
    g.eps2 = eps2; g.k_rep = k_rep; g.k_att = k_att;
    g.buf = s->buf; g.energy = s->energy;
    g.nbr = s->nbr; g.nbr_start = s->nbr_start;
    g.items = s->items; g.nitems = 0;
    g.use_shift = (nc >= 4) ? 1 : 0;
    g.next_item = s->next_item;

    /* ---- 构建邻居扁平表（每 cell） ---- */
    {
        const int nn2 = nc * nc;
        int nbr_pos = 0;
        for (int c = 0; c < cells; ++c) {
            s->nbr_start[c] = nbr_pos;
            int cx = c / nn2, rem = c % nn2, cy = rem / nc, cz = rem % nc;
            for (int a = 0; a < g.noff; ++a) {
                int ox = g.offs[a];
                int wx = (ox == -1) ? s->lo[cx] : (ox == 0 ? cx : s->hi[cx]);
                for (int b = 0; b < g.noff; ++b) {
                    int oy = g.offs[b];
                    int wy = (oy == -1) ? s->lo[cy] : (oy == 0 ? cy : s->hi[cy]);
                    for (int d = 0; d < g.noff; ++d) {
                        int oz = g.offs[d];
                        int wz = (oz == -1) ? s->lo[cz] : (oz == 0 ? cz : s->hi[cz]);
                        int nid = (wx * nc + wy) * nc + wz;
                        if (nid < c) continue;
                        double shx = 0.0, shy = 0.0, shz = 0.0;
                        if (g.use_shift) {
                            /* 环绕邻居：修正 ±L，使 dx = xi+sh - xj 落入 (-L/2, L/2) 等价区间 */
                            if (ox == 1 && wx == 0 && cx == nc - 1) shx = -L;
                            else if (ox == -1 && wx == nc - 1 && cx == 0) shx = L;
                            if (oy == 1 && wy == 0 && cy == nc - 1) shy = -L;
                            else if (oy == -1 && wy == nc - 1 && cy == 0) shy = L;
                            if (oz == 1 && wz == 0 && cz == nc - 1) shz = -L;
                            else if (oz == -1 && wz == nc - 1 && cz == 0) shz = L;
                        }
                        s->nbr[nbr_pos].nid = nid;
                        s->nbr[nbr_pos].shx = shx;
                        s->nbr[nbr_pos].shy = shy;
                        s->nbr[nbr_pos].shz = shz;
                        nbr_pos++;
                    }
                }
            }
        }
        s->nbr_start[cells] = nbr_pos;
    }

    /* ---- 构建 i-chunk 工作项（仅非空 cell） ---- */
    {
        int nit = 0;
        for (int c = 0; c < cells; ++c) {
            int beg = s->cell_start[c], end = s->cell_start[c + 1];
            if (beg == end) continue;
            for (int b = beg; b < end; b += NEO_CHUNK) {
                int e2 = b + NEO_CHUNK;
                if (e2 > end) e2 = end;
                s->items[nit].cell = c;
                s->items[nit].beg = b;
                s->items[nit].end = e2;
                nit++;
            }
        }
        g.nitems = nit;
    }

    /* ---- 每个线程清零自己的力缓冲切片 + energy ---- */
    for (int t = 0; t < T; ++t) {
        memset(s->buf + (size_t)t * 3 * (size_t)n, 0, (size_t)3 * (size_t)n * sizeof(double));
        s->energy[t] = 0.0;
    }
    __atomic_store_n(&s->next_item[0], 0, __ATOMIC_RELAXED);

    /* ---- 执行（持久线程池） ---- */
    int nworkers = T - 1;
    if (nworkers > 0) {
        if (!g_pool.inited) pool_init(nworkers);
    }
    int use_pool = (nworkers > 0 && g_pool.inited && g_pool.nworkers == nworkers);
    if (use_pool) {
        pthread_mutex_lock(&g_pool.mu);
        g_pool.ctx = &g;
        g_pool.done_count = 0;
        g_pool.gen++;
        pthread_cond_broadcast(&g_pool.cv_go);
        pthread_mutex_unlock(&g_pool.mu);
        /* 主线程（tid 0）也参与队列 */
        for (;;) {
            int idx = __atomic_fetch_add(&s->next_item[0], 1, __ATOMIC_RELAXED);
            if (idx >= g.nitems) break;
            run_item(&g, 0, &s->items[idx]);
        }
        pthread_mutex_lock(&g_pool.mu);
        while (g_pool.done_count < g_pool.nworkers) pthread_cond_wait(&g_pool.cv_done, &g_pool.mu);
        g_pool.ctx = NULL;
        pthread_mutex_unlock(&g_pool.mu);
    } else {
        /* 回退：单线程（或同步顺序执行全部项） */
        for (int idx = 0; idx < g.nitems; ++idx) run_item(&g, 0, &s->items[idx]);
    }

    /* ---- 归约 + 散射 ---- */
    double E = 0.0;
    for (int t = 0; t < T; ++t) E += s->energy[t];
    const int *orig = s->orig;
    const double *buf = s->buf;
    const size_t nn = (size_t)n;
    for (int k = 0; k < n; ++k) {
        double fx = 0.0, fy = 0.0, fz = 0.0;
        for (int t = 0; t < T; ++t) {
            const double *b = buf + (size_t)t * 3 * nn;
            fx += b[k]; fy += b[nn + k]; fz += b[2 * nn + k];
        }
        int o = orig[k];
        out_forces[o].fx = fx; out_forces[o].fy = fy; out_forces[o].fz = fz;
    }

    pthread_mutex_unlock(&g_entry_mu);
    return E;
}
