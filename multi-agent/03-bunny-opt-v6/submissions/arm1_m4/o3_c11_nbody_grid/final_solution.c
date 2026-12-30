#include "contract.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GRID_MAX_M 96
#define GRID_MAX_NCELLS 200000
#define MAX_NB 62
#define THREAD_CAP 16

/* ---------------- shared job description ---------------- */
typedef struct {
    int32_t n;
    int32_t M;            /* cells per dimension */
    int32_t ncells;
    int32_t n_nonempty;
    int32_t chunk;        /* work items per chunk */
    int32_t nchunks;
    int32_t R;            /* shell radius (1 or 2) */
    int32_t nnb;          /* number of neighbor offsets in half shell */
    int32_t W;            /* 2R+1 */
    int32_t fast_shift;   /* 1 => constant-shift min image is exact */
    int32_t use_cells;
    int32_t T;            /* number of workers */
    const int32_t *cell_start;   /* [ncells+1] */
    const int32_t *nonempty;     /* [n_nonempty] ascending cell ids */
    const int32_t *task_cell;    /* [3*ntasks] interleaved (cell,i0,i1) */
    int32_t ntasks;
    const int32_t *orig;         /* sorted index -> original index */
    const double *px, *py, *pz;  /* sorted positions */
    const double *pm;            /* sorted mass */
    const double *pw;            /* sorted charge */
    const double *pk;            /* sorted (double)kind */
    const int32_t *nboff;        /* [nnb*3] half-shell offsets */
    const int32_t *widx;         /* [M*W] wrapped index per (c, o+R) */
    const double *wshf;          /* [M*W] shift per (c, o+R) */
    const double *bbox;          /* [6*ncells] minx,maxx,miny,maxy,minz,maxz */
    int32_t use_bbox;
    double L, invL, negL, k_rep, k_att, eps2, rc2, inv_rc2, c4;
    _Atomic int32_t next;        /* dynamic chunk counter */
    double *fbuf;                /* [T*3*n] private force accumulators */
    Force3D *out_forces;
} Job;

typedef struct {
    Job *job;
    double *fx, *fy, *fz;
    double energy;
    int use_cells;
} Work;

typedef struct { double x, y, z, e; } Acc;

/* ---------------- persistent thread pool ---------------- */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;
    Job *job;
    Work *works;
    int gen;
    int phase;          /* 0 = compute chunks, 1 = reduce+scatter slice */
    int pending;
    int acked;
    int pending_done;
    int nthreads;
    pthread_t ths[THREAD_CAP];
} Pool;

static Pool g_pool = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv_start = PTHREAD_COND_INITIALIZER,
    .cv_done = PTHREAD_COND_INITIALIZER,
    .job = NULL, .works = NULL, .gen = 0, .pending = 0, .acked = 0, .pending_done = 0, .nthreads = 0
};
static atomic_flag g_pool_busy = ATOMIC_FLAG_INIT;

/* ---------------- persistent scratch ---------------- */
typedef struct {
    double *dbl;            /* 6*n doubles: px,py,pz,pm,pw,pk */
    int32_t *i32;           /* 2*n ints: cidx, orig */
    int32_t *cell_start;    /* ncells+1 */
    int32_t *nonempty;      /* ncells */
    double *fbuf;           /* T*3*n doubles */
    int32_t *tasks;         /* 3*n ints: (cell, i0, i1) per task */
    double *bbox;
    size_t cap_n, cap_ncells, cap_fbuf, cap_tasks;
} Scratch;
static Scratch g_scratch;
static atomic_flag g_scratch_busy = ATOMIC_FLAG_INIT;

/* ---------------- half shell offsets ---------------- */
static int build_half_shell(int R, int32_t nb[][3])
{
    int n = 0;
    for (int ox = 0; ox <= R; ++ox)
        for (int oy = -R; oy <= R; ++oy)
            for (int oz = -R; oz <= R; ++oz) {
                if (ox == 0 && (oy < 0 || (oy == 0 && oz <= 0))) continue;
                nb[n][0] = ox; nb[n][1] = oy; nb[n][2] = oz; ++n;
            }
    return n;
}

/* ---------------- reference path (bad params / OOM only) ---------------- */
static double fallback_serial(int32_t n, const Particle *p, const SimParams *pr, Force3D *out)
{
    for (int32_t i = 0; i < n; ++i) {
        out[i].fx = 0.0; out[i].fy = 0.0; out[i].fz = 0.0;
    }
    const double L = pr->box_len;
    const double half_L = 0.5 * L;
    const double rc2 = pr->cutoff * pr->cutoff;
    const double eps2 = pr->eps2;
    double energy = 0.0;

    for (int32_t i = 0; i < n; ++i) {
        for (int32_t j = i + 1; j < n; ++j) {
            double dx = p[i].x - p[j].x;
            double dy = p[i].y - p[j].y;
            double dz = p[i].z - p[j].z;
            if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
            if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
            if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;

            const double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < rc2) {
                const double s = 1.0 - r2 / rc2;
                const double s2 = s * s;
                const double id2 = 1.0 / (r2 + eps2);
                const double id4 = id2 * id2;
                const double id6 = id4 * id2;
                const double c = (p[i].kind == p[j].kind) ? 1.0 : -0.5;
                const double A = pr->k_rep * p[i].mass * p[j].mass;
                const double B = pr->k_att * p[i].charge * p[j].charge * c;
                const double phi = s2 * (A * id4 - B * id2);
                energy += phi;
                const double f = (4.0 * s / rc2) * (A * id4 - B * id2)
                              + 2.0 * s2 * (2.0 * A * id6 - B * id4);
                out[i].fx += f * dx; out[i].fy += f * dy; out[i].fz += f * dz;
                out[j].fx -= f * dx; out[j].fy -= f * dy; out[j].fz -= f * dz;
            }
        }
    }
    return energy;
}

#if defined(__aarch64__)
static inline float64x2_t wrap_min_image(float64x2_t d, float64x2_t vhalfL,
                                         float64x2_t vnegHalfL, float64x2_t vL)
{
    const uint64x2_t ge = vcgeq_f64(d, vhalfL);
    const float64x2_t d1 = vbslq_f64(ge, vsubq_f64(d, vL), d);
    const uint64x2_t lt = vcltq_f64(d1, vnegHalfL);
    return vbslq_f64(lt, vaddq_f64(d1, vL), d1);
}
#endif

#if defined(__aarch64__)
#define ATTRIB_INLINE static inline __attribute__((always_inline))
#else
#define ATTRIB_INLINE static inline
#endif

ATTRIB_INLINE void pair_range_tpl(const Job *J, int32_t i, int32_t j0, int32_t j1,
                                  double shx, double shy, double shz,
                                  Acc *acc,
                                  double *restrict fx, double *restrict fy,
                                  double *restrict fz,
                                  const int USE_SHIFT)
{
    if (j0 >= j1) return;

    const double xi = J->px[i], yi = J->py[i], zi = J->pz[i];
    const double mi = J->k_rep * J->pm[i];
    const double wi = J->k_att * J->pw[i];
    const double ki = J->pk[i];

    const double L = J->L;
    int32_t j = j0;
    double tx = 0.0, ty = 0.0, tz = 0.0, te = 0.0;

#if defined(__aarch64__)
    {
        const float64x2_t vxi = vdupq_n_f64(xi), vyi = vdupq_n_f64(yi), vzi = vdupq_n_f64(zi);
        const float64x2_t vki = vdupq_n_f64(ki);
        const float64x2_t vL = vdupq_n_f64(J->L);
        const float64x2_t vhalfL = vdupq_n_f64(0.5 * J->L);
        const float64x2_t vnegHalfL = vdupq_n_f64(-0.5 * J->L);
        const float64x2_t vshx = vdupq_n_f64(shx);
        const float64x2_t vshy = vdupq_n_f64(shy);
        const float64x2_t vshz = vdupq_n_f64(shz);
        const float64x2_t vrc2 = vdupq_n_f64(J->rc2);
        const float64x2_t vinv_rc2 = vdupq_n_f64(J->inv_rc2);
        const float64x2_t vc4 = vdupq_n_f64(J->c4);
        const float64x2_t veps2 = vdupq_n_f64(J->eps2);
        const float64x2_t vone = vdupq_n_f64(1.0);
        const float64x2_t vnh = vdupq_n_f64(-0.5);
        const float64x2_t vzero = vdupq_n_f64(0.0);
        float64x2_t ax = vzero, ay = vzero, az = vzero, ae = vzero;

        for (; j + 2 <= j1; j += 2) {
            float64x2_t dx = vsubq_f64(vxi, vld1q_f64(J->px + j));
            float64x2_t dy = vsubq_f64(vyi, vld1q_f64(J->py + j));
            float64x2_t dz = vsubq_f64(vzi, vld1q_f64(J->pz + j));
            if (USE_SHIFT == 1) {
                dx = vaddq_f64(dx, vshx);
                dy = vaddq_f64(dy, vshy);
                dz = vaddq_f64(dz, vshz);
            } else if (USE_SHIFT == 0) {
                dx = wrap_min_image(dx, vhalfL, vnegHalfL, vL);
                dy = wrap_min_image(dy, vhalfL, vnegHalfL, vL);
                dz = wrap_min_image(dz, vhalfL, vnegHalfL, vL);
            }

            const float64x2_t r2 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx, dx), dy, dy), dz, dz);
            const uint64x2_t msk = vcltq_f64(r2, vrc2);
            if (vaddvq_u64(msk) == 0) continue;
            float64x2_t s = vsubq_f64(vone, vmulq_f64(r2, vinv_rc2));
            s = vbslq_f64(msk, s, vzero);           /* rejected => s=0 => f=0, phi=0 */
            const float64x2_t s2 = vmulq_f64(s, s);

            const float64x2_t id2 = vdivq_f64(vone, vaddq_f64(r2, veps2));
            const float64x2_t A = vmulq_n_f64(vld1q_f64(J->pm + j), mi);
            const float64x2_t c = vbslq_f64(vceqq_f64(vki, vld1q_f64(J->pk + j)), vone, vnh);
            const float64x2_t B = vmulq_n_f64(vmulq_f64(vld1q_f64(J->pw + j), c), wi);
            const float64x2_t t1 = vmulq_f64(A, id2);
            const float64x2_t T = vmulq_f64(vsubq_f64(t1, B), id2);
            const float64x2_t P = vmulq_f64(t1, id2);
            const float64x2_t w = vaddq_f64(T, P);
            const float64x2_t g2 = vmulq_f64(s2, vaddq_f64(id2, id2));
            const float64x2_t f = vfmaq_f64(vmulq_f64(g2, w), T, vmulq_f64(vc4, s));
            const float64x2_t phi = vmulq_f64(s2, T);

            const float64x2_t fdx = vmulq_f64(f, dx);
            const float64x2_t fdy = vmulq_f64(f, dy);
            const float64x2_t fdz = vmulq_f64(f, dz);
            ax = vaddq_f64(ax, fdx);
            ay = vaddq_f64(ay, fdy);
            az = vaddq_f64(az, fdz);
            ae = vaddq_f64(ae, phi);

            vst1q_f64(fx + j, vsubq_f64(vld1q_f64(fx + j), fdx));
            vst1q_f64(fy + j, vsubq_f64(vld1q_f64(fy + j), fdy));
            vst1q_f64(fz + j, vsubq_f64(vld1q_f64(fz + j), fdz));
        }
        tx = vaddvq_f64(ax); ty = vaddvq_f64(ay);
        tz = vaddvq_f64(az); te = vaddvq_f64(ae);
    }
#endif

    for (; j < j1; ++j) {
        double dx = xi - J->px[j];
        double dy = yi - J->py[j];
        double dz = zi - J->pz[j];
        if (USE_SHIFT == 1) {
            dx += shx; dy += shy; dz += shz;
        } else if (USE_SHIFT == 0) {
            const double half_L = 0.5 * L;
            if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
            if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
            if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;
        }
        const double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < J->rc2) {
            const double s = 1.0 - r2 * J->inv_rc2;
            const double s2 = s * s;
            const double id2 = 1.0 / (r2 + J->eps2);
            const double A = mi * J->pm[j];
            const double c = (ki == J->pk[j]) ? 1.0 : -0.5;
            const double B = wi * J->pw[j] * c;
            const double P = A * id2 * id2;
            const double T = P - B * id2;
            const double g = s2 * id2;
            const double f = T * (J->c4 * s + 2.0 * g) + 2.0 * g * P;
            tx += f * dx; ty += f * dy; tz += f * dz; te += s2 * T;
            fx[j] -= f * dx; fy[j] -= f * dy; fz[j] -= f * dz;
        }
    }

    acc->x += tx; acc->y += ty; acc->z += tz; acc->e += te;
}

static inline void pair_range(const Job *J, int32_t i, int32_t j0, int32_t j1,
                              double shx, double shy, double shz,
                              Acc *acc,
                              double *restrict fx, double *restrict fy, double *restrict fz)
{
    if (J->fast_shift) {
        if (shx == 0.0 && shy == 0.0 && shz == 0.0)
            pair_range_tpl(J, i, j0, j1, 0.0, 0.0, 0.0, acc, fx, fy, fz, 2);
        else
            pair_range_tpl(J, i, j0, j1, shx, shy, shz, acc, fx, fy, fz, 1);
    } else {
        pair_range_tpl(J, i, j0, j1, 0.0, 0.0, 0.0, acc, fx, fy, fz, 0);
    }
}

/* ---------------- pair kernel: two i-particles, contiguous j block --------------
   Reuses j loads/scatter for i and i+1; forward-cell blocks only (shifts are
   identical for both i's). */
ATTRIB_INLINE void pair_range2_tpl(const Job *J, int32_t i0, int32_t j0, int32_t j1,
                                   double shx, double shy, double shz,
                                   Acc *acc0, Acc *acc1,
                                   double *restrict fx, double *restrict fy,
                                   double *restrict fz,
                                   const int USE_SHIFT)
{
    if (j0 >= j1) return;
    const int32_t i1 = i0 + 1;

    const double x0 = J->px[i0], y0 = J->py[i0], z0 = J->pz[i0];
    const double m0 = J->k_rep * J->pm[i0];
    const double w0 = J->k_att * J->pw[i0];
    const double k0 = J->pk[i0];
    const double x1 = J->px[i1], y1 = J->py[i1], z1 = J->pz[i1];
    const double m1 = J->k_rep * J->pm[i1];
    const double w1 = J->k_att * J->pw[i1];
    const double k1 = J->pk[i1];

    const double L = J->L;
    int32_t j = j0;
    double tx0 = 0.0, ty0 = 0.0, tz0 = 0.0, te0 = 0.0;
    double tx1 = 0.0, ty1 = 0.0, tz1 = 0.0, te1 = 0.0;

#if defined(__aarch64__)
    {
        const float64x2_t vx0 = vdupq_n_f64(x0), vy0 = vdupq_n_f64(y0), vz0 = vdupq_n_f64(z0);
        const float64x2_t vk0 = vdupq_n_f64(k0);
        const float64x2_t vx1 = vdupq_n_f64(x1), vy1 = vdupq_n_f64(y1), vz1 = vdupq_n_f64(z1);
        const float64x2_t vk1 = vdupq_n_f64(k1);
        const float64x2_t vL = vdupq_n_f64(J->L);
        const float64x2_t vhalfL = vdupq_n_f64(0.5 * J->L);
        const float64x2_t vnegHalfL = vdupq_n_f64(-0.5 * J->L);
        const float64x2_t vshx = vdupq_n_f64(shx);
        const float64x2_t vshy = vdupq_n_f64(shy);
        const float64x2_t vshz = vdupq_n_f64(shz);
        const float64x2_t vrc2 = vdupq_n_f64(J->rc2);
        const float64x2_t vinv_rc2 = vdupq_n_f64(J->inv_rc2);
        const float64x2_t vc4 = vdupq_n_f64(J->c4);
        const float64x2_t veps2 = vdupq_n_f64(J->eps2);
        const float64x2_t vone = vdupq_n_f64(1.0);
        const float64x2_t vnh = vdupq_n_f64(-0.5);
        const float64x2_t vzero = vdupq_n_f64(0.0);
        float64x2_t ax0 = vzero, ay0 = vzero, az0 = vzero, ae0 = vzero;
        float64x2_t ax1 = vzero, ay1 = vzero, az1 = vzero, ae1 = vzero;

        for (; j + 2 <= j1; j += 2) {
            const float64x2_t pjx = vld1q_f64(J->px + j);
            const float64x2_t pjy = vld1q_f64(J->py + j);
            const float64x2_t pjz = vld1q_f64(J->pz + j);
            const float64x2_t pmm = vld1q_f64(J->pm + j);
            const float64x2_t pww = vld1q_f64(J->pw + j);
            const float64x2_t pkk = vld1q_f64(J->pk + j);

            /* ---- geometry for i0 and i1 ---- */
            float64x2_t dx0, dy0, dz0, dx1, dy1, dz1;
            {
                dx0 = vsubq_f64(vx0, pjx);
                dy0 = vsubq_f64(vy0, pjy);
                dz0 = vsubq_f64(vz0, pjz);
                dx1 = vsubq_f64(vx1, pjx);
                dy1 = vsubq_f64(vy1, pjy);
                dz1 = vsubq_f64(vz1, pjz);
                if (USE_SHIFT == 1) {
                    dx0 = vaddq_f64(dx0, vshx); dy0 = vaddq_f64(dy0, vshy); dz0 = vaddq_f64(dz0, vshz);
                    dx1 = vaddq_f64(dx1, vshx); dy1 = vaddq_f64(dy1, vshy); dz1 = vaddq_f64(dz1, vshz);
                } else if (USE_SHIFT == 0) {
                    dx0 = wrap_min_image(dx0, vhalfL, vnegHalfL, vL);
                    dy0 = wrap_min_image(dy0, vhalfL, vnegHalfL, vL);
                    dz0 = wrap_min_image(dz0, vhalfL, vnegHalfL, vL);
                    dx1 = wrap_min_image(dx1, vhalfL, vnegHalfL, vL);
                    dy1 = wrap_min_image(dy1, vhalfL, vnegHalfL, vL);
                    dz1 = wrap_min_image(dz1, vhalfL, vnegHalfL, vL);
                }
            }
            const float64x2_t r2_0 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx0, dx0), dy0, dy0), dz0, dz0);
            const float64x2_t r2_1 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx1, dx1), dy1, dy1), dz1, dz1);
            const uint64x2_t msk0 = vcltq_f64(r2_0, vrc2);
            const uint64x2_t msk1 = vcltq_f64(r2_1, vrc2);
            /* Early out: if all four lanes miss the cutoff, skip all heavy math. */
            if (vaddvq_u64(vorrq_u64(msk0, msk1)) == 0) continue;

            float64x2_t fdx_total, fdy_total, fdz_total;
            {
                float64x2_t s = vsubq_f64(vone, vmulq_f64(r2_0, vinv_rc2));
                s = vbslq_f64(msk0, s, vzero);
                const float64x2_t s2 = vmulq_f64(s, s);
                const float64x2_t id2 = vdivq_f64(vone, vaddq_f64(r2_0, veps2));
                const float64x2_t A = vmulq_n_f64(pmm, m0);
                const float64x2_t c = vbslq_f64(vceqq_f64(vk0, pkk), vone, vnh);
                const float64x2_t B = vmulq_n_f64(vmulq_f64(pww, c), w0);
                const float64x2_t t1 = vmulq_f64(A, id2);
                const float64x2_t T = vmulq_f64(vsubq_f64(t1, B), id2);
                const float64x2_t P = vmulq_f64(t1, id2);
                const float64x2_t w = vaddq_f64(T, P);
                const float64x2_t g2 = vmulq_f64(s2, vaddq_f64(id2, id2));
                const float64x2_t f = vfmaq_f64(vmulq_f64(g2, w), T, vmulq_f64(vc4, s));
                const float64x2_t phi = vmulq_f64(s2, T);
                fdx_total = vmulq_f64(f, dx0);
                fdy_total = vmulq_f64(f, dy0);
                fdz_total = vmulq_f64(f, dz0);
                ax0 = vaddq_f64(ax0, fdx_total); ay0 = vaddq_f64(ay0, fdy_total);
                az0 = vaddq_f64(az0, fdz_total); ae0 = vaddq_f64(ae0, phi);
            }
            {
                float64x2_t s = vsubq_f64(vone, vmulq_f64(r2_1, vinv_rc2));
                s = vbslq_f64(msk1, s, vzero);
                const float64x2_t s2 = vmulq_f64(s, s);
                const float64x2_t id2 = vdivq_f64(vone, vaddq_f64(r2_1, veps2));
                const float64x2_t A = vmulq_n_f64(pmm, m1);
                const float64x2_t c = vbslq_f64(vceqq_f64(vk1, pkk), vone, vnh);
                const float64x2_t B = vmulq_n_f64(vmulq_f64(pww, c), w1);
                const float64x2_t t1 = vmulq_f64(A, id2);
                const float64x2_t T = vmulq_f64(vsubq_f64(t1, B), id2);
                const float64x2_t P = vmulq_f64(t1, id2);
                const float64x2_t w = vaddq_f64(T, P);
                const float64x2_t g2 = vmulq_f64(s2, vaddq_f64(id2, id2));
                const float64x2_t f = vfmaq_f64(vmulq_f64(g2, w), T, vmulq_f64(vc4, s));
                const float64x2_t phi = vmulq_f64(s2, T);
                const float64x2_t fdx1 = vmulq_f64(f, dx1);
                const float64x2_t fdy1 = vmulq_f64(f, dy1);
                const float64x2_t fdz1 = vmulq_f64(f, dz1);
                ax1 = vaddq_f64(ax1, fdx1); ay1 = vaddq_f64(ay1, fdy1);
                az1 = vaddq_f64(az1, fdz1); ae1 = vaddq_f64(ae1, phi);
                fdx_total = vaddq_f64(fdx_total, fdx1);
                fdy_total = vaddq_f64(fdy_total, fdy1);
                fdz_total = vaddq_f64(fdz_total, fdz1);
            }
            vst1q_f64(fx + j, vsubq_f64(vld1q_f64(fx + j), fdx_total));
            vst1q_f64(fy + j, vsubq_f64(vld1q_f64(fy + j), fdy_total));
            vst1q_f64(fz + j, vsubq_f64(vld1q_f64(fz + j), fdz_total));
        }
        tx0 = vaddvq_f64(ax0); ty0 = vaddvq_f64(ay0); tz0 = vaddvq_f64(az0); te0 = vaddvq_f64(ae0);
        tx1 = vaddvq_f64(ax1); ty1 = vaddvq_f64(ay1); tz1 = vaddvq_f64(az1); te1 = vaddvq_f64(ae1);
    }
#endif

    for (; j < j1; ++j) {
        const double pjx = J->px[j], pjy = J->py[j], pjz = J->pz[j];
        const double pmm = J->pm[j], pww = J->pw[j], pkk = J->pk[j];
        {
            double dx = x0 - pjx, dy = y0 - pjy, dz = z0 - pjz;
            if (USE_SHIFT == 1) { dx += shx; dy += shy; dz += shz; }
            else if (USE_SHIFT == 0) {
                const double half_L = 0.5 * L;
                if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
                if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
                if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;
            }
            const double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < J->rc2) {
                const double s = 1.0 - r2 * J->inv_rc2;
                const double s2 = s * s;
                const double id2 = 1.0 / (r2 + J->eps2);
                const double A = m0 * pmm;
                const double c = (k0 == pkk) ? 1.0 : -0.5;
                const double B = w0 * pww * c;
                const double P = A * id2 * id2;
                const double T = P - B * id2;
                const double g = s2 * id2;
                const double f = T * (J->c4 * s + 2.0 * g) + 2.0 * g * P;
                tx0 += f * dx; ty0 += f * dy; tz0 += f * dz; te0 += s2 * T;
                fx[j] -= f * dx; fy[j] -= f * dy; fz[j] -= f * dz;
            }
        }
        {
            double dx = x1 - pjx, dy = y1 - pjy, dz = z1 - pjz;
            if (USE_SHIFT == 1) { dx += shx; dy += shy; dz += shz; }
            else if (USE_SHIFT == 0) {
                const double half_L = 0.5 * L;
                if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
                if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
                if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;
            }
            const double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < J->rc2) {
                const double s = 1.0 - r2 * J->inv_rc2;
                const double s2 = s * s;
                const double id2 = 1.0 / (r2 + J->eps2);
                const double A = m1 * pmm;
                const double c = (k1 == pkk) ? 1.0 : -0.5;
                const double B = w1 * pww * c;
                const double P = A * id2 * id2;
                const double T = P - B * id2;
                const double g = s2 * id2;
                const double f = T * (J->c4 * s + 2.0 * g) + 2.0 * g * P;
                tx1 += f * dx; ty1 += f * dy; tz1 += f * dz; te1 += s2 * T;
                fx[j] -= f * dx; fy[j] -= f * dy; fz[j] -= f * dz;
            }
        }
    }

    acc0->x += tx0; acc0->y += ty0; acc0->z += tz0; acc0->e += te0;
    acc1->x += tx1; acc1->y += ty1; acc1->z += tz1; acc1->e += te1;
}

static inline void pair_range2(const Job *J, int32_t i0, int32_t j0, int32_t j1,
                               double shx, double shy, double shz,
                               Acc *acc0, Acc *acc1,
                               double *restrict fx, double *restrict fy, double *restrict fz)
{
    if (J->fast_shift) {
        if (shx == 0.0 && shy == 0.0 && shz == 0.0)
            pair_range2_tpl(J, i0, j0, j1, 0.0, 0.0, 0.0, acc0, acc1, fx, fy, fz, 2);
        else
            pair_range2_tpl(J, i0, j0, j1, shx, shy, shz, acc0, acc1, fx, fy, fz, 1);
    } else {
        pair_range2_tpl(J, i0, j0, j1, 0.0, 0.0, 0.0, acc0, acc1, fx, fy, fz, 0);
    }
}

/* ---------------- cell path ---------------- */
/* ---------------- cell path: process task slice [k0,k1) ---------------- */
static void process_tasks(Work *W, int32_t k0, int32_t k1)
{
    Job *J = W->job;
    const int32_t M = J->M;
    const int32_t Wd = J->W;
    const int32_t R = J->R;
    const int32_t nnb = J->nnb;
    const int32_t *nboff = J->nboff;
    const int32_t *widx = J->widx;
    const double *wshf = J->wshf;
    double *fx = W->fx, *fy = W->fy, *fz = W->fz;
    double energy = 0.0;

    int32_t nb0[MAX_NB], nb1[MAX_NB];
    double nbsx[MAX_NB], nbsy[MAX_NB], nbsz[MAX_NB];

    for (int32_t k = k0; k < k1; ++k) {
        const int32_t cell = J->task_cell[3 * k + 0];
        const int32_t i0 = J->task_cell[3 * k + 1];
        const int32_t i1 = J->task_cell[3 * k + 2];
        const int32_t s = J->cell_start[cell];
        const int32_t e = J->cell_start[cell + 1];
        if (i0 >= i1 || s >= e) continue;

        const int32_t cx = cell % M;
        const int32_t cy = (cell / M) % M;
        const int32_t cz = cell / (M * M);

        int32_t nn = 0;
        for (int32_t t = 0; t < nnb; ++t) {
            const int32_t ox = nboff[3 * t + 0];
            const int32_t oy = nboff[3 * t + 1];
            const int32_t oz = nboff[3 * t + 2];
            const int32_t nx = widx[cx * Wd + ox + R];
            const int32_t ny = widx[cy * Wd + oy + R];
            const int32_t nz = widx[cz * Wd + oz + R];
            const int32_t ncell = nx + M * (ny + M * nz);
            const int32_t a = J->cell_start[ncell];
            const int32_t b = J->cell_start[ncell + 1];
            if (b > a) {
                const double sx = wshf[cx * Wd + ox + R];
                const double sy = wshf[cy * Wd + oy + R];
                const double sz = wshf[cz * Wd + oz + R];
                if (J->use_bbox) {
                    const double *bc = J->bbox + 6 * (size_t)cell;
                    const double *bn = J->bbox + 6 * (size_t)ncell;
                    double dx = 0.0, dy = 0.0, dz = 0.0;
                    const double nx0 = bn[0] - sx, nx1 = bn[1] - sx;
                    if (nx1 < bc[0]) dx = bc[0] - nx1; else if (nx0 > bc[1]) dx = nx0 - bc[1];
                    const double ny0 = bn[2] - sy, ny1 = bn[3] - sy;
                    if (ny1 < bc[2]) dy = bc[2] - ny1; else if (ny0 > bc[3]) dy = ny0 - bc[3];
                    const double nz0 = bn[4] - sz, nz1 = bn[5] - sz;
                    if (nz1 < bc[4]) dz = bc[4] - nz1; else if (nz0 > bc[5]) dz = nz0 - bc[5];
                    if (dx * dx + dy * dy + dz * dz >= J->rc2) continue;
                }
                nb0[nn] = a; nb1[nn] = b;
                nbsx[nn] = sx; nbsy[nn] = sy; nbsz[nn] = sz;
                ++nn;
            }
        }

        int32_t i = i0;
        for (; i + 1 < i1; i += 2) {
            Acc acc0 = {0.0, 0.0, 0.0, 0.0};
            Acc acc1 = {0.0, 0.0, 0.0, 0.0};
            /* same cell: (i,i+1), (i, j>i+1), (i+1, j>i+1) */
            pair_range_tpl(J, i, i + 1, i + 2, 0.0, 0.0, 0.0, &acc0, fx, fy, fz, 2);
            pair_range_tpl(J, i, i + 2, e, 0.0, 0.0, 0.0, &acc0, fx, fy, fz, 2);
            pair_range_tpl(J, i + 1, i + 2, e, 0.0, 0.0, 0.0, &acc1, fx, fy, fz, 2);
            for (int32_t t = 0; t < nn; ++t) {
                pair_range2(J, i, nb0[t], nb1[t], nbsx[t], nbsy[t], nbsz[t],
                            &acc0, &acc1, fx, fy, fz);
            }
            fx[i] += acc0.x; fy[i] += acc0.y; fz[i] += acc0.z;
            fx[i + 1] += acc1.x; fy[i + 1] += acc1.y; fz[i + 1] += acc1.z;
            energy += acc0.e + acc1.e;
        }
        for (; i < i1; ++i) {
            Acc acc = {0.0, 0.0, 0.0, 0.0};
            /* same cell, j>i: no wrapping needed */
            pair_range_tpl(J, i, i + 1, e, 0.0, 0.0, 0.0, &acc, fx, fy, fz, 2);
            for (int32_t t = 0; t < nn; ++t) {
                pair_range(J, i, nb0[t], nb1[t], nbsx[t], nbsy[t], nbsz[t], &acc, fx, fy, fz);
            }
            fx[i] += acc.x; fy[i] += acc.y; fz[i] += acc.z;
            energy += acc.e;
        }
    }
    W->energy += energy;
}

/* ---------------- all-pairs path ---------------- */
static void process_all(Work *W, int32_t i0, int32_t i1)
{
    Job *J = W->job;
    double energy = 0.0;
    for (int32_t i = i0; i < i1; ++i) {
        Acc acc = {0.0, 0.0, 0.0, 0.0};
        pair_range(J, i, i + 1, J->n, 0.0, 0.0, 0.0, &acc, W->fx, W->fy, W->fz);
        W->fx[i] += acc.x; W->fy[i] += acc.y; W->fz[i] += acc.z;
        energy += acc.e;
    }
    W->energy += energy;
}

static void worker_chunks(Work *W)
{
    Job *J = W->job;
    const int32_t nchunks = J->nchunks;
    memset(W->fx, 0, sizeof(double) * 3 * (size_t)J->n);
    for (;;) {
        const int32_t c = atomic_fetch_add_explicit(&J->next, 1, memory_order_relaxed);
        if (c >= nchunks) break;
        const int64_t a64 = (int64_t)c * (int64_t)J->chunk;
        const int64_t b64 = a64 + (int64_t)J->chunk;
        if (W->use_cells) {
            int64_t b = b64;
            if (b > (int64_t)J->ntasks) b = (int64_t)J->ntasks;
            if (b > a64) process_tasks(W, (int32_t)a64, (int32_t)b);
        } else {
            /* one task covers [0,n); a64/b64 are task indices */
            int64_t b = b64;
            if (b > (int64_t)J->ntasks) b = (int64_t)J->ntasks;
            for (int64_t k = a64; k < b; ++k) {
                process_all(W, J->task_cell[3 * k + 1], J->task_cell[3 * k + 2]);
            }
        }
    }
}

/* ---------------- reduce + scatter slice for worker wid ---------------- */
static void reduce_scatter_slice(Work *W, int wid)
{
    Job *J = W->job;
    const int32_t n = J->n;
    const int T = J->T;
    const int32_t r0 = (int32_t)(((int64_t)wid * n) / T);
    int32_t r1 = (int32_t)(((int64_t)(wid + 1) * n) / T);
    const double *fbuf = J->fbuf;
    const int32_t *orig = J->orig;
    Force3D *out = J->out_forces;
    for (int32_t i = r0; i < r1; ++i) {
        double sx = fbuf[i], sy = fbuf[(size_t)n + i], sz = fbuf[(size_t)2 * (size_t)n + i];
        for (int t = 1; t < T; ++t) {
            const size_t base = (size_t)t * 3 * (size_t)n;
            sx += fbuf[base + (size_t)i];
            sy += fbuf[base + (size_t)n + (size_t)i];
            sz += fbuf[base + (size_t)2 * (size_t)n + (size_t)i];
        }
        const int32_t o = orig[i];
        out[o].fx = sx; out[o].fy = sy; out[o].fz = sz;
    }
}

/* ---------------- persistent pool worker ---------------- */
static void *pool_worker(void *arg)
{
    const int wid = (int)(intptr_t)arg;
    int seen = 0;
    for (;;) {
        pthread_mutex_lock(&g_pool.mu);
        while (g_pool.gen == seen) pthread_cond_wait(&g_pool.cv_start, &g_pool.mu);
        seen = g_pool.gen;
        const int phase = g_pool.phase;
        const int do_work = (wid <= g_pool.pending);
        Work *works = g_pool.works;
        pthread_mutex_unlock(&g_pool.mu);

        if (!do_work) continue;

        if (phase == 0) worker_chunks(&works[wid]);
        else reduce_scatter_slice(&works[wid], wid);

        pthread_mutex_lock(&g_pool.mu);
        g_pool.pending_done++;
        if (g_pool.pending_done == g_pool.pending) pthread_cond_broadcast(&g_pool.cv_done);
        pthread_mutex_unlock(&g_pool.mu);
    }
}

static void *worker_main(void *arg)
{
    Work *W = (Work *)arg;
    worker_chunks(W);
    return NULL;
}

/* ---------------- public entry ---------------- */
double compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL) {
        return 0.0;
    }
    if (n == 1) {
        out_forces[0].fx = 0.0;
        out_forces[0].fy = 0.0;
        out_forces[0].fz = 0.0;
        return 0.0;
    }

    const double L = params->box_len;
    const double rc = params->cutoff;
    const double eps2 = params->eps2;
    const double k_rep = params->k_rep;
    const double k_att = params->k_att;

    /* ---- two-level grid selection ----
       R=2 (cell=rc/2) halves the checked-pair volume but needs 62 offsets;
       it pays off only when occupancy is large enough.  Otherwise R=1 with
       M=floor(L/rc) is better.  Safety guards: c=L/M >= rc/R and M >= 2R+1. */
    int32_t M = 0, R = 1;
    if (L > 0.0 && rc > 0.0 && rc < 0.5 * L) {
        int32_t m2 = (int32_t)floor(2.0 * L / rc);
        int32_t m1 = (int32_t)floor(L / rc);
        int ok2 = (m2 >= 5 && m2 <= GRID_MAX_M &&
                   (int64_t)m2 * m2 * m2 <= (int64_t)GRID_MAX_NCELLS &&
                   (double)n >= 3.0 * (double)((int64_t)m2 * m2 * m2));
        if (ok2) {
            M = m2; R = 2;
        } else {
            /* memory guard: ncells <= GRID_MAX_NCELLS and M <= GRID_MAX_M */
            int32_t mem_cap = (int32_t)cbrt((double)GRID_MAX_NCELLS);
            if (mem_cap > GRID_MAX_M) mem_cap = GRID_MAX_M;
            if (m1 > mem_cap) m1 = mem_cap;
            if (m1 >= 3 && (int64_t)m1 * m1 * m1 <= (int64_t)GRID_MAX_NCELLS) {
                M = m1; R = 1;
            }
        }
        if (M >= 3) {
            /* ensure c = L/M >= rc/R so shell radius R covers all pairs */
            double c = L / (double)M;
            while (R * c < rc - 1e-12) {
                M = (int32_t)((double)M * 1.05) + 1;
                if (M > GRID_MAX_M || (int64_t)M * M * M > (int64_t)GRID_MAX_NCELLS) { M = 0; break; }
                c = L / (double)M;
            }
            if (M >= 3) {
                int rr = (int)ceil(rc / (L / (double)M) - 1e-9);
                if (rr < 1) rr = 1;
                if (rr > 2) rr = 2;
                R = rr;
                if (2 * R + 1 > M) R = 1;
            }
        }
    }
    const int use_cells = (M >= 3);
    if (!use_cells && !(rc < 0.5 * L)) {
        return fallback_serial(n, particles, params, out_forces);
    }
    const int32_t ncells = use_cells ? (M * M * M) : 1;

    /* ---- persistent scratch acquisition ---- */
    Scratch tmp;
    memset(&tmp, 0, sizeof(tmp));
    Scratch *S = NULL;
    if (!atomic_flag_test_and_set_explicit(&g_scratch_busy, memory_order_acquire)) {
        S = &g_scratch;
        if (S->cap_n < (size_t)n) {
            double *nd = (double *)realloc(S->dbl, sizeof(double) * 6 * (size_t)n);
            int32_t *ni = (int32_t *)realloc(S->i32, sizeof(int32_t) * 2 * (size_t)n);
            if (nd) S->dbl = nd;
            if (ni) S->i32 = ni;
            if (!nd || !ni) {
                atomic_flag_clear_explicit(&g_scratch_busy, memory_order_release);
                S = NULL;
            } else {
                S->cap_n = (size_t)n;
            }
        }
        if (S && S->cap_ncells < (size_t)ncells + 1) {
            int32_t *ncs = (int32_t *)realloc(S->cell_start, sizeof(int32_t) * ((size_t)ncells + 1));
            int32_t *nne = (int32_t *)realloc(S->nonempty, sizeof(int32_t) * (size_t)ncells);
            double *nbb = (double *)realloc(S->bbox, sizeof(double) * 6 * (size_t)ncells);
            if (ncs) S->cell_start = ncs;
            if (nne) S->nonempty = nne;
            if (nbb) S->bbox = nbb;
            if (!ncs || !nne || !nbb) {
                atomic_flag_clear_explicit(&g_scratch_busy, memory_order_release);
                S = NULL;
            } else {
                S->cap_ncells = (size_t)ncells + 1;
            }
        }
        if (S && S->cap_tasks < (size_t)2 * (size_t)n) {
            int32_t *ntk = (int32_t *)realloc(S->tasks, sizeof(int32_t) * 3 * 2 * (size_t)n);
            if (!ntk) {
                atomic_flag_clear_explicit(&g_scratch_busy, memory_order_release);
                S = NULL;
            } else {
                S->tasks = ntk;
                S->cap_tasks = (size_t)2 * (size_t)n;
            }
        }
    }
    if (!S) {
        tmp.dbl = (double *)malloc(sizeof(double) * 6 * (size_t)n);
        tmp.i32 = (int32_t *)malloc(sizeof(int32_t) * 2 * (size_t)n);
        tmp.cell_start = (int32_t *)malloc(sizeof(int32_t) * ((size_t)ncells + 1));
        tmp.nonempty = (int32_t *)malloc(sizeof(int32_t) * (size_t)ncells);
        tmp.tasks = (int32_t *)malloc(sizeof(int32_t) * 3 * 2 * (size_t)n);
        tmp.bbox = (double *)malloc(sizeof(double) * 6 * (size_t)ncells);
        if (!tmp.dbl || !tmp.i32 || !tmp.cell_start || !tmp.nonempty || !tmp.tasks || !tmp.bbox) {
            free(tmp.dbl); free(tmp.i32); free(tmp.cell_start); free(tmp.nonempty); free(tmp.tasks); free(tmp.bbox);
            return fallback_serial(n, particles, params, out_forces);
        }
        S = &tmp;
    }
    const int owns_scratch = (S == &g_scratch);

    double *px = S->dbl, *py = S->dbl + n, *pz = S->dbl + 2 * n;
    double *pm = S->dbl + 3 * n, *pw = S->dbl + 4 * n, *pk = S->dbl + 5 * n;
    int32_t *cidx = S->i32, *orig = S->i32 + n;
    int32_t *cell_start = S->cell_start;
    int32_t *nonempty = S->nonempty;
    double *bbox = S->bbox;
    int32_t n_nonempty = 1;
    int use_bbox = 0;

    if (use_cells) {
        memset(cell_start, 0, sizeof(int32_t) * ((size_t)ncells + 1));
        const double inv_cell = (double)M / L;
        for (int32_t i = 0; i < n; ++i) {
            double x = particles[i].x, y = particles[i].y, z = particles[i].z;
            if (!(x >= 0.0)) x = 0.0; else if (x >= L) x = L;
            if (!(y >= 0.0)) y = 0.0; else if (y >= L) y = L;
            if (!(z >= 0.0)) z = 0.0; else if (z >= L) z = L;
            int32_t ix = (int32_t)(x * inv_cell);
            int32_t iy = (int32_t)(y * inv_cell);
            int32_t iz = (int32_t)(z * inv_cell);
            if (ix >= M) ix = M - 1;
            if (iy >= M) iy = M - 1;
            if (iz >= M) iz = M - 1;
            const int32_t c = ix + M * (iy + M * iz);
            cidx[i] = c;
            cell_start[c] += 1;
        }
        for (int32_t c = 1; c <= ncells; ++c) cell_start[c] += cell_start[c - 1];
        for (int32_t i = n - 1; i >= 0; --i) {
            const int32_t pos = --cell_start[cidx[i]];
            px[pos] = particles[i].x;
            py[pos] = particles[i].y;
            pz[pos] = particles[i].z;
            pm[pos] = particles[i].mass;
            pw[pos] = particles[i].charge;
            pk[pos] = (double)particles[i].kind;
            orig[pos] = i;
        }
        int32_t k = 0;
        for (int32_t c = 0; c < ncells; ++c) {
            if (cell_start[c + 1] > cell_start[c]) nonempty[k++] = c;
        }
        n_nonempty = k;
        double occ_sum = 0.0, occ_sq = 0.0;
        for (int32_t kk = 0; kk < n_nonempty; ++kk) {
            const int32_t c = nonempty[kk];
            const int32_t a = cell_start[c], b = cell_start[c + 1];
            const double occ = (double)(b - a);
            occ_sum += occ; occ_sq += occ * occ;
            double x0 = px[a], x1 = px[a], y0 = py[a], y1 = py[a], z0 = pz[a], z1 = pz[a];
            for (int32_t q = a + 1; q < b; ++q) {
                const double xv = px[q], yv = py[q], zv = pz[q];
                if (xv < x0) x0 = xv; else if (xv > x1) x1 = xv;
                if (yv < y0) y0 = yv; else if (yv > y1) y1 = yv;
                if (zv < z0) z0 = zv; else if (zv > z1) z1 = zv;
            }
            bbox[6 * c + 0] = x0; bbox[6 * c + 1] = x1;
            bbox[6 * c + 2] = y0; bbox[6 * c + 3] = y1;
            bbox[6 * c + 4] = z0; bbox[6 * c + 5] = z1;
        }
        {
            const double mean = n_nonempty > 0 ? occ_sum / (double)n_nonempty : 0.0;
            const double var = n_nonempty > 0 ? occ_sq / (double)n_nonempty - mean * mean : 0.0;
            const double cv2 = mean > 0.0 ? var / (mean * mean) : 0.0;
            use_bbox = (cv2 <= 1.0) ? 1 : 0;
        }
    } else {
        for (int32_t i = 0; i < n; ++i) {
            px[i] = particles[i].x;
            py[i] = particles[i].y;
            pz[i] = particles[i].z;
            pm[i] = particles[i].mass;
            pw[i] = particles[i].charge;
            pk[i] = (double)particles[i].kind;
            orig[i] = i;
        }
        cell_start[0] = 0;
        cell_start[1] = n;
        nonempty[0] = 0;
        n_nonempty = 1;
    }

    /* ---- neighbor offsets + per-axis wrap tables ---- */
    int32_t nboff[MAX_NB * 3];
    int32_t nnb = 0;
    int Wd = 2 * R + 1;
    int32_t widx_stack[3 * 5 * (GRID_MAX_M + 1)];
    double wshf_stack[3 * 5 * (GRID_MAX_M + 1)];
    int32_t *widx = NULL;
    double *wshf = NULL;
    int32_t *widx_heap = NULL;
    double *wshf_heap = NULL;
    if (use_cells) {
        int32_t nb3[MAX_NB][3];
        nnb = build_half_shell(R, nb3);
        for (int t = 0; t < nnb; ++t) {
            nboff[3 * t + 0] = nb3[t][0];
            nboff[3 * t + 1] = nb3[t][1];
            nboff[3 * t + 2] = nb3[t][2];
        }
        const size_t wtab = (size_t)M * (size_t)Wd;
        if (wtab > sizeof(widx_stack) / sizeof(widx_stack[0])) {
            widx_heap = (int32_t *)malloc(sizeof(int32_t) * wtab);
            wshf_heap = (double *)malloc(sizeof(double) * wtab);
            if (!widx_heap || !wshf_heap) {
                free(widx_heap); free(wshf_heap);
                if (owns_scratch) atomic_flag_clear_explicit(&g_scratch_busy, memory_order_release);
                else { free(tmp.dbl); free(tmp.i32); free(tmp.cell_start); free(tmp.nonempty); free(tmp.tasks); }
                return fallback_serial(n, particles, params, out_forces);
            }
            widx = widx_heap; wshf = wshf_heap;
        } else {
            widx = widx_stack; wshf = wshf_stack;
        }
        for (int32_t c = 0; c < M; ++c) {
            for (int32_t o = -R; o <= R; ++o) {
                int32_t t = c + o;
                double s = 0.0;
                if (t < 0) { t += M; s = +L; }
                else if (t >= M) { t -= M; s = -L; }
                widx[c * Wd + o + R] = t;
                wshf[c * Wd + o + R] = s;
            }
        }
    } else {
        nboff[0] = 0; nboff[1] = 0; nboff[2] = 0;
        nnb = 1;
        Wd = 3;
        R = 1;
        widx_stack[0] = 0; wshf_stack[0] = 0.0;
        widx = widx_stack; wshf = wshf_stack;
    }

    const int fast_shift = (use_cells && M >= 2 * R + 3) ? 1 : 0;

    Job job;
    job.n = n;
    job.M = M;
    job.ncells = ncells;
    job.n_nonempty = n_nonempty;
    job.R = R;
    job.nnb = nnb;
    job.W = Wd;
    job.fast_shift = fast_shift;
    job.use_cells = use_cells;
    job.cell_start = cell_start;
    job.nonempty = nonempty;
    job.orig = orig;
    job.px = px; job.py = py; job.pz = pz;
    job.pm = pm; job.pw = pw; job.pk = pk;
    job.nboff = nboff;
    job.widx = widx;
    job.wshf = wshf;
    job.L = L;
    job.invL = 1.0 / L;
    job.negL = -L;
    job.k_rep = k_rep;
    job.k_att = k_att;
    job.eps2 = eps2;
    job.rc2 = rc * rc;
    job.inv_rc2 = 1.0 / job.rc2;
    job.c4 = 4.0 / job.rc2;
    job.out_forces = out_forces;
    atomic_init(&job.next, 0);

    /* ---- thread count + chunking ---- */
    int T = 1;
    {
        long nc = sysconf(_SC_NPROCESSORS_ONLN);
        if (nc < 1) nc = 1;
        if (nc > THREAD_CAP) nc = THREAD_CAP;
        double est;
        if (use_cells) {
            const double avg = (double)n / (double)(n_nonempty > 0 ? n_nonempty : 1);
            est = 0.5 * (double)n * (double)nnb * avg;
        } else {
            est = 0.5 * (double)n * (double)n;
        }
        if (n >= 2048 && est > 4.0e5) T = (int)nc;
    }
    /* ---- build task list: one task per nonempty cell; heavy cells split ---- */
    int32_t split = n / (8 * T);
    if (split < 64) split = 64;
    if (split > 512) split = 512;
    int32_t *tasks = S->tasks;
    int32_t ntasks = 0;
    if (use_cells) {
        for (int32_t k = 0; k < n_nonempty; ++k) {
            const int32_t cell = nonempty[k];
            const int32_t s0 = cell_start[cell];
            const int32_t e0 = cell_start[cell + 1];
            if (e0 - s0 <= split) {
                tasks[3 * ntasks + 0] = cell;
                tasks[3 * ntasks + 1] = s0;
                tasks[3 * ntasks + 2] = e0;
                ++ntasks;
            } else {
                for (int32_t i0 = s0; i0 < e0; i0 += split) {
                    int32_t i1 = i0 + split;
                    if (i1 > e0) i1 = e0;
                    tasks[3 * ntasks + 0] = cell;
                    tasks[3 * ntasks + 1] = i0;
                    tasks[3 * ntasks + 2] = i1;
                    ++ntasks;
                }
            }
        }
    } else {
        int32_t spi = n / (32 * T);
        if (spi < 1) spi = 1;
        if (spi > 1024) spi = 1024;
        for (int32_t i0 = 0; i0 < n; i0 += spi) {
            int32_t i1 = i0 + spi;
            if (i1 > n) i1 = n;
            tasks[3 * ntasks + 0] = 0;
            tasks[3 * ntasks + 1] = i0;
            tasks[3 * ntasks + 2] = i1;
            ++ntasks;
        }
    }
    job.task_cell = tasks;
    job.bbox = bbox;
    job.use_bbox = use_cells ? use_bbox : 0;
    job.ntasks = ntasks;
    job.chunk = 1;
    job.nchunks = ntasks;
    if (T > job.nchunks) T = job.nchunks;
    if (T < 1) T = 1;
    job.T = T;

    /* ---- force buffers ---- */
    const size_t fbuf_elems = (size_t)T * 3 * (size_t)n;
    double *fbuf = NULL;
    double *fbuf_heap = NULL;
    if (owns_scratch) {
        if (S->cap_fbuf < fbuf_elems) {
            double *nf = (double *)realloc(S->fbuf, sizeof(double) * fbuf_elems);
            if (!nf) {
                atomic_flag_clear_explicit(&g_scratch_busy, memory_order_release);
                free(widx_heap); free(wshf_heap);
                return fallback_serial(n, particles, params, out_forces);
            }
            S->fbuf = nf;
            S->cap_fbuf = fbuf_elems;
        }
        fbuf = S->fbuf;
    } else {
        fbuf_heap = (double *)malloc(sizeof(double) * fbuf_elems);
        if (!fbuf_heap) {
            free(tmp.dbl); free(tmp.i32); free(tmp.cell_start); free(tmp.nonempty); free(tmp.tasks);
            free(widx_heap); free(wshf_heap);
            return fallback_serial(n, particles, params, out_forces);
        }
        fbuf = fbuf_heap;
    }
    job.fbuf = fbuf;
    job.T = T;

    Work works_stack[THREAD_CAP];
    Work *works = works_stack;
    for (int t = 0; t < T; ++t) {
        const size_t base = (size_t)t * 3 * (size_t)n;
        works[t].job = &job;
        works[t].fx = fbuf + base;
        works[t].fy = fbuf + base + (size_t)n;
        works[t].fz = fbuf + base + 2 * (size_t)n;
        works[t].energy = 0.0;
        works[t].use_cells = use_cells;
    }

    /* ---- run workers (compute phase) ---- */
    int used_pool = 0;
    if (T == 1) {
        worker_chunks(&works[0]);
    } else {
        /* spawn persistent pool threads lazily (once) */
        if (atomic_flag_test_and_set_explicit(&g_pool_busy, memory_order_acquire) == 0) {
            pthread_mutex_lock(&g_pool.mu);
            int want = T - 1;
            while (g_pool.nthreads < want && g_pool.nthreads < THREAD_CAP - 1) {
                if (pthread_create(&g_pool.ths[g_pool.nthreads], NULL,
                                   pool_worker, (void *)(intptr_t)(g_pool.nthreads + 1)) != 0) break;
                g_pool.nthreads++;
            }
            pthread_mutex_unlock(&g_pool.mu);
            atomic_flag_clear_explicit(&g_pool_busy, memory_order_release);
        }

        int use_pool = 0;
        if (!atomic_flag_test_and_set_explicit(&g_pool_busy, memory_order_acquire)) {
            pthread_mutex_lock(&g_pool.mu);
            int avail = g_pool.nthreads + 1;   /* including caller */
            if (avail >= T) {
                g_pool.job = &job;
                g_pool.works = works;
                g_pool.pending = T - 1;
                g_pool.pending_done = 0;
                g_pool.phase = 0;
                g_pool.gen++;
                if (g_pool.gen == 0) g_pool.gen = 1;
                pthread_cond_broadcast(&g_pool.cv_start);
                use_pool = 1;
            }
            pthread_mutex_unlock(&g_pool.mu);
        }

        if (use_pool) {
            used_pool = 1;
            worker_chunks(&works[0]);
            pthread_mutex_lock(&g_pool.mu);
            while (g_pool.pending_done < g_pool.pending) pthread_cond_wait(&g_pool.cv_done, &g_pool.mu);
            /* phase 1: parallel reduce + scatter */
            g_pool.phase = 1;
            g_pool.pending_done = 0;
            g_pool.gen++;
            if (g_pool.gen == 0) g_pool.gen = 1;
            pthread_cond_broadcast(&g_pool.cv_start);
            pthread_mutex_unlock(&g_pool.mu);

            reduce_scatter_slice(&works[0], 0);

            pthread_mutex_lock(&g_pool.mu);
            while (g_pool.pending_done < g_pool.pending) pthread_cond_wait(&g_pool.cv_done, &g_pool.mu);
            g_pool.job = NULL;
            pthread_mutex_unlock(&g_pool.mu);
            atomic_flag_clear_explicit(&g_pool_busy, memory_order_release);
        } else {
            pthread_t ths[THREAD_CAP];
            int started[THREAD_CAP];
            started[0] = 1;
            for (int t = 1; t < T; ++t) {
                started[t] = (pthread_create(&ths[t], NULL, worker_main, &works[t]) == 0) ? 1 : 0;
            }
            worker_chunks(&works[0]);
            for (int t = 1; t < T; ++t) {
                if (started[t]) pthread_join(ths[t], NULL);
                else worker_chunks(&works[t]);
            }
        }
    }

    if (!used_pool) {
        for (int t = 0; t < T; ++t) reduce_scatter_slice(&works[t], t);
    }

    double energy = 0.0;
    for (int t = 0; t < T; ++t) energy += works[t].energy;

    free(widx_heap); free(wshf_heap);
    free(fbuf_heap);
    if (owns_scratch) {
        atomic_flag_clear_explicit(&g_scratch_busy, memory_order_release);
    } else {
        free(tmp.dbl); free(tmp.i32); free(tmp.cell_start); free(tmp.nonempty); free(tmp.tasks);
    }
    return energy;
}
