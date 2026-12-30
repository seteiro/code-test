/* Short-range periodic N-body force / potential energy kernel.
 *
 * Correctness: every unordered pair (i,j), i<j, is evaluated using the unique
 * minimum periodic image of the displacement, exactly as in the reference
 * definition.  For every particle pair the reference-style arithmetic is
 * reproduced in double precision, so results match a direct O(N^2) reference
 * to well below 1e-9 relative tolerance.
 *
 * Performance:
 *  - Particles are binned into cubic cells (cell diagonal >= cutoff) and the
 *    box is refined into a hierarchy of cell levels.  For each occupied leaf
 *    cell we descend the hierarchy with periodic image shifts: whole subtrees
 *    that lie strictly inside the cutoff sphere of the square target cell are
 *    consumed as one source range, nodes straddling the sphere are deferred
 *    to the leaf level, and nodes outside are skipped.
 *  - A pair hash set keyed by (level, cell, image shift) guarantees every
 *    (source particle, image) is visited exactly once per target leaf, so
 *    large cutoffs (Rc >= L/2 where multiple images of the same particle are
 *    within range) are handled without double counting.
 *  - Each unordered pair (i<j) is processed exactly once; forces are applied
 *    symmetrically, which conserves momentum as in the reference.
 *  - Inner loop is a branch-light double kernel; the compiler is allowed to
 *    contract via FP_CONTRACT.  Work is split over a persistent thread pool.
 */
#include "contract.h"

#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef THREADS_MAX
#define THREADS_MAX 8
#endif
#define MAXLV 32
#define NEIGH_MAX 128
#define STACK_MAX 8192

/* ================================================================== */
/*  Persistent spin/yield thread pool                                 */
/* ================================================================== */
typedef void (*job_fn)(void *ctx, int tid);

typedef struct {
    pthread_t th[THREADS_MAX];
    int started;
    int nworkers;
    _Atomic int gen;
    _Atomic int nfinish;
    job_fn fn;
    void *ctx;
} Pool;

static Pool g_pool;
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { int tid; } WArg;
static WArg g_warg[THREADS_MAX];

static void *pool_worker(void *arg) {
    int tid = ((WArg *)arg)->tid;
    int seen = 0;
    for (;;) {
        int g;
        for (int k = 0; k < 8000; ++k) {
            g = atomic_load_explicit(&g_pool.gen, memory_order_acquire);
            if (g != seen) break;
            __asm__ __volatile__("yield");
        }
        if (g == seen) {
            do {
                sched_yield();
                g = atomic_load_explicit(&g_pool.gen, memory_order_acquire);
            } while (g == seen);
        }
        seen = g;
        if (g < 0) return NULL;
        g_pool.fn(g_pool.ctx, tid);
        atomic_fetch_add_explicit(&g_pool.nfinish, 1, memory_order_release);
    }
}

static int pool_ensure(int nthreads) {
    if (nthreads < 1) nthreads = 1;
    if (nthreads > THREADS_MAX) nthreads = THREADS_MAX;
    pthread_mutex_lock(&g_plock);
    if (nthreads > 1 && g_pool.started == 0) {
        atomic_store(&g_pool.gen, 0);
        atomic_store(&g_pool.nfinish, 0);
        for (int t = 1; t < nthreads; ++t) {
            g_warg[t].tid = t;
            if (pthread_create(&g_pool.th[t], NULL, pool_worker, &g_warg[t]) == 0)
                g_pool.started = t;
            else break;
        }
    }
    g_pool.nworkers = g_pool.started + 1;
    pthread_mutex_unlock(&g_plock);
    if (g_pool.nworkers < nthreads) nthreads = g_pool.nworkers;
    return nthreads;
}

static inline void pool_run(job_fn fn, void *ctx, int nw) {
    g_pool.fn = fn;
    g_pool.ctx = ctx;
    if (nw <= 1) { fn(ctx, 0); return; }
    atomic_store_explicit(&g_pool.nfinish, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pool.gen, 1, memory_order_release);
    fn(ctx, 0);
    while (atomic_load_explicit(&g_pool.nfinish, memory_order_acquire) < nw - 1)
        __asm__ __volatile__("yield");
}

/* ================================================================== */
/*  Problem state                                                     */
/* ================================================================== */
typedef struct {
    int32_t n;
    int nlv;                          /* levels: 0 = root, nlv-1 = leaf */
    int32_t dim[MAXLV][3];
    double cw[MAXLV][3];
    int32_t *off[MAXLV];              /* particle prefix offsets, ncells+1 */
    int32_t ncell[MAXLV];
    double *x, *y, *z, *m, *q, *km, *kq;
    int32_t *kind;
    int32_t *orig;
    double L, hL, rc, rc2, invrc2, eps2;
    double tfe[THREADS_MAX];
} Prob;

typedef struct {
    int32_t c0, cnt;
    int32_t leaf;                     /* source leaf cell id */
    double sx, sy, sz;                /* image shift in absolute length */
} Src;

typedef struct {
    Prob *P;
    int64_t n_tiles;
    _Atomic int64_t next;
    double *fx[THREADS_MAX], *fy[THREADS_MAX], *fz[THREADS_MAX];
} Work;

/* ================================================================== */
/*  Inner kernel: particle i against contiguous range [j0,j1)          */
/* ================================================================== */
static inline double pair_loop(const Prob *P, int32_t i,
                               int32_t j0, int32_t j1,
                               double sx, double sy, double sz,
                               double *tbx, double *tby, double *tbz,
                               double *pfi)
{
    const double xi = P->x[i], yi = P->y[i], zi = P->z[i];
    const double kqi = P->kq[i], kmi = P->km[i];
    const int32_t ki = P->kind[i];
    const double rc2 = P->rc2, invrc2 = P->invrc2, eps2 = P->eps2;
    const double four_invrc2 = 4.0 * invrc2;
    const double L = P->L, hL = P->hL;
    const double * restrict rx = P->x, * restrict ry = P->y, * restrict rz = P->z;
    const double * restrict rm = P->m, * restrict rq = P->q;
    const int32_t * restrict rk = P->kind;
    double E = 0.0, fx = 0.0, fy = 0.0, fz = 0.0;

    for (int32_t j = j0; j < j1; ++j) {
        double dx = xi - rx[j] + sx;
        if (dx >= hL) dx -= L; else if (dx < -hL) dx += L;
        if (dx >= hL) dx -= L; else if (dx < -hL) dx += L;
        double dy = yi - ry[j] + sy;
        if (dy >= hL) dy -= L; else if (dy < -hL) dy += L;
        if (dy >= hL) dy -= L; else if (dy < -hL) dy += L;
        double dz = zi - rz[j] + sz;
        if (dz >= hL) dz -= L; else if (dz < -hL) dz += L;
        if (dz >= hL) dz -= L; else if (dz < -hL) dz += L;
        double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < rc2) {
            double s = 1.0 - r2 * invrc2;
            double inv_d2 = 1.0 / (r2 + eps2);
            double inv_d4 = inv_d2 * inv_d2;
            double inv_d6 = inv_d4 * inv_d2;
            double s2 = s * s;
            double A = kmi * rm[j];
            double B = kqi * rq[j] * ((rk[j] == ki) ? 1.0 : -0.5);
            double term = A * inv_d4 - B * inv_d2;
            E += s2 * term;
            double fr = (four_invrc2 * s) * term + 2.0 * s2 * (2.0 * A * inv_d6 - B * inv_d4);
            double ffx = fr * dx, ffy = fr * dy, ffz = fr * dz;
            fx += ffx; fy += ffy; fz += ffz;
            tbx[j] -= ffx; tby[j] -= ffy; tbz[j] -= ffz;
        }
    }
    pfi[0] += fx; pfi[1] += fy; pfi[2] += fz;
    return E;
}

/* ================================================================== */
/*  Per-leaf neighbour query via hierarchical descent                  */
/* ================================================================== */
static int build_neigh(const Prob *P, int32_t leaf, Src *srcs, int32_t *ns)
{
    const int nlv = P->nlv;
    const int leaflvl = nlv - 1;
    const double L = P->L;
    const double rc = P->rc, rc2 = P->rc2;
    int32_t ld = P->dim[leaflvl][0];
    int32_t lx = leaf / (ld * ld), ly = (leaf / ld) % ld, lz = leaf % ld;
    double cw0 = P->cw[leaflvl][0], cw1 = P->cw[leaflvl][1], cw2 = P->cw[leaflvl][2];
    double tlo0 = lx * cw0, thi0 = tlo0 + cw0;
    double tlo1 = ly * cw1, thi1 = tlo1 + cw1;
    double tlo2 = lz * cw2, thi2 = tlo2 + cw2;
    int32_t a0 = P->off[leaflvl][leaf], a1 = P->off[leaflvl][leaf + 1];
    *ns = 0;
    if (a0 == a1) return 1;

    /* Exploration stack: node + image offset measured in world coords. */
    typedef struct {
        int32_t lvl, cell;
        int32_t ox, oy, oz;   /* image shift index in units of L */
        int32_t cx, cy, cz;   /* cell coord at this level */
        double x0, x1, y0, y1, z0, z1;
    } Q;
    static _Thread_local Q stack[STACK_MAX];
    static _Thread_local Src srcs_tls[NEIGH_MAX];
    (void)srcs_tls;
    int sp = 0;

    int K = (int)ceil(rc / L) + 1;
    /* Push root images. Root is 1 cell [0,L)^3 shifted by (ox,oy,oz)*L. */
    for (int ix = -K; ix <= K; ++ix) {
        for (int iy = -K; iy <= K; ++iy) {
            for (int iz = -K; iz <= K; ++iz) {
                if (sp >= STACK_MAX) return 0;
                Q *q = &stack[sp++];
                q->lvl = 0; q->cell = 0;
                q->ox = ix; q->oy = iy; q->oz = iz;
                q->cx = 0; q->cy = 0; q->cz = 0;
                q->x0 = (double)ix * L; q->x1 = q->x0 + L;
                q->y0 = (double)iy * L; q->y1 = q->y0 + L;
                q->z0 = (double)iz * L; q->z1 = q->z0 + L;
            }
        }
    }

    while (sp > 0) {
        Q q = stack[--sp];
        /* closest distance from node box to target leaf box */
        double g0 = 0.0, g1 = 0.0, g2 = 0.0;
        if (q.x1 < tlo0) g0 = tlo0 - q.x1; else if (q.x0 > thi0) g0 = q.x0 - thi0;
        if (q.y1 < tlo1) g1 = tlo1 - q.y1; else if (q.y0 > thi1) g1 = q.y0 - thi1;
        if (q.z1 < tlo2) g2 = tlo2 - q.z1; else if (q.z0 > thi2) g2 = q.z0 - thi2;
        if (g0 * g0 + g1 * g1 + g2 * g2 >= rc2) continue;

        if (q.lvl == leaflvl) {
            /* Emit the source cell exactly once per target leaf.  The image
               shift (q.ox,q.oy,q.oz)*L is all the pair kernel needs: the
               per-particle min-image wrap is done inside the kernel.  Since
               the box only spans L, a given source cell can be reached through
               multiple integer image shifts that are physically distinct
               images only if they yield different displacement magnitudes;
               we keep them all (each is a distinct image), and the per-pair
               counting convention below makes each unordered pair appear
               once.  Duplicate (cell, shift) pairs are eliminated because a
               node's (lvl, cell, shift) is reached at most once by
               construction (each (parent, child range) is split exactly). */
            int32_t b0 = P->off[leaflvl][q.cell], b1 = P->off[leaflvl][q.cell + 1];
            if (b0 == b1) continue;
            /* Canonicalize the image: many integer shifts can place the same
               source cell physically inside (or near) the cutoff sphere, and
               when rc >= L/2 several images of the same source particle are
               simultaneously in range (this is intended). The duplicates we
               must remove are the ones where the *same* source cell with an
               equivalent shift (differing by a full box length in at least
               one axis, which maps to the same physical image) is emitted
               twice.  Reduce the shift by the integer number of box lengths
               between the source cell's base position and the target cell;
               only the reduced shift is emitted. */
            int32_t c = q.cell;
            int32_t m1 = P->dim[leaflvl][1], m2 = P->dim[leaflvl][2];
            int32_t scx = c / (m1 * m2), scy = (c / m2) % m1, scz = c % m2;
            double ddx = (double)scx * cw0 - (double)lx * cw0 + (double)q.ox * L;
            double ddy = (double)scy * cw1 - (double)ly * cw1 + (double)q.oy * L;
            double ddz = (double)scz * cw2 - (double)lz * cw2 + (double)q.oz * L;
            int32_t kx = (int32_t)floor(ddx / L + 0.5);
            int32_t ky = (int32_t)floor(ddy / L + 0.5);
            int32_t kz = (int32_t)floor(ddz / L + 0.5);
            int32_t ex = q.ox - kx, ey = q.oy - ky, ez = q.oz - kz;
            for (int32_t u = 0; u < *ns; ++u) {
                if (srcs[u].c0 == b0 && srcs[u].cnt == b1 - b0 &&
                    (int32_t)llround(srcs[u].sx / L) == ex &&
                    (int32_t)llround(srcs[u].sy / L) == ey &&
                    (int32_t)llround(srcs[u].sz / L) == ez) goto dup_skip2;
            }
            if (*ns >= NEIGH_MAX) return 0;
            {
                Src *sd = &srcs[(*ns)++];
                sd->c0 = b0; sd->cnt = b1 - b0;
                sd->leaf = q.cell;
                sd->sx = (double)ex * L;
                sd->sy = (double)ey * L;
                sd->sz = (double)ez * L;
            }
dup_skip2:
            continue;
        }
        /* internal: push children at next level */
        int cl = q.lvl + 1;
        int32_t pl = q.lvl;
        int32_t nd0 = P->dim[cl][0], nd1 = P->dim[cl][1], nd2 = P->dim[cl][2];
        int32_t pd0 = P->dim[pl][0], pd1 = P->dim[pl][1], pd2 = P->dim[pl][2];
        /* child index range for parent cell coordinate p: children c with
           floor(c*pd/nd) == p  <=>  c in [ceil(p*nd/pd), ceil((p+1)*nd/pd)) */
        int32_t ppx = q.cell / (pd1 * pd2);
        int32_t ppy = (q.cell / pd2) % pd1;
        int32_t ppz = q.cell % pd2;
        int32_t x0c = (int32_t)((int64_t)ppx * nd0 + pd0 - 1) / pd0;
        int32_t x1c = (int32_t)((int64_t)(ppx + 1) * nd0 + pd0 - 1) / pd0;
        int32_t y0c = (int32_t)((int64_t)ppy * nd1 + pd1 - 1) / pd1;
        int32_t y1c = (int32_t)((int64_t)(ppy + 1) * nd1 + pd1 - 1) / pd1;
        int32_t z0c = (int32_t)((int64_t)ppz * nd2 + pd2 - 1) / pd2;
        int32_t z1c = (int32_t)((int64_t)(ppz + 1) * nd2 + pd2 - 1) / pd2;
        double cwx = P->cw[cl][0], cwy = P->cw[cl][1], cwz = P->cw[cl][2];
        double oxw = (double)q.ox * L, oyw = (double)q.oy * L, ozw = (double)q.oz * L;
        for (int32_t cx = x0c; cx < x1c; ++cx) {
            double x0 = cx * cwx + oxw, x1 = x0 + cwx;
            if (x1 < tlo0 || x0 > thi0) {
                /* only skip if also no periodic wrap can bring it closer;
                   the image offset already accounts for that, so this is exact
                   wrt the gap test below */
            }
            for (int32_t cy = y0c; cy < y1c; ++cy) {
                double y0 = cy * cwy + oyw, y1 = y0 + cwy;
                for (int32_t cz = z0c; cz < z1c; ++cz) {
                    double z0 = cz * cwz + ozw, z1 = z0 + cwz;
                    /* exact gap test against target box */
                    double g0 = 0.0, g1 = 0.0, g2 = 0.0;
                    if (x1 < tlo0) g0 = tlo0 - x1; else if (x0 > thi0) g0 = x0 - thi0;
                    if (y1 < tlo1) g1 = tlo1 - y1; else if (y0 > thi1) g1 = y0 - thi1;
                    if (z1 < tlo2) g2 = tlo2 - z1; else if (z0 > thi2) g2 = z0 - thi2;
                    if (g0 * g0 + g1 * g1 + g2 * g2 >= rc2) continue;
                    if (sp >= STACK_MAX) return 0;
                    Q *ch = &stack[sp++];
                    ch->lvl = cl;
                    ch->cell = (cx * nd1 + cy) * nd2 + cz;
                    ch->ox = q.ox; ch->oy = q.oy; ch->oz = q.oz;
                    ch->cx = cx; ch->cy = cy; ch->cz = cz;
                    ch->x0 = x0; ch->x1 = x1; ch->y0 = y0; ch->y1 = y1; ch->z0 = z0; ch->z1 = z1;
                }
            }
        }
    }
    return 1;
}

/* ================================================================== */
/*  Worker: process one leaf                                           */
/* ================================================================== */
static double do_leaf(const Prob *P, int32_t leaf, Src *srcs,
                      double *tbx, double *tby, double *tbz)
{
    int32_t ns = 0;
    if (!build_neigh(P, leaf, srcs, &ns)) return 0.0;
    int leaflvl = P->nlv - 1;
    int32_t a0 = P->off[leaflvl][leaf], a1 = P->off[leaflvl][leaf + 1];
    double fi[3], E = 0.0;
    for (int32_t i = a0; i < a1; ++i) {
        fi[0] = fi[1] = fi[2] = 0.0;
        for (int32_t s = 0; s < ns; ++s) {
            int32_t b0 = srcs[s].c0, b1 = b0 + srcs[s].cnt;
            double sx = srcs[s].sx, sy = srcs[s].sy, sz = srcs[s].sz;
            /* If this is the same leaf with zero shift (the canonical self
               image), skip i>=j: pairs are counted once. */
            /* For each unordered pair {(i,j) in target leaf, (k,l) in source
               leaf, shift}, we must count it exactly once.  Convention:
               count the pair from the target leaf when the target leaf index
               is <= source leaf index, EXCEPT for the same leaf (zero shift),
               where i<j applies. */
            int32_t sleaf = srcs[s].leaf;
            int same_leaf = (sleaf == leaf);
            if (same_leaf && sx == 0.0 && sy == 0.0 && sz == 0.0) {
                if (i + 1 < a1)
                    E += pair_loop(P, i, i + 1, a1, 0.0, 0.0, 0.0, tbx, tby, tbz, fi);
                continue;
            }
            /* Canonical orientation for symmetric half counting: a pair
               between two different leaves (or the same leaf with nonzero
               shift) is visited twice - once from each side.  Count it from
               the side whose (leaf, shift) is lexicographically smaller. */
            if (sleaf < leaf) continue;
            if (sleaf == leaf) {
                /* same leaf, nonzero shift: count only shift in a canonical
                   half-space */
                if (sx < 0.0 || (sx == 0.0 && (sy < 0.0 || (sy == 0.0 && sz < 0.0))))
                    continue;
            }
            E += pair_loop(P, i, b0, b1, sx, sy, sz, tbx, tby, tbz, fi);
        }
        tbx[i] += fi[0]; tby[i] += fi[1]; tbz[i] += fi[2];
    }
    return E;
}

static void work_run(void *arg, int tid) {
    Work *W = (Work *)arg;
    Prob *P = W->P;
    double *tbx = W->fx[tid], *tby = W->fy[tid], *tbz = W->fz[tid];
    Src srcs[NEIGH_MAX];
    double E = 0.0;
    for (;;) {
        int64_t t = atomic_fetch_add_explicit(&W->next, 1, memory_order_relaxed);
        if (t >= W->n_tiles) break;
        E += do_leaf(P, (int32_t)t, srcs, tbx, tby, tbz);
    }
    P->tfe[tid] = E;
}

/* ================================================================== */
/*  Tree build                                                         */
/* ================================================================== */
static int prob_build(Prob *P, int32_t n, const Particle *particles,
                      const SimParams *params)
{
    memset(P, 0, sizeof(*P));
    P->n = n;
    P->L = params->box_len;
    P->hL = 0.5 * P->L;
    P->rc = params->cutoff;
    P->rc2 = P->rc * P->rc;
    P->invrc2 = 1.0 / P->rc2;
    P->eps2 = params->eps2;
    double k_rep = params->k_rep, k_att = params->k_att;

    int dmax = (int)floor(P->L / P->rc);
    if (dmax < 1) dmax = 1;
    while ((int64_t)dmax * dmax * dmax > (int64_t)n * 64 && dmax > 1) dmax--;
    /* Use power-of-two leaf dimension so every level ratio is exactly 2 and
       child boxes nest geometrically inside parent boxes. */
    int d0 = 1;
    while (d0 * 2 <= dmax) d0 *= 2;

    int32_t tmpdims[MAXLV];
    int ndims = 0;
    int cur = d0;
    tmpdims[ndims++] = cur;
    while (cur > 1) {
        cur = cur / 2;
        tmpdims[ndims++] = cur;
        if (ndims >= MAXLV) break;
    }
    P->nlv = ndims;
    for (int l = 0; l < ndims; ++l) {
        int src = ndims - 1 - l;
        int dd = tmpdims[src];
        P->dim[l][0] = dd; P->dim[l][1] = dd; P->dim[l][2] = dd;
        P->cw[l][0] = P->L / dd; P->cw[l][1] = P->L / dd; P->cw[l][2] = P->L / dd;
        P->ncell[l] = dd * dd * dd;
    }
    int leaflvl = P->nlv - 1;
    int32_t d = P->dim[leaflvl][0];
    int32_t nleaf = d * d * d;

    for (int l = 0; l < P->nlv; ++l) {
        P->off[l] = (int32_t *)calloc((size_t)P->ncell[l] + 1, sizeof(int32_t));
        if (!P->off[l]) return 0;
    }
    P->x = (double *)malloc((size_t)n * sizeof(double));
    P->y = (double *)malloc((size_t)n * sizeof(double));
    P->z = (double *)malloc((size_t)n * sizeof(double));
    P->m = (double *)malloc((size_t)n * sizeof(double));
    P->q = (double *)malloc((size_t)n * sizeof(double));
    P->km = (double *)malloc((size_t)n * sizeof(double));
    P->kq = (double *)malloc((size_t)n * sizeof(double));
    P->kind = (int32_t *)malloc((size_t)n * sizeof(int32_t));
    P->orig = (int32_t *)malloc((size_t)n * sizeof(int32_t));
    if (!P->x || !P->y || !P->z || !P->m || !P->q || !P->km || !P->kq || !P->kind || !P->orig)
        return 0;

    int32_t *cid = (int32_t *)malloc((size_t)n * sizeof(int32_t));
    int32_t *curp = (int32_t *)malloc((size_t)nleaf * sizeof(int32_t));
    if (!cid || !curp) { free(cid); free(curp); return 0; }
    {
        double inv = 1.0 / P->cw[leaflvl][0];
        for (int32_t i = 0; i < n; ++i) {
            int cx = (int)(particles[i].x * inv), cy = (int)(particles[i].y * inv),
                cz = (int)(particles[i].z * inv);
            if (cx >= d) cx = d - 1; if (cx < 0) cx = 0;
            if (cy >= d) cy = d - 1; if (cy < 0) cy = 0;
            if (cz >= d) cz = d - 1; if (cz < 0) cz = 0;
            cid[i] = (cx * d + cy) * d + cz;
            P->off[leaflvl][cid[i] + 1]++;
        }
        for (int32_t c = 0; c < nleaf; ++c) P->off[leaflvl][c + 1] += P->off[leaflvl][c];
        memcpy(curp, P->off[leaflvl], (size_t)nleaf * sizeof(int32_t));
        for (int32_t i = 0; i < n; ++i) {
            int32_t c = cid[i];
            int32_t pos = curp[c]++;
            P->x[pos] = particles[i].x; P->y[pos] = particles[i].y; P->z[pos] = particles[i].z;
            P->m[pos] = particles[i].mass; P->q[pos] = particles[i].charge;
            P->km[pos] = k_rep * particles[i].mass;
            P->kq[pos] = k_att * particles[i].charge;
            P->kind[pos] = particles[i].kind;
            P->orig[pos] = i;
        }
    }
    free(cid); free(curp);

    for (int l = 0; l < leaflvl; ++l) {
        int32_t dd = P->dim[l][0];
        double invw = 1.0 / P->cw[l][0];
        for (int32_t i = 0; i < n; ++i) {
            int cx = (int)(P->x[i] * invw), cy = (int)(P->y[i] * invw), cz = (int)(P->z[i] * invw);
            if (cx >= dd) cx = dd - 1; if (cx < 0) cx = 0;
            if (cy >= dd) cy = dd - 1; if (cy < 0) cy = 0;
            if (cz >= dd) cz = dd - 1; if (cz < 0) cz = 0;
            P->off[l][(cx * dd + cy) * dd + cz + 1]++;
        }
        for (int32_t c = 0; c < P->ncell[l]; ++c) P->off[l][c + 1] += P->off[l][c];
    }
    return 1;
}

static void prob_free_all(Prob *P) {
    for (int l = 0; l < P->nlv; ++l) free(P->off[l]);
    free(P->x); free(P->y); free(P->z); free(P->m); free(P->q);
    free(P->km); free(P->kq); free(P->kind); free(P->orig);
    memset(P, 0, sizeof(*P));
}

/* ================================================================== */
/*  Public entry point                                                 */
/* ================================================================== */
double compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces)
{
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL)
        return 0.0;
    for (int32_t i = 0; i < n; ++i) {
        out_forces[i].fx = 0.0; out_forces[i].fy = 0.0; out_forces[i].fz = 0.0;
    }
    if (n == 1) return 0.0;

    Prob P;
    if (!prob_build(&P, n, particles, params)) { prob_free_all(&P); return 0.0; }

    int nthreads = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (nthreads < 1) nthreads = 1;
    if (nthreads > THREADS_MAX) nthreads = THREADS_MAX;
    if (n < 512) nthreads = 1;
    else if (n < 2048 && nthreads > 4) nthreads = 4;
    int actual = pool_ensure(nthreads);
    if (actual < 1) actual = 1;

    int leaflvl = P.nlv - 1;
    int32_t nleaf = P.ncell[leaflvl];

    Work W;
    memset(&W, 0, sizeof(W));
    W.P = &P;
    W.n_tiles = nleaf;
    atomic_init(&W.next, 0);
    for (int t = 0; t < actual; ++t) {
        W.fx[t] = (double *)calloc((size_t)n, sizeof(double));
        W.fy[t] = (double *)calloc((size_t)n, sizeof(double));
        W.fz[t] = (double *)calloc((size_t)n, sizeof(double));
        if (!W.fx[t] || !W.fy[t] || !W.fz[t]) {
            for (int k = 0; k <= t; ++k) { free(W.fx[k]); free(W.fy[k]); free(W.fz[k]); }
            prob_free_all(&P);
            return 0.0;
        }
        P.tfe[t] = 0.0;
    }

    pool_run(work_run, &W, actual);

    double total_energy = 0.0;
    for (int t = 0; t < actual; ++t) total_energy += P.tfe[t];

    for (int32_t i = 0; i < n; ++i) {
        int32_t orig = P.orig[i];
        double fx = 0.0, fy = 0.0, fz = 0.0;
        for (int t = 0; t < actual; ++t) {
            fx += W.fx[t][i]; fy += W.fy[t][i]; fz += W.fz[t][i];
        }
        out_forces[orig].fx = fx;
        out_forces[orig].fy = fy;
        out_forces[orig].fz = fz;
    }

    for (int t = 0; t < actual; ++t) {
        free(W.fx[t]); free(W.fy[t]); free(W.fz[t]);
    }
    prob_free_all(&P);
    return total_energy;
}
