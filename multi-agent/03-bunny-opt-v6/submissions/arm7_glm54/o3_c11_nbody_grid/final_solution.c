#include "contract.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#define NB_NEON 1
#include <arm_neon.h>
#else
#define NB_NEON 0
#endif

/* ------------------------------------------------------------------ */
/* tunables                                                            */
/* ------------------------------------------------------------------ */
#define POOL_MAXT    64
#define PAR_N        2048        /* use the pool only for n >= this */
#define CAND_MAX     8192        /* max candidates for one i */
#define GRAIN_DIV    24.0        /* pair-task size = total cost / (div*T) */
#define JOB_SPIN_NS  50000LL     /* worker spin budget before parking */

typedef struct { int32_t c_lo, c_hi, lo, hi; } PairTask; /* c_lo..c_hi cells; if lo<hi, single-cell subrange of c_lo */
typedef struct { int32_t lo, hi; } RedTask;

/* job phase chain */
enum { PH_HIST = 0, PH_SCAT = 1, PH_PAIR = 2, PH_RED = 3, PH_DONE = 4 };
#define NPHASE 4

/* ------------------------------------------------------------------ */
/* job context                                                         */
/* ------------------------------------------------------------------ */
typedef struct {
    int32_t nc, nct, n, T;
    double inv_h, L, cutoff2, inv_rc2, four_over_rc2;
    double eps2, k_rep, k_att;
    const Particle *particles;
    Force3D *out;

    int32_t *cell_start;     /* nct+1 */
    int32_t *hist;           /* T*nct */
    int32_t *slot_cursor;    /* T*nct */
    int32_t *slot_lo, *slot_hi;
    double *sx, *sy, *sz, *sm, *sq;
    int32_t *sk, *sidx;
    double *tf;              /* T*n*3 */
    double *e_slot;          /* T */
    PairTask *ptask; int32_t nptask;
    RedTask *rtask; int32_t nrtask;

    _Atomic int32_t phase;
    _Atomic int32_t cursor[NPHASE];
    _Atomic int32_t done;
    _Atomic int32_t ntasks;
    _Atomic int32_t acked;
} Job;

/* ------------------------------------------------------------------ */
/* globals                                                             */
/* ------------------------------------------------------------------ */
static pthread_mutex_t g_mu  = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_pmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pcv = PTHREAD_COND_INITIALIZER;

static _Atomic(Job *) g_job = NULL;
static _Atomic int g_stop = 0;
static _Atomic int g_gen = 0;
static _Atomic int g_parked = 0;
static _Atomic long long g_leave = 0;
static int g_T = 0;
static int g_init_done = 0;
static pthread_t g_pool_th[POOL_MAXT];

static inline void cpu_relax(void)
{
#if NB_NEON
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("pause" ::: "memory");
#endif
}

static inline int32_t cell_of(const Job *j, double x, double y, double z)
{
    const int32_t nc = j->nc;
    int32_t ix = (int32_t)(x * j->inv_h);
    int32_t iy = (int32_t)(y * j->inv_h);
    int32_t iz = (int32_t)(z * j->inv_h);
    if (ix < 0) ix = 0; else if (ix >= nc) ix = nc - 1;
    if (iy < 0) iy = 0; else if (iy >= nc) iy = nc - 1;
    if (iz < 0) iz = 0; else if (iz >= nc) iz = nc - 1;
    return (ix * nc + iy) * nc + iz;
}

static const int8_t FWD_OX[13] = { -1,-1,-1,-1,-1,-1,-1,-1,-1, 0, 0, 0, 0 };
static const int8_t FWD_OY[13] = { -1,-1,-1, 0, 0, 0, 1, 1, 1,-1,-1,-1, 0 };
static const int8_t FWD_OZ[13] = { -1, 0, 1,-1, 0, 1,-1, 0, 1,-1, 0, 1,-1 };

static inline int32_t wrap_nb(int32_t x, int32_t nc, double *shift, double L)
{
    if (x < 0) { *shift = -L; return x + nc; }
    if (x >= nc) { *shift = L; return x - nc; }
    *shift = 0.0; return x;
}

/* ------------------------------------------------------------------ */
/* kernel: one i against compact candidate list                        */
/* ------------------------------------------------------------------ */
#if NB_NEON
static inline void pair_i(Job *j,
                          const int32_t *list, int nlist,
                          double xi, double yi, double zi,
                          double mi, double qi, int32_t ki,
                          double * __restrict tfp,
                          double *ofx, double *ofy, double *ofz, double *oE)
{
    const double * __restrict sx = j->sx, * __restrict sy = j->sy, * __restrict sz = j->sz;
    const double * __restrict sm = j->sm, * __restrict sq = j->sq;
    const int32_t * __restrict sk = j->sk;

    const float64x2_t vzero = vdupq_n_f64(0.0);
    const float64x2_t one   = vdupq_n_f64(1.0);
    const float64x2_t veps  = vdupq_n_f64(j->eps2);
    const float64x2_t vrc2  = vdupq_n_f64(j->inv_rc2);
    const float64x2_t vfour = vdupq_n_f64(j->four_over_rc2);
    const float64x2_t vtwo  = vdupq_n_f64(2.0);
    const float64x2_t vh3   = vdupq_n_f64(1.5);
    const float64x2_t vhalf = vdupq_n_f64(-0.5);
    const float64x2_t vkrep = vdupq_n_f64(j->k_rep * mi);
    const float64x2_t vkatt = vdupq_n_f64(j->k_att * qi);
    const float64x2_t vx    = vdupq_n_f64(xi);
    const float64x2_t vy    = vdupq_n_f64(yi);
    const float64x2_t vz    = vdupq_n_f64(zi);

    float64x2_t fx = vzero, fy = vzero, fz = vzero, vE = vzero;

    int k = 0;
    for (; k + 1 < nlist; k += 2) {
        const int32_t j0 = list[k], j1 = list[k + 1];
        float64x2_t vjx = vdupq_n_f64(sx[j1]); vjx = vsetq_lane_f64(sx[j0], vjx, 0);
        float64x2_t vjy = vdupq_n_f64(sy[j1]); vjy = vsetq_lane_f64(sy[j0], vjy, 0);
        float64x2_t vjz = vdupq_n_f64(sz[j1]); vjz = vsetq_lane_f64(sz[j0], vjz, 0);
        float64x2_t dx = vsubq_f64(vx, vjx);
        float64x2_t dy = vsubq_f64(vy, vjy);
        float64x2_t dz = vsubq_f64(vz, vjz);
        float64x2_t r2 = vmulq_f64(dx, dx);
        r2 = vfmaq_f64(r2, dy, dy);
        r2 = vfmaq_f64(r2, dz, dz);

        float64x2_t inv  = vdivq_f64(one, vaddq_f64(r2, veps));
        float64x2_t inv2 = vmulq_f64(inv, inv);
        float64x2_t sv   = vfmsq_f64(one, r2, vrc2);
        float64x2_t s2   = vmulq_f64(sv, sv);

        float64x2_t vm = vdupq_n_f64(sm[j1]); vm = vsetq_lane_f64(sm[j0], vm, 0);
        float64x2_t vq = vdupq_n_f64(sq[j1]); vq = vsetq_lane_f64(sq[j0], vq, 0);
        int32x2_t kj = vdup_n_s32(sk[j1]); kj = vset_lane_s32(sk[j0], kj, 0);
        int32x2_t eq   = vceq_s32(vdup_n_s32(ki), kj);
        uint32x2_t bit = vshr_n_u32(vreinterpret_u32_s32(eq), 31);
        float64x2_t cc = vfmaq_f64(vhalf, vcvtq_f64_u64(vmovl_u32(bit)), vh3);

        float64x2_t A  = vmulq_f64(vkrep, vm);
        float64x2_t B  = vmulq_f64(vmulq_f64(vkatt, vq), cc);

        float64x2_t tmp = vfmaq_f64(vnegq_f64(B), A, inv);
        float64x2_t t1  = vmulq_f64(tmp, inv);
        float64x2_t t2  = vmulq_f64(inv2, vfmaq_f64(vaddq_f64(tmp, tmp), B, one));
        float64x2_t fr  = vfmaq_f64(vmulq_f64(vmulq_f64(sv, t1), vfour),
                                    s2, vmulq_f64(vtwo, t2));

        vE = vfmaq_f64(vE, s2, t1);
        fx = vfmaq_f64(fx, fr, dx);
        fy = vfmaq_f64(fy, fr, dy);
        fz = vfmaq_f64(fz, fr, dz);

        const double fr0 = vgetq_lane_f64(fr, 0), fr1 = vgetq_lane_f64(fr, 1);
        const double dx0 = vgetq_lane_f64(dx, 0), dy0 = vgetq_lane_f64(dy, 0), dz0 = vgetq_lane_f64(dz, 0);
        const double dx1 = vgetq_lane_f64(dx, 1), dy1 = vgetq_lane_f64(dy, 1), dz1 = vgetq_lane_f64(dz, 1);
        double *t0 = &tfp[(size_t)j0 * 3u];
        t0[0] -= fr0 * dx0; t0[1] -= fr0 * dy0; t0[2] -= fr0 * dz0;
        double *t1p = &tfp[(size_t)j1 * 3u];
        t1p[0] -= fr1 * dx1; t1p[1] -= fr1 * dy1; t1p[2] -= fr1 * dz1;
    }
    if (k < nlist) {
        const int32_t j0 = list[k];
        const double dx = xi - sx[j0], dy = yi - sy[j0], dz = zi - sz[j0];
        const double r2 = dx*dx + dy*dy + dz*dz;
        const double inv = 1.0 / (r2 + j->eps2);
        const double inv2 = inv * inv;
        const double sv = 1.0 - r2 * j->inv_rc2;
        const double s2 = sv * sv;
        const double cp = (ki == sk[j0]) ? 1.0 : -0.5;
        const double A = j->k_rep * mi * sm[j0];
        const double B = j->k_att * qi * sq[j0] * cp;
        const double tmp = A * inv - B;
        const double t1 = tmp * inv;
        const double t2 = inv2 * (2.0 * tmp + B);
        const double fr = (sv * t1) * j->four_over_rc2 + s2 * (2.0 * t2);
        *oE += s2 * t1;
        *ofx += fr * dx; *ofy += fr * dy; *ofz += fr * dz;
        double *t0 = &tfp[(size_t)j0 * 3u];
        t0[0] -= fr * dx; t0[1] -= fr * dy; t0[2] -= fr * dz;
    }
    *oE += vaddvq_f64(vE);
    *ofx += vaddvq_f64(fx);
    *ofy += vaddvq_f64(fy);
    *ofz += vaddvq_f64(fz);
}
#else
static inline void pair_i(Job *j,
                          const int32_t *list, int nlist,
                          double xi, double yi, double zi,
                          double mi, double qi, int32_t ki,
                          double * __restrict tfp,
                          double *ofx, double *ofy, double *ofz, double *oE)
{
    const double * __restrict sx = j->sx, * __restrict sy = j->sy, * __restrict sz = j->sz;
    const double * __restrict sm = j->sm, * __restrict sq = j->sq;
    const int32_t * __restrict sk = j->sk;
    const double four = j->four_over_rc2, inv_rc2 = j->inv_rc2, eps2 = j->eps2;
    const double krep_mi = j->k_rep * mi, katt_qi = j->k_att * qi;
    double fx = 0.0, fy = 0.0, fz = 0.0, E = 0.0;
    for (int k = 0; k < nlist; ++k) {
        const int32_t j0 = list[k];
        const double dx = xi - sx[j0], dy = yi - sy[j0], dz = zi - sz[j0];
        const double r2 = dx*dx + dy*dy + dz*dz;
        const double inv = 1.0 / (r2 + eps2);
        const double inv2 = inv * inv;
        const double sv = 1.0 - r2 * inv_rc2;
        const double s2 = sv * sv;
        const double cp = (ki == sk[j0]) ? 1.0 : -0.5;
        const double A = krep_mi * sm[j0];
        const double B = katt_qi * sq[j0] * cp;
        const double tmp = A * inv - B;
        const double t1 = tmp * inv;
        const double t2 = inv2 * (2.0 * tmp + B);
        const double fr = (sv * t1) * four + s2 * (2.0 * t2);
        E += s2 * t1;
        fx += fr * dx; fy += fr * dy; fz += fr * dz;
        double *t0 = &tfp[(size_t)j0 * 3u];
        t0[0] -= fr * dx; t0[1] -= fr * dy; t0[2] -= fr * dz;
    }
    *oE += E; *ofx += fx; *ofy += fy; *ofz += fz;
}
#endif

/* candidate filter: append j in [js,je) with r2<rc2 */
static inline int cand_test(Job *j, int32_t js, int32_t je,
                            double xis, double yis, double zis, int32_t *out)
{
    const double * __restrict sx = j->sx, * __restrict sy = j->sy, * __restrict sz = j->sz;
    const double rc2 = j->cutoff2;
    int cnt = 0;
#if NB_NEON
    const float64x2_t vx = vdupq_n_f64(xis), vy = vdupq_n_f64(yis), vz = vdupq_n_f64(zis);
    const float64x2_t vrc = vdupq_n_f64(rc2);
    int32_t b = js;
    for (; b + 3 < je; b += 4) {
        float64x2_t dx0 = vsubq_f64(vx, vld1q_f64(&sx[b]));
        float64x2_t dy0 = vsubq_f64(vy, vld1q_f64(&sy[b]));
        float64x2_t dz0 = vsubq_f64(vz, vld1q_f64(&sz[b]));
        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0);
        r20 = vfmaq_f64(r20, dz0, dz0);
        float64x2_t dx1 = vsubq_f64(vx, vld1q_f64(&sx[b + 2]));
        float64x2_t dy1 = vsubq_f64(vy, vld1q_f64(&sy[b + 2]));
        float64x2_t dz1 = vsubq_f64(vz, vld1q_f64(&sz[b + 2]));
        float64x2_t r21 = vmulq_f64(dx1, dx1);
        r21 = vfmaq_f64(r21, dy1, dy1);
        r21 = vfmaq_f64(r21, dz1, dz1);
        uint64x2_t m0 = vcltq_f64(r20, vrc);
        uint64x2_t m1 = vcltq_f64(r21, vrc);
        uint32_t bits = (uint32_t)(vgetq_lane_u64(m0, 0) & 1u)
                      | ((uint32_t)(vgetq_lane_u64(m0, 1) & 1u) << 1)
                      | ((uint32_t)(vgetq_lane_u64(m1, 0) & 1u) << 2)
                      | ((uint32_t)(vgetq_lane_u64(m1, 1) & 1u) << 3);
        while (bits) {
            const int t = __builtin_ctz(bits);
            bits &= bits - 1;
            out[cnt++] = b + t;
        }
    }
    for (; b + 1 < je; b += 2) {
        float64x2_t dx = vsubq_f64(vx, vld1q_f64(&sx[b]));
        float64x2_t dy = vsubq_f64(vy, vld1q_f64(&sy[b]));
        float64x2_t dz = vsubq_f64(vz, vld1q_f64(&sz[b]));
        float64x2_t r2 = vmulq_f64(dx, dx);
        r2 = vfmaq_f64(r2, dy, dy);
        r2 = vfmaq_f64(r2, dz, dz);
        uint64x2_t m = vcltq_f64(r2, vrc);
        const uint64_t m0 = vgetq_lane_u64(m, 0), m1 = vgetq_lane_u64(m, 1);
        if (m0) out[cnt++] = b;
        if (m1) out[cnt++] = b + 1;
    }
    if (b < je) {
        double dx = xis - sx[b], dy = yis - sy[b], dz = zis - sz[b];
        if (dx*dx + dy*dy + dz*dz < rc2) out[cnt++] = b;
    }
#else
    for (int32_t b = js; b < je; ++b) {
        double dx = xis - sx[b], dy = yis - sy[b], dz = zis - sz[b];
        if (dx*dx + dy*dy + dz*dz < rc2) out[cnt++] = b;
    }
#endif
    return cnt;
}

/* candidate filter restricted to j > i (nc == 2 duality) */
static inline int cand_test_gt(Job *j, int32_t js, int32_t je, int32_t i,
                               double xis, double yis, double zis, int32_t *out)
{
    if (js <= i) js = i + 1;
    if (js >= je) return 0;
    return cand_test(j, js, je, xis, yis, zis, out);
}

/* run all i in [lo,hi) of cell c for this slot */
static void run_pair_range(Job *j, int32_t c, int32_t lo, int32_t hi,
                           int32_t *list, double * __restrict tfp,
                           double *oE, Force3D *out)
{
    const int32_t nc = j->nc;
    const int32_t iz = c % nc;
    const int32_t tt = c / nc;
    const int32_t iy = tt % nc;
    const int32_t ix = tt / nc;
    const double L = j->L;
    const int32_t cs0 = j->cell_start[c];
    const int half = (nc > 2);

    double eAcc = 0.0;
    for (int32_t i = lo; i < hi; ++i) {
        const double xi = j->sx[i], yi = j->sy[i], zi = j->sz[i];
        const double mi = j->sm[i], qi = j->sq[i];
        const int32_t ki = j->sk[i];
        double fx = 0.0, fy = 0.0, fz = 0.0, E = 0.0;

        if (half) {
            if (cs0 < i) {
                const int cnt = cand_test(j, cs0, i, xi, yi, zi, list);
                if (cnt > 0)
                    pair_i(j, list, cnt, xi, yi, zi, mi, qi, ki, tfp, &fx, &fy, &fz, &E);
            }
            for (int k = 0; k < 13; ++k) {
                double shx, shy, shz;
                const int32_t xn = wrap_nb(ix + FWD_OX[k], nc, &shx, L);
                const int32_t yn = wrap_nb(iy + FWD_OY[k], nc, &shy, L);
                const int32_t zn = wrap_nb(iz + FWD_OZ[k], nc, &shz, L);
                const int32_t nb = (xn * nc + yn) * nc + zn;
                const int32_t js = j->cell_start[nb], je = j->cell_start[nb + 1];
                if (js >= je) continue;
                const double xis = xi - shx, yis = yi - shy, zis = zi - shz;
                const int cnt = cand_test(j, js, je, xis, yis, zis, list);
                if (cnt > 0)
                    pair_i(j, list, cnt, xis, yis, zis, mi, qi, ki, tfp, &fx, &fy, &fz, &E);
            }
        } else {
            /* nc == 2: minimum image may flip across same-cell faces; visit all
               27 images and keep each unordered pair once when j > i. */
            for (int ox = -1; ox <= 1; ++ox) {
                double shx; const int32_t xn = wrap_nb(ix + ox, nc, &shx, L);
                for (int oy = -1; oy <= 1; ++oy) {
                    double shy; const int32_t yn = wrap_nb(iy + oy, nc, &shy, L);
                    for (int oz = -1; oz <= 1; ++oz) {
                        double shz; const int32_t zn = wrap_nb(iz + oz, nc, &shz, L);
                        const int32_t nb = (xn * nc + yn) * nc + zn;
                        const int32_t js = j->cell_start[nb], je = j->cell_start[nb + 1];
                        if (js >= je) continue;
                        const double xis = xi - shx, yis = yi - shy, zis = zi - shz;
                        const int cnt = cand_test_gt(j, js, je, i, xis, yis, zis, list);
                        if (cnt > 0)
                            pair_i(j, list, cnt, xis, yis, zis, mi, qi, ki, tfp, &fx, &fy, &fz, &E);
                    }
                }
            }
        }
        eAcc += E;
        const int32_t o = j->sidx[i];
        out[o].fx = fx; out[o].fy = fy; out[o].fz = fz;
    }
    *oE += eAcc;
}

/* ------------------------------------------------------------------ */
/* shared work loop: pull tasks of the current phase                    */
/* ------------------------------------------------------------------ */
static inline int32_t phase_ntasks(const Job *j, int32_t ph)
{
    switch (ph) {
        case PH_HIST: return j->T;
        case PH_SCAT: return j->T;
        case PH_PAIR: return j->nptask;
        case PH_RED:  return j->nrtask;
        default: return 0;
    }
}


/* build pair & reduction task lists (uses cell_start; called serially by master) */
static int build_tasks(Job *j)
{
    const int32_t nct = j->nct, T = j->T, n = j->n;
    const int32_t *cell_start = j->cell_start;
    double total = 0.0;
    for (int32_t c = 0; c < nct; ++c) {
        const int32_t m = cell_start[c + 1] - cell_start[c];
        if (m > 0) total += (double)m * (27.0 * (double)m + 65.0);
    }
    double target = total / (GRAIN_DIV * (double)T);
    if (target < 1.0) target = 1.0;

    int64_t cap = 0;
    for (int32_t c = 0; c < nct; ++c) {
        const int32_t m = cell_start[c + 1] - cell_start[c];
        if (m <= 0) continue;
        const double unit = 27.0 * (double)m + 65.0;
        const double cost = (double)m * unit;
        int32_t nt = (cost > target) ? (int32_t)(cost / target + 1.0) : 1;
        if (nt < 1) nt = 1;
        cap += nt;
    }
    if (cap < 1) cap = 1;
    PairTask *pt = (PairTask *)malloc(sizeof(PairTask) * (size_t)cap);
    if (!pt) return 0;
    int32_t np = 0;
    int32_t grp_lo = -1;
    double grp_cost = 0.0;
    for (int32_t c = 0; c < nct; ++c) {
        const int32_t m0 = cell_start[c], m1 = cell_start[c + 1];
        const int32_t m = m1 - m0;
        if (m <= 0) continue;
        const double unit = 27.0 * (double)m + 65.0;
        const double cost = (double)m * unit;
        if (cost <= target) {
            if (grp_lo < 0) { grp_lo = c; grp_cost = 0.0; }
            grp_cost += cost;
            if (grp_cost >= target) {
                pt[np].c_lo = grp_lo; pt[np].c_hi = c + 1;
                pt[np].lo = 0; pt[np].hi = 0; ++np;
                grp_lo = -1; grp_cost = 0.0;
            }
            continue;
        }
        if (grp_lo >= 0 && grp_lo < c) {
            pt[np].c_lo = grp_lo; pt[np].c_hi = c;
            pt[np].lo = 0; pt[np].hi = 0; ++np;
        }
        grp_lo = -1; grp_cost = 0.0;
        int32_t chunk = (int32_t)(target / unit);
        if (chunk < 1) chunk = 1;
        for (int32_t lo = m0; lo < m1; lo += chunk) {
            int32_t hi = lo + chunk; if (hi > m1) hi = m1;
            pt[np].c_lo = c; pt[np].c_hi = c + 1;
            pt[np].lo = lo; pt[np].hi = hi; ++np;
        }
    }
    if (grp_lo >= 0) {
        pt[np].c_lo = grp_lo; pt[np].c_hi = nct;
        pt[np].lo = 0; pt[np].hi = 0; ++np;
    }
    j->ptask = pt; j->nptask = np;

    const int32_t nrt = (T > 1) ? (T * 4) : 1;
    RedTask *rt = (RedTask *)malloc(sizeof(RedTask) * (size_t)nrt);
    if (!rt) return 0;
    for (int32_t r = 0; r < nrt; ++r) {
        rt[r].lo = (int32_t)((int64_t)n * r / nrt);
        rt[r].hi = (int32_t)((int64_t)n * (r + 1) / nrt);
    }
    j->rtask = rt; j->nrtask = nrt;
    return 1;
}

static void work_loop(Job *j, int slot, int32_t *list, int is_master)
{
    const int32_t n = j->n;
    double *tfp = j->tf + (size_t)slot * (size_t)n * 3u;
    double eAcc = 0.0;

    for (;;) {
        const int32_t ph = atomic_load_explicit(&j->phase, memory_order_acquire);
        if (ph == PH_DONE) break;

        const int32_t nt = phase_ntasks(j, ph);
        if (nt > 0) {
            const int32_t idx = atomic_fetch_add_explicit(&j->cursor[ph], 1, memory_order_relaxed);
            if (atomic_load_explicit(&j->phase, memory_order_acquire) != ph)
                continue;
            if (idx < nt) {
                switch (ph) {
                case PH_HIST: {
                    const int32_t lo = j->slot_lo[idx], hi = j->slot_hi[idx];
                    int32_t *row = j->hist + (size_t)idx * (size_t)j->nct;
                    for (int32_t i = lo; i < hi; ++i) {
                        const int32_t c = cell_of(j, j->particles[i].x, j->particles[i].y, j->particles[i].z);
                        row[c]++;
                    }
                    break;
                }
                case PH_SCAT: {
                    const int32_t lo = j->slot_lo[idx], hi = j->slot_hi[idx];
                    int32_t *cur = j->slot_cursor + (size_t)idx * (size_t)j->nct;
                    for (int32_t i = lo; i < hi; ++i) {
                        const Particle *p = &j->particles[i];
                        const int32_t c = cell_of(j, p->x, p->y, p->z);
                        const int32_t dst = cur[c]++;
                        j->sx[dst] = p->x; j->sy[dst] = p->y; j->sz[dst] = p->z;
                        j->sm[dst] = p->mass; j->sq[dst] = p->charge;
                        j->sk[dst] = p->kind; j->sidx[dst] = i;
                    }
                    break;
                }
                case PH_PAIR: {
                    const PairTask *t = &j->ptask[idx];
                    double e = 0.0;
                    if (t->lo < t->hi) {
                        run_pair_range(j, t->c_lo, t->lo, t->hi, list, tfp, &e, j->out);
                    } else {
                        for (int32_t c = t->c_lo; c < t->c_hi; ++c) {
                            const int32_t a0 = j->cell_start[c], a1 = j->cell_start[c + 1];
                            if (a0 < a1)
                                run_pair_range(j, c, a0, a1, list, tfp, &e, j->out);
                        }
                    }
                    eAcc += e;
                    break;
                }
                case PH_RED: {
                    const RedTask *t = &j->rtask[idx];
                    const int32_t T = j->T;
                    for (int32_t p = t->lo; p < t->hi; ++p) {
                        double ax = 0.0, ay = 0.0, az = 0.0;
                        for (int32_t s = 0; s < T; ++s) {
                            const double *tp = &j->tf[((size_t)s * (size_t)n + (size_t)p) * 3u];
                            ax += tp[0]; ay += tp[1]; az += tp[2];
                        }
                        const int32_t o = j->sidx[p];
                        j->out[o].fx += ax;
                        j->out[o].fy += ay;
                        j->out[o].fz += az;
                    }
                    break;
                }
                default: break;
                }
                atomic_fetch_add_explicit(&j->done, 1, memory_order_release);
                continue;
            }
        }
        if (is_master) {
            const int32_t ndone = atomic_load_explicit(&j->done, memory_order_acquire);
            if (ndone >= nt) {
                if (ph == PH_HIST) {
                    /* serial prefix over cells (O(nct*T)) */
                    const int32_t nct = j->nct, T = j->T;
                    int32_t *cell_start = j->cell_start;
                    int32_t *hist = j->hist;
                    int32_t *rowcur = j->slot_cursor;
                    int32_t acc = 0;
                    for (int32_t c = 0; c < nct; ++c) {
                        cell_start[c] = acc;
                        int32_t off = acc;
                        for (int32_t t = 0; t < T; ++t) {
                            rowcur[(size_t)t * (size_t)nct + (size_t)c] = off;
                            const int32_t h = hist[(size_t)t * (size_t)nct + (size_t)c];
                            off += h;
                        }
                        acc = off;
                    }
                    cell_start[nct] = acc;
                }
                if (ph == PH_SCAT) {
                    if (!build_tasks(j)) { atomic_store_explicit(&j->phase, PH_DONE, memory_order_release); break; }
                }
                const int32_t next = ph + 1;
                if (next == NPHASE) { atomic_store_explicit(&j->phase, PH_DONE, memory_order_release); break; }
                atomic_store_explicit(&j->cursor[next], 0, memory_order_relaxed);
                atomic_store_explicit(&j->done, 0, memory_order_relaxed);
                atomic_store_explicit(&j->phase, next, memory_order_release);
                continue;
            }
            cpu_relax();
        } else {
            cpu_relax();
        }
    }
    if (is_master) j->e_slot[0] = eAcc;
    else j->e_slot[slot] = eAcc;
}

/* ------------------------------------------------------------------ */
/* worker thread                                                        */
/* ------------------------------------------------------------------ */
static void *worker_main(void *arg)
{
    const int slot = (int)(intptr_t)arg;
    int32_t *list = (int32_t *)malloc(sizeof(int32_t) * CAND_MAX);
    if (!list) return NULL;
    int last_gen = 0;

    for (;;) {
        if (atomic_load_explicit(&g_stop, memory_order_acquire)) break;
        const int gen = atomic_load_explicit(&g_gen, memory_order_acquire);
        if (gen == last_gen) {
            /* idle: spin, then park */
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const int64_t deadline = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec + JOB_SPIN_NS;
            for (;;) {
                if (atomic_load_explicit(&g_stop, memory_order_acquire)) goto out;
                if (atomic_load_explicit(&g_gen, memory_order_acquire) != last_gen) break;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                const int64_t nw = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
                if (nw >= deadline) {
                    pthread_mutex_lock(&g_pmu);
                    atomic_store_explicit(&g_parked, 1, memory_order_relaxed);
                    while (atomic_load_explicit(&g_gen, memory_order_acquire) == last_gen &&
                           !atomic_load_explicit(&g_stop, memory_order_acquire))
                        pthread_cond_wait(&g_pcv, &g_pmu);
                    pthread_mutex_unlock(&g_pmu);
                    break;
                }
                cpu_relax();
            }
            continue;
        }
        last_gen = gen;
        Job *j = atomic_load_explicit(&g_job, memory_order_acquire);
        if (j != NULL && slot < j->T) {
            work_loop(j, slot, list, 0);
            atomic_fetch_add_explicit(&j->acked, 1, memory_order_release);
        }
    }
out:
    free(list);
    return NULL;
}

static void pool_init(void)
{
    if (g_init_done) return;
    g_init_done = 1;
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    int T = (nproc > 0) ? (int)nproc : 1;
    if (T > POOL_MAXT) T = POOL_MAXT;
    g_T = T;
    atomic_store_explicit(&g_gen, 0, memory_order_relaxed);
    atomic_store_explicit(&g_leave, 0, memory_order_relaxed);
    atomic_store_explicit(&g_parked, 0, memory_order_relaxed);
    for (int t = 1; t < T; ++t) {
        if (pthread_create(&g_pool_th[t], NULL, worker_main, (void *)(intptr_t)t) != 0)
            g_pool_th[t] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* O(n^2) fallback                                                      */
/* ------------------------------------------------------------------ */
static double fallback_on2(int32_t n, const Particle *p, const SimParams *prm, Force3D *out)
{
    for (int32_t i = 0; i < n; ++i) { out[i].fx = 0.0; out[i].fy = 0.0; out[i].fz = 0.0; }
    const double L = prm->box_len, hl = 0.5 * L, rc2 = prm->cutoff * prm->cutoff;
    double E = 0.0;
    for (int32_t i = 0; i < n; ++i)
        for (int32_t j = i + 1; j < n; ++j) {
            double dx = p[i].x - p[j].x, dy = p[i].y - p[j].y, dz = p[i].z - p[j].z;
            if (dx >= hl) dx -= L; else if (dx < -hl) dx += L;
            if (dy >= hl) dy -= L; else if (dy < -hl) dy += L;
            if (dz >= hl) dz -= L; else if (dz < -hl) dz += L;
            double r2 = dx*dx + dy*dy + dz*dz;
            if (r2 >= rc2) continue;
            double st = 1.0 - r2 / rc2, s2 = st * st;
            double inv_d2 = 1.0 / (r2 + prm->eps2), inv_d4 = inv_d2 * inv_d2, inv_d6 = inv_d4 * inv_d2;
            double c = (p[i].kind == p[j].kind) ? 1.0 : -0.5;
            double A = prm->k_rep * p[i].mass * p[j].mass;
            double B = prm->k_att * p[i].charge * p[j].charge * c;
            E += s2 * (A * inv_d4 - B * inv_d2);
            double fr = (4.0 * st / rc2) * (A * inv_d4 - B * inv_d2) + 2.0 * s2 * (2.0 * A * inv_d6 - B * inv_d4);
            double fx = fr * dx, fy = fr * dy, fz = fr * dz;
            out[i].fx -= fx; out[i].fy -= fy; out[i].fz -= fz;
            out[j].fx += fx; out[j].fy += fy; out[j].fz += fz;
        }
    return E;
}

/* ------------------------------------------------------------------ */
/* driver                                                              */
/* ------------------------------------------------------------------ */
double compute_short_range_forces(int32_t n, const Particle *particles,
                                  const SimParams *params, Force3D *out_forces)
{
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL) return 0.0;

    pthread_mutex_lock(&g_mu);

    const double L = params->box_len;
    const double cutoff = params->cutoff;

    int32_t nc = (int32_t)floor(L / cutoff);
    int32_t ncap = (int32_t)cbrt((double)n);
    if (ncap < 2) ncap = 2;
    if (nc > ncap) nc = ncap;
    if (nc < 2) nc = 2;
    const int32_t nct = nc * nc * nc;

    const int use_pool = (n >= PAR_N);
    if (use_pool) pool_init();

    int32_t T = use_pool ? g_T : 1;
    if (T < 1) T = 1;

    const size_t nsz = (size_t)n;
    const size_t nctsz = (size_t)nct;
    int32_t *cell_start = (int32_t *)calloc(nctsz + 1u, sizeof(int32_t));
    int32_t *hist       = (int32_t *)calloc((size_t)T * nctsz, sizeof(int32_t));
    int32_t *rowcur     = (int32_t *)malloc((size_t)T * nctsz * sizeof(int32_t));
    double  *sx = (double *)malloc(nsz * sizeof(double));
    double  *sy = (double *)malloc(nsz * sizeof(double));
    double  *sz = (double *)malloc(nsz * sizeof(double));
    double  *sm = (double *)malloc(nsz * sizeof(double));
    double  *sq = (double *)malloc(nsz * sizeof(double));
    int32_t *sk   = (int32_t *)malloc(nsz * sizeof(int32_t));
    int32_t *sidx = (int32_t *)malloc(nsz * sizeof(int32_t));
    double  *tf = (double *)calloc((size_t)T * nsz * 3u, sizeof(double));
    double  *e_slot = (double *)calloc((size_t)T, sizeof(double));
    int32_t *plo = (int32_t *)malloc((size_t)(T + 1) * sizeof(int32_t));

    if (!cell_start || !hist || !rowcur || !sx || !sy || !sz || !sm || !sq ||
        !sk || !sidx || !tf || !e_slot || !plo) {
        free(cell_start); free(hist); free(rowcur); free(sx); free(sy); free(sz);
        free(sm); free(sq); free(sk); free(sidx); free(tf); free(e_slot);
        free(plo);
        pthread_mutex_unlock(&g_mu);
        return fallback_on2(n, particles, params, out_forces);
    }

    static Job j_static;
    Job *j = &j_static;
    memset(j, 0, sizeof *j);
    j->nc = nc; j->nct = nct; j->n = n; j->T = T;
    j->inv_h = (double)nc / L; j->L = L;
    j->cutoff2 = cutoff * cutoff;
    j->inv_rc2 = 1.0 / j->cutoff2; j->four_over_rc2 = 4.0 * j->inv_rc2;
    j->eps2 = params->eps2; j->k_rep = params->k_rep; j->k_att = params->k_att;
    j->particles = particles; j->out = out_forces;
    j->cell_start = cell_start; j->hist = hist;
    j->slot_cursor = rowcur;
    j->sx = sx; j->sy = sy; j->sz = sz; j->sm = sm; j->sq = sq; j->sk = sk; j->sidx = sidx;
    j->tf = tf; j->e_slot = e_slot;
    j->slot_lo = plo; j->slot_hi = plo + 1;

    for (int32_t t = 0; t <= T; ++t) plo[t] = (int32_t)((int64_t)n * t / T);

    int32_t *list = (int32_t *)malloc(sizeof(int32_t) * CAND_MAX);
    if (!list) goto oom;

    double E = 0.0;
    if (T == 1) {
        /* serial path: same phases executed directly */
        for (int32_t c = 0; c < nct; ++c) cell_start[c] = 0;
        for (int32_t i = 0; i < n; ++i)
            cell_start[cell_of(j, particles[i].x, particles[i].y, particles[i].z) + 1]++;
        for (int32_t c = 1; c <= nct; ++c) cell_start[c] += cell_start[c - 1];
        for (int32_t c = 0; c < nct; ++c)
            rowcur[c] = cell_start[c];
        for (int32_t i = 0; i < n; ++i) {
            const Particle *p = &particles[i];
            const int32_t c = cell_of(j, p->x, p->y, p->z);
            const int32_t dst = rowcur[c]++;
            sx[dst] = p->x; sy[dst] = p->y; sz[dst] = p->z;
            sm[dst] = p->mass; sq[dst] = p->charge;
            sk[dst] = p->kind; sidx[dst] = i;
        }
        if (!build_tasks(j)) { free(list); goto oom; }
        double e = 0.0;
        for (int32_t i = 0; i < j->nptask; ++i) {
            const PairTask *t = &j->ptask[i];
            if (t->lo < t->hi) {
                run_pair_range(j, t->c_lo, t->lo, t->hi, list, j->tf, &e, j->out);
            } else {
                for (int32_t c = t->c_lo; c < t->c_hi; ++c) {
                    const int32_t a0 = j->cell_start[c], a1 = j->cell_start[c + 1];
                    if (a0 < a1)
                        run_pair_range(j, c, a0, a1, list, j->tf, &e, j->out);
                }
            }
        }
        j->e_slot[0] = e;
        for (int32_t r = 0; r < j->nrtask; ++r) {
            const RedTask *t = &j->rtask[r];
            for (int32_t p = t->lo; p < t->hi; ++p) {
                const int32_t o = j->sidx[p];
                const double *tp = &j->tf[(size_t)p * 3u];
                j->out[o].fx += tp[0];
                j->out[o].fy += tp[1];
                j->out[o].fz += tp[2];
            }
        }
        E = j->e_slot[0];
    } else {
        for (int32_t c = 0; c < nct + 1; ++c) cell_start[c] = 0;
        for (int32_t t = 0; t < T; ++t) e_slot[t] = 0.0;
        for (int32_t ph = 0; ph < NPHASE; ++ph)
            atomic_store_explicit(&j->cursor[ph], 0, memory_order_relaxed);
        atomic_store_explicit(&j->done, 0, memory_order_relaxed);
        atomic_store_explicit(&j->acked, 0, memory_order_relaxed);
        atomic_store_explicit(&j->phase, PH_HIST, memory_order_relaxed);
        atomic_store_explicit(&g_job, j, memory_order_release);
        atomic_fetch_add_explicit(&g_gen, 1, memory_order_release);
        if (atomic_load_explicit(&g_parked, memory_order_relaxed)) {
            pthread_mutex_lock(&g_pmu);
            pthread_cond_broadcast(&g_pcv);
            pthread_mutex_unlock(&g_pmu);
        }

        work_loop(j, 0, list, 1);

        while (atomic_load_explicit(&j->acked, memory_order_acquire) < g_T - 1)
            cpu_relax();
        atomic_store_explicit(&g_job, NULL, memory_order_release);
        for (int32_t t = 0; t < T; ++t) E += j->e_slot[t];
    }
    free(list);

    free(j->ptask); free(j->rtask);
    free(cell_start); free(hist); free(rowcur);
    free(sx); free(sy); free(sz); free(sm); free(sq);
    free(sk); free(sidx); free(tf); free(e_slot); free(plo);
    pthread_mutex_unlock(&g_mu);
    return E;

oom:
    free(cell_start); free(hist); free(rowcur);
    free(sx); free(sy); free(sz); free(sm); free(sq);
    free(sk); free(sidx); free(tf); free(e_slot); free(plo);
    pthread_mutex_unlock(&g_mu);
    return fallback_on2(n, particles, params, out_forces);
}
