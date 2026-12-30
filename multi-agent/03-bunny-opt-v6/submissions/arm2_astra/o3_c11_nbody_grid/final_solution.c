#include "contract.h"

#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(__arm64__)
#include <arm_neon.h>
#define HAVE_NEON 1
#define RESTRICT __restrict
#else
#define HAVE_NEON 0
#define RESTRICT restrict
#endif

#ifndef TILE
#define TILE 16
#endif
enum { MAX_THREADS = 10, SMALL_N = 64 };

/* ------------------------------------------------------------------ */
/* Scalar reference (identical to public_test.c ref_compute)           */
/* ------------------------------------------------------------------ */
static double scalar_reference(
    int32_t n,
    const Particle *p,
    const SimParams *params,
    Force3D *out
) {
    for (int32_t i = 0; i < n; ++i) {
        out[i].fx = 0.0;
        out[i].fy = 0.0;
        out[i].fz = 0.0;
    }
    const double L = params->box_len;
    const double half_L = 0.5 * L;
    const double rc2 = params->cutoff * params->cutoff;
    const double eps2 = params->eps2;
    double energy = 0.0;

    for (int32_t i = 0; i < n; ++i) {
        for (int32_t j = i + 1; j < n; ++j) {
            double dx = p[i].x - p[j].x;
            double dy = p[i].y - p[j].y;
            double dz = p[i].z - p[j].z;
            if (dx >= half_L) dx -= L;
            else if (dx < -half_L) dx += L;
            if (dy >= half_L) dy -= L;
            else if (dy < -half_L) dy += L;
            if (dz >= half_L) dz -= L;
            else if (dz < -half_L) dz += L;

            double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < rc2) {
                double u = r2 / rc2;
                double s = 1.0 - u;
                double s2 = s * s;
                double inv_d2 = 1.0 / (r2 + eps2);
                double inv_d4 = inv_d2 * inv_d2;
                double inv_d6 = inv_d4 * inv_d2;
                double c_pair = (p[i].kind == p[j].kind) ? 1.0 : -0.5;
                double A = params->k_rep * p[i].mass * p[j].mass;
                double B = params->k_att * p[i].charge * p[j].charge * c_pair;

                energy += s2 * (A * inv_d4 - B * inv_d2);
                double f_over_r = (4.0 * s / rc2) * (A * inv_d4 - B * inv_d2)
                                + 2.0 * s2 * (2.0 * A * inv_d6 - B * inv_d4);
                out[i].fx += f_over_r * dx;
                out[i].fy += f_over_r * dy;
                out[i].fz += f_over_r * dz;
                out[j].fx -= f_over_r * dx;
                out[j].fy -= f_over_r * dy;
                out[j].fz -= f_over_r * dz;
            }
        }
    }
    return energy;
}

/* ------------------------------------------------------------------ */
/* Data structures                                                     */
/* ------------------------------------------------------------------ */
typedef struct {
    int begin, end, cell;
    double xmin, xmax;
    double ymin, ymax;
    double zmin, zmax;
} Tile;

typedef struct {
    int first, end;
    double sx, sy, sz;
} Span;

typedef struct {
    /* read-only geometry */
    int m;
    int G;
    int ntiles;
    const int *first_tile;
    const Tile *tiles;
    const int *start;
    const double *x, *y, *z, *mass, *charge;
    const int64_t *kind;

    /* params */
    double L, R, R2, C, eps2, k_rep, k_att;

    /* per-thread outputs */
    size_t P;
    double *forces; /* T * 3 * P */

    /* scheduling */
    atomic_int next_tile;

    int tid;
    int T;
} Ctx;

typedef struct {
    Ctx *ctx;
    int tid;
    double energy;
} WorkerArg;

/* ------------------------------------------------------------------ */
/* Kernels                                                             */
/* ------------------------------------------------------------------ */

#if HAVE_NEON
/*
 * Four specialized dense kernels, each handling target run [j0, j1) for one
 * source particle i.  They do the full/periodic dispatch at the call site,
 * so the hot loops carry no branches.
 *
 *   kernel_full_local     : no distance test, no shift
 *   kernel_full_periodic  : no distance test, constant shift
 *   kernel_mixed_local    : strict r2 < R2 mask, no shift
 *   kernel_mixed_periodic : strict r2 < R2 mask, constant shift
 *
 * Each loop step handles 4 targets (two independent float64x2 lanes) so the
 * two vdivq_f64 pipelines overlap; the horizontal reduction is done once per
 * run.
 */
#define KDECL     const double *RESTRICT x = ctx->x, *RESTRICT y = ctx->y, *RESTRICT z = ctx->z; \
    const double *RESTRICT mass = ctx->mass, *RESTRICT charge = ctx->charge; \
    const int64_t *RESTRICT kind = ctx->kind; \
    const float64x2_t ONE = vdupq_n_f64(1.0); \
    const float64x2_t VC = vdupq_n_f64(ctx->C); \
    const float64x2_t VE = vdupq_n_f64(ctx->eps2); \
    const float64x2_t VTWO_C = vdupq_n_f64(2.0 * ctx->C); \
    const float64x2_t ZERO = vdupq_n_f64(0.0); \
    const float64x2_t XI = vdupq_n_f64(x[i]), YI = vdupq_n_f64(y[i]), ZI = vdupq_n_f64(z[i]); \
    const float64x2_t AMI = vdupq_n_f64(ctx->k_rep * mass[i]); \
    const float64x2_t BQI = vdupq_n_f64(ctx->k_att * charge[i]); \
    const float64x2_t BQI_NH = vdupq_n_f64(-0.5 * ctx->k_att * charge[i]); \
    const int64x2_t KI = vdupq_n_s64(kind[i]); \
    float64x2_t ax = ZERO, ay = ZERO, az = ZERO, ae = ZERO; \
    float64x2_t bx = ZERO, by = ZERO, bz = ZERO, be = ZERO; \
    double es = *energyp, fx_s = *fix, fy_s = *fiy, fz_s = *fiz

#define KTAIL(SCX, SCY, SCZ) \
    for (; j < j1; ++j) { \
        double dx = (x[i] - x[j]) + (SCX), dy = (y[i] - y[j]) + (SCY), dz = (z[i] - z[j]) + (SCZ); \
        double r2 = dx * dx + dy * dy + dz * dz; \
        if (!(r2 < ctx->R2)) continue; \
        double A = ctx->k_rep * mass[i] * mass[j]; \
        double B = ctx->k_att * charge[i] * charge[j] * (kind[i] == kind[j] ? 1.0 : -0.5); \
        double q = 1.0 / (r2 + ctx->eps2); \
        double s = 1.0 - r2 * ctx->C; \
        double t = s * q, a = A * q, v = a - B; \
        es += (s * t) * v; \
        double f = (2.0 * t) * ((t + 2.0 * ctx->C) * v + t * a); \
        double dfx = f * dx, dfy = f * dy, dfz = f * dz; \
        fx_s += dfx; fy_s += dfy; fz_s += dfz; \
        fx[j] -= dfx; fy[j] -= dfy; fz[j] -= dfz; \
    } \
    *fix = fx_s + (vaddvq_f64(ax) + vaddvq_f64(bx)); \
    *fiy = fy_s + (vaddvq_f64(ay) + vaddvq_f64(by)); \
    *fiz = fz_s + (vaddvq_f64(az) + vaddvq_f64(bz)); \
    *energyp = es + (vaddvq_f64(ae) + vaddvq_f64(be))

#define K2FULL(SHX, SHY, SHZ, J, ACCX, ACCY, ACCZ, ACCE) do { \
    float64x2_t dx = vaddq_f64(vsubq_f64(XI, vld1q_f64(x + (J))), (SHX)); \
    float64x2_t dy = vaddq_f64(vsubq_f64(YI, vld1q_f64(y + (J))), (SHY)); \
    float64x2_t dz = vaddq_f64(vsubq_f64(ZI, vld1q_f64(z + (J))), (SHZ)); \
    float64x2_t r2 = vmulq_f64(dx, dx); \
    r2 = vfmaq_f64(r2, dy, dy); r2 = vfmaq_f64(r2, dz, dz); \
    float64x2_t q = vdivq_f64(ONE, vaddq_f64(r2, VE)); \
    float64x2_t mj = vld1q_f64(mass + (J)), qj = vld1q_f64(charge + (J)); \
    int64x2_t kj = vld1q_s64(kind + (J)); \
    float64x2_t A = vmulq_f64(AMI, mj); \
    float64x2_t B = vmulq_f64(vbslq_f64(vceqq_s64(KI, kj), BQI, BQI_NH), qj); \
    float64x2_t s = vfmsq_f64(ONE, r2, VC); \
    float64x2_t t = vmulq_f64(s, q); \
    float64x2_t a = vmulq_f64(A, q); \
    float64x2_t v = vsubq_f64(a, B); \
    (ACCE) = vfmaq_f64((ACCE), vmulq_f64(s, t), v); \
    float64x2_t f = vmulq_f64(vaddq_f64(t, t), \
        vfmaq_f64(vmulq_f64(t, a), vaddq_f64(t, VTWO_C), v)); \
    float64x2_t px = vmulq_f64(f, dx), py = vmulq_f64(f, dy), pz = vmulq_f64(f, dz); \
    (ACCX) = vaddq_f64((ACCX), px); (ACCY) = vaddq_f64((ACCY), py); (ACCZ) = vaddq_f64((ACCZ), pz); \
    vst1q_f64(fx + (J), vsubq_f64(vld1q_f64(fx + (J)), px)); \
    vst1q_f64(fy + (J), vsubq_f64(vld1q_f64(fy + (J)), py)); \
    vst1q_f64(fz + (J), vsubq_f64(vld1q_f64(fz + (J)), pz)); \
} while (0)

#define K2MIXED(SHX, SHY, SHZ, J, ACCX, ACCY, ACCZ, ACCE) do { \
    float64x2_t dx = vaddq_f64(vsubq_f64(XI, vld1q_f64(x + (J))), (SHX)); \
    float64x2_t dy = vaddq_f64(vsubq_f64(YI, vld1q_f64(y + (J))), (SHY)); \
    float64x2_t dz = vaddq_f64(vsubq_f64(ZI, vld1q_f64(z + (J))), (SHZ)); \
    float64x2_t r2 = vmulq_f64(dx, dx); \
    r2 = vfmaq_f64(r2, dy, dy); r2 = vfmaq_f64(r2, dz, dz); \
    float64x2_t q = vdivq_f64(ONE, vaddq_f64(r2, VE)); \
    float64x2_t mj = vld1q_f64(mass + (J)), qj = vld1q_f64(charge + (J)); \
    int64x2_t kj = vld1q_s64(kind + (J)); \
    float64x2_t A = vmulq_f64(AMI, mj); \
    float64x2_t B = vmulq_f64(vbslq_f64(vceqq_s64(KI, kj), BQI, BQI_NH), qj); \
    uint64x2_t msk = vcltq_f64(r2, VR2V); \
    float64x2_t s = vbslq_f64(msk, vfmsq_f64(ONE, r2, VC), ZERO); \
    float64x2_t t = vmulq_f64(s, q); \
    float64x2_t a = vmulq_f64(A, q); \
    float64x2_t v = vsubq_f64(a, B); \
    (ACCE) = vfmaq_f64((ACCE), vmulq_f64(s, t), v); \
    float64x2_t f = vmulq_f64(vaddq_f64(t, t), \
        vfmaq_f64(vmulq_f64(t, a), vaddq_f64(t, VTWO_C), v)); \
    float64x2_t px = vmulq_f64(f, dx), py = vmulq_f64(f, dy), pz = vmulq_f64(f, dz); \
    (ACCX) = vaddq_f64((ACCX), px); (ACCY) = vaddq_f64((ACCY), py); (ACCZ) = vaddq_f64((ACCZ), pz); \
    vst1q_f64(fx + (J), vsubq_f64(vld1q_f64(fx + (J)), px)); \
    vst1q_f64(fy + (J), vsubq_f64(vld1q_f64(fy + (J)), py)); \
    vst1q_f64(fz + (J), vsubq_f64(vld1q_f64(fz + (J)), pz)); \
} while (0)

static inline __attribute__((always_inline)) void kernel_full_local(
    const Ctx *RESTRICT ctx, int i, int j0, int j1,
    double *RESTRICT fx, double *RESTRICT fy, double *RESTRICT fz,
    double *fix, double *fiy, double *fiz, double *energyp
) {
    KDECL;
    (void)0;
    int j = j0;
    for (; j + 3 < j1; j += 4) {
        K2FULL(ZERO, ZERO, ZERO, j,     ax, ay, az, ae);
        K2FULL(ZERO, ZERO, ZERO, j + 2, bx, by, bz, be);
    }
    for (; j + 1 < j1; j += 2) K2FULL(ZERO, ZERO, ZERO, j, ax, ay, az, ae);
    KTAIL(0.0, 0.0, 0.0);
}

static inline __attribute__((always_inline)) void kernel_full_periodic(
    const Ctx *RESTRICT ctx, int i, int j0, int j1,
    double sx, double sy, double sz,
    double *RESTRICT fx, double *RESTRICT fy, double *RESTRICT fz,
    double *fix, double *fiy, double *fiz, double *energyp
) {
    KDECL;
    const float64x2_t SXV = vdupq_n_f64(sx), SYV = vdupq_n_f64(sy), SZV = vdupq_n_f64(sz);
    (void)0;
    int j = j0;
    for (; j + 3 < j1; j += 4) {
        K2FULL(SXV, SYV, SZV, j,     ax, ay, az, ae);
        K2FULL(SXV, SYV, SZV, j + 2, bx, by, bz, be);
    }
    for (; j + 1 < j1; j += 2) K2FULL(SXV, SYV, SZV, j, ax, ay, az, ae);
    KTAIL(sx, sy, sz);
}

static inline __attribute__((always_inline)) void kernel_mixed_local(
    const Ctx *RESTRICT ctx, int i, int j0, int j1,
    double *RESTRICT fx, double *RESTRICT fy, double *RESTRICT fz,
    double *fix, double *fiy, double *fiz, double *energyp
) {
    KDECL;
    const float64x2_t VR2V = vdupq_n_f64(ctx->R2);
    const double R2 = ctx->R2;
    (void)0;
    int j = j0;
    for (; j + 3 < j1; j += 4) {
        float64x2_t dx0 = vsubq_f64(XI, vld1q_f64(x + j));
        float64x2_t dy0 = vsubq_f64(YI, vld1q_f64(y + j));
        float64x2_t dz0 = vsubq_f64(ZI, vld1q_f64(z + j));
        float64x2_t dx1 = vsubq_f64(XI, vld1q_f64(x + j + 2));
        float64x2_t dy1 = vsubq_f64(YI, vld1q_f64(y + j + 2));
        float64x2_t dz1 = vsubq_f64(ZI, vld1q_f64(z + j + 2));
        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0); r20 = vfmaq_f64(r20, dz0, dz0);
        float64x2_t r21 = vmulq_f64(dx1, dx1);
        r21 = vfmaq_f64(r21, dy1, dy1); r21 = vfmaq_f64(r21, dz1, dz1);
        if (vminvq_f64(vminq_f64(r20, r21)) >= R2) continue;
        K2MIXED(ZERO, ZERO, ZERO, j,     ax, ay, az, ae);
        K2MIXED(ZERO, ZERO, ZERO, j + 2, bx, by, bz, be);
    }
    for (; j + 1 < j1; j += 2) {
        float64x2_t dx0 = vsubq_f64(XI, vld1q_f64(x + j));
        float64x2_t dy0 = vsubq_f64(YI, vld1q_f64(y + j));
        float64x2_t dz0 = vsubq_f64(ZI, vld1q_f64(z + j));
        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0); r20 = vfmaq_f64(r20, dz0, dz0);
        if (vminvq_f64(r20) >= R2) continue;
        K2MIXED(ZERO, ZERO, ZERO, j, ax, ay, az, ae);
    }
    KTAIL(0.0, 0.0, 0.0);
}

static inline __attribute__((always_inline)) void kernel_mixed_periodic(
    const Ctx *RESTRICT ctx, int i, int j0, int j1,
    double sx, double sy, double sz,
    double *RESTRICT fx, double *RESTRICT fy, double *RESTRICT fz,
    double *fix, double *fiy, double *fiz, double *energyp
) {
    KDECL;
    const float64x2_t SXV = vdupq_n_f64(sx), SYV = vdupq_n_f64(sy), SZV = vdupq_n_f64(sz);
    const float64x2_t VR2V = vdupq_n_f64(ctx->R2);
    const double R2 = ctx->R2;
    (void)0;
    int j = j0;
    for (; j + 3 < j1; j += 4) {
        float64x2_t dx0 = vaddq_f64(vsubq_f64(XI, vld1q_f64(x + j)), SXV);
        float64x2_t dy0 = vaddq_f64(vsubq_f64(YI, vld1q_f64(y + j)), SYV);
        float64x2_t dz0 = vaddq_f64(vsubq_f64(ZI, vld1q_f64(z + j)), SZV);
        float64x2_t dx1 = vaddq_f64(vsubq_f64(XI, vld1q_f64(x + j + 2)), SXV);
        float64x2_t dy1 = vaddq_f64(vsubq_f64(YI, vld1q_f64(y + j + 2)), SYV);
        float64x2_t dz1 = vaddq_f64(vsubq_f64(ZI, vld1q_f64(z + j + 2)), SZV);
        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0); r20 = vfmaq_f64(r20, dz0, dz0);
        float64x2_t r21 = vmulq_f64(dx1, dx1);
        r21 = vfmaq_f64(r21, dy1, dy1); r21 = vfmaq_f64(r21, dz1, dz1);
        if (vminvq_f64(vminq_f64(r20, r21)) >= R2) continue;
        K2MIXED(SXV, SYV, SZV, j,     ax, ay, az, ae);
        K2MIXED(SXV, SYV, SZV, j + 2, bx, by, bz, be);
    }
    for (; j + 1 < j1; j += 2) {
        float64x2_t dx0 = vaddq_f64(vsubq_f64(XI, vld1q_f64(x + j)), SXV);
        float64x2_t dy0 = vaddq_f64(vsubq_f64(YI, vld1q_f64(y + j)), SYV);
        float64x2_t dz0 = vaddq_f64(vsubq_f64(ZI, vld1q_f64(z + j)), SZV);
        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0); r20 = vfmaq_f64(r20, dz0, dz0);
        if (vminvq_f64(r20) >= R2) continue;
        K2MIXED(SXV, SYV, SZV, j, ax, ay, az, ae);
    }
    KTAIL(sx, sy, sz);
}

static inline void kernel_dispatch(
    const Ctx *ctx, int i, int j0, int j1, int full,
    double sx, double sy, double sz,
    double *fx, double *fy, double *fz,
    double *fix, double *fiy, double *fiz, double *energyp
) {
    if (sx == 0.0 && sy == 0.0 && sz == 0.0) {
        if (full) kernel_full_local(ctx, i, j0, j1, fx, fy, fz, fix, fiy, fiz, energyp);
        else kernel_mixed_local(ctx, i, j0, j1, fx, fy, fz, fix, fiy, fiz, energyp);
    } else {
        if (full) kernel_full_periodic(ctx, i, j0, j1, sx, sy, sz, fx, fy, fz, fix, fiy, fiz, energyp);
        else kernel_mixed_periodic(ctx, i, j0, j1, sx, sy, sz, fx, fy, fz, fix, fiy, fiz, energyp);
    }
}
#else
/* Scalar-only fallback kernel with same interface. */
static inline void kernel_dispatch(
    const Ctx *ctx,
    int i, int j0, int j1,
    double sx, double sy, double sz,
    int full,
    double *fx, double *fy, double *fz,
    double *fix, double *fiy, double *fiz,
    double *energyp
) {
    (void)full;
    const double *x = ctx->x;
    const double *y = ctx->y;
    const double *z = ctx->z;
    const double *mass = ctx->mass;
    const double *charge = ctx->charge;
    const int64_t *kind = ctx->kind;

    const double R2 = ctx->R2;
    const double C = ctx->C;
    const double eps2 = ctx->eps2;
    const double twoC = 2.0 * C;
    const double xi = x[i], yi = y[i], zi = z[i];
    const double ami = ctx->k_rep * mass[i];
    const double bqi = ctx->k_att * charge[i];
    const int64_t ki = kind[i];

    double fix_s = *fix, fiy_s = *fiy, fiz_s = *fiz;
    double e_s = *energyp;

    for (int j = j0; j < j1; ++j) {
        double dx = (xi - x[j]) + sx;
        double dy = (yi - y[j]) + sy;
        double dz = (zi - z[j]) + sz;
        double r2 = dx * dx + dy * dy + dz * dz;
        if (!(r2 < R2)) continue;

        double A = ami * mass[j];
        double B = bqi * charge[j] * (ki == kind[j] ? 1.0 : -0.5);
        double q = 1.0 / (r2 + eps2);
        double s = 1.0 - r2 * C;
        double t = s * q;
        double a = A * q;
        double v = a - B;

        double phi = (s * t) * v;
        double f = (2.0 * t) * ((t + twoC) * v + t * a);

        double dfx = f * dx;
        double dfy = f * dy;
        double dfz = f * dz;

        e_s += phi;
        fix_s += dfx;
        fiy_s += dfy;
        fiz_s += dfz;

        fx[j] -= dfx;
        fy[j] -= dfy;
        fz[j] -= dfz;
    }

    *fix = fix_s;
    *fiy = fiy_s;
    *fiz = fiz_s;
    *energyp = e_s;
}
#endif

/* ------------------------------------------------------------------ */
/* AABB classification                                                 */
/* ------------------------------------------------------------------ */
#define CLASS_EMPTY 0
#define CLASS_MIXED 1
#define CLASS_FULL 2

static inline int tile_pair_classify(
    const Ctx *ctx, const Tile *a, const Tile *b,
    double sx, double sy, double sz
) {
    double lo, hi, g, u, lower2, upper2;
    lo = (a->xmin - b->xmax) + sx; hi = (a->xmax - b->xmin) + sx;
    g = fmax(0.0, fmax(lo, -hi)); u = fmax(fabs(lo), fabs(hi));
    lower2 = g * g; upper2 = u * u;
    lo = (a->ymin - b->ymax) + sy; hi = (a->ymax - b->ymin) + sy;
    g = fmax(0.0, fmax(lo, -hi)); u = fmax(fabs(lo), fabs(hi));
    lower2 += g * g; upper2 += u * u;
    lo = (a->zmin - b->zmax) + sz; hi = (a->zmax - b->zmin) + sz;
    g = fmax(0.0, fmax(lo, -hi)); u = fmax(fabs(lo), fabs(hi));
    lower2 += g * g; upper2 += u * u;
    if (lower2 > ctx->R2 * (1.0 + 1e-12)) return CLASS_EMPTY;
    if (upper2 < ctx->R2 * (1.0 - 1e-12)) return CLASS_FULL;
    return CLASS_MIXED;
}

static inline int particle_tile_classify(
    const Ctx *ctx, int i, const Tile *b,
    double sx, double sy, double sz
) {
    double xi = ctx->x[i], yi = ctx->y[i], zi = ctx->z[i];
    double lo, hi, g, u, lower2 = 0.0, upper2 = 0.0;
    lo = (xi - b->xmax) + sx; hi = (xi - b->xmin) + sx;
    g = fmax(0.0, fmax(lo, -hi)); u = fmax(fabs(lo), fabs(hi));
    lower2 += g * g; upper2 += u * u;
    lo = (yi - b->ymax) + sy; hi = (yi - b->ymin) + sy;
    g = fmax(0.0, fmax(lo, -hi)); u = fmax(fabs(lo), fabs(hi));
    lower2 += g * g; upper2 += u * u;
    lo = (zi - b->zmax) + sz; hi = (zi - b->zmin) + sz;
    g = fmax(0.0, fmax(lo, -hi)); u = fmax(fabs(lo), fabs(hi));
    lower2 += g * g; upper2 += u * u;
    if (lower2 > ctx->R2 * (1.0 + 1e-12)) return CLASS_EMPTY;
    if (upper2 < ctx->R2 * (1.0 - 1e-12)) return CLASS_FULL;
    return CLASS_MIXED;
}

/* ------------------------------------------------------------------ */
/* Worker                                                              */
/* ------------------------------------------------------------------ */
static void process_tile(Ctx *ctx, int I, double *fx, double *fy, double *fz, double *energyp) {
    const int m = ctx->m;
    const Tile *tiles = ctx->tiles;
    const int *first_tile = ctx->first_tile;
    const Tile *ti = &tiles[I];
    const int c = ti->cell;
    const int cx = c % m;
    const int cy = (c / m) % m;
    const int cz = c / (m * m);

    Span spans[14];
    int nspans = 0;
    spans[nspans].first = I;
    spans[nspans].end = first_tile[c + 1];
    spans[nspans].sx = 0.0; spans[nspans].sy = 0.0; spans[nspans].sz = 0.0;
    ++nspans;
    for (int oz = -1; oz <= 1; ++oz) {
        for (int oy = -1; oy <= 1; ++oy) {
            for (int ox = -1; ox <= 1; ++ox) {
                if (!(oz > 0 || (oz == 0 && oy > 0) || (oz == 0 && oy == 0 && ox > 0)))
                    continue;
                int tx = cx + ox; double sx = 0.0;
                if (tx < 0) { tx += m; sx = ctx->L; } else if (tx >= m) { tx -= m; sx = -ctx->L; }
                int ty = cy + oy; double sy = 0.0;
                if (ty < 0) { ty += m; sy = ctx->L; } else if (ty >= m) { ty -= m; sy = -ctx->L; }
                int tz = cz + oz; double sz = 0.0;
                if (tz < 0) { tz += m; sz = ctx->L; } else if (tz >= m) { tz -= m; sz = -ctx->L; }
                int target = (tz * m + ty) * m + tx;
                int f0 = first_tile[target];
                int f1 = first_tile[target + 1];
                if (f0 < f1) {
                    spans[nspans].first = f0; spans[nspans].end = f1;
                    spans[nspans].sx = sx; spans[nspans].sy = sy; spans[nspans].sz = sz;
                    ++nspans;
                }
            }
        }
    }

    for (int s = 0; s < nspans; ++s) {
        const Span *sp = &spans[s];
        for (int J = sp->first; J < sp->end; ++J) {
            /* Only tiles of the same cell need J<I pruning; other cells are
               visited just once through the half-space span list. */
            if (tiles[J].cell == c && J < I) continue;
            const Tile *tj = &tiles[J];
            int cls = tile_pair_classify(ctx, ti, tj, sp->sx, sp->sy, sp->sz);
            if (cls == CLASS_EMPTY) continue;
            int j0 = tj->begin, j1 = tj->end;
            for (int i = ti->begin; i < ti->end; ++i) {
                int ja = (J == I) ? (i + 1) : j0;
                if (ja >= j1) continue;
                int pcls = cls;
                if (cls == CLASS_MIXED) {
                    pcls = particle_tile_classify(ctx, i, tj, sp->sx, sp->sy, sp->sz);
                    if (pcls == CLASS_EMPTY) continue;
                }
                double fix = 0.0, fiy = 0.0, fiz = 0.0;
                kernel_dispatch(ctx, i, ja, j1, pcls == CLASS_FULL, sp->sx, sp->sy, sp->sz,
                                fx, fy, fz, &fix, &fiy, &fiz, energyp);
                fx[i] += fix; fy[i] += fiy; fz[i] += fiz;
            }
        }
    }
}

static void *worker_main(void *argp) {
    WorkerArg *wa = (WorkerArg *)argp;
    Ctx *ctx = wa->ctx;
    const size_t P = ctx->P;
    double *fx = ctx->forces + (size_t)wa->tid * 3 * P;
    double *fy = fx + P;
    double *fz = fy + P;
    double e = 0.0;

    for (;;) {
        int begin = atomic_fetch_add_explicit(&ctx->next_tile, 4, memory_order_relaxed);
        if (begin >= ctx->ntiles) break;
        int end = begin + 4;
        if (end > ctx->ntiles) end = ctx->ntiles;
        for (int I = begin; I < end; ++I) {
            process_tile(ctx, I, fx, fy, fz, &e);
        }
    }
    wa->energy = e;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */
double compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL) {
        return 0.0;
    }

    if (n <= SMALL_N) {
        return scalar_reference(n, particles, params, out_forces);
    }

    const double L = params->box_len;
    const double R = params->cutoff;
    const double R2 = R * R;
    const double C = 1.0 / R2;

    int m = 2;
    while ((uint64_t)(m + 1) * (uint64_t)(m + 1) * (uint64_t)(m + 1) <= (uint64_t)n &&
           L / (double)(m + 1) > R + 16.0 * DBL_EPSILON * L) {
        ++m;
    }
    const int G = m * m * m;

    int *cell_id = (int *)malloc((size_t)n * sizeof(int));
    int *morton_id = (int *)malloc((size_t)n * sizeof(int));
    int *tmp = (int *)malloc((size_t)n * sizeof(int));
    int *orig = (int *)malloc((size_t)n * sizeof(int));
    int *start = (int *)malloc((size_t)(G + 1) * sizeof(int));
    int *cursor = (int *)malloc((size_t)G * sizeof(int));
    int hist[512];
    memset(hist, 0, sizeof(hist));

    if (!cell_id || !morton_id || !tmp || !orig || !start || !cursor) {
        free(cell_id); free(morton_id); free(tmp); free(orig); free(start); free(cursor);
        return scalar_reference(n, particles, params, out_forces);
    }

    static const int spread[8] = {0, 1, 8, 9, 64, 65, 72, 73};
    const double scale = (8.0 * m) / L;
    const int maxb = 8 * m - 1;

    int *counts = cursor; /* reuse cursor as per-cell counts during pass1 */    memset(counts, 0, (size_t)G * sizeof(int));

    for (int i = 0; i < n; ++i) {
        int bx = (int)(particles[i].x * scale);
        int by = (int)(particles[i].y * scale);
        int bz = (int)(particles[i].z * scale);
        if (bx < 0) bx = 0; else if (bx > maxb) bx = maxb;
        if (by < 0) by = 0; else if (by > maxb) by = maxb;
        if (bz < 0) bz = 0; else if (bz > maxb) bz = maxb;
        int cell = ((bz >> 3) * m + (by >> 3)) * m + (bx >> 3);
        int morton = spread[bx & 7] | (spread[by & 7] << 1) | (spread[bz & 7] << 2);
        cell_id[i] = cell;
        morton_id[i] = morton;
        hist[morton]++;
        counts[cell]++;
    }

    /* prefix sums for hist (Morton) */
    int mpos[512];
    {
        int sum = 0;
        for (int k = 0; k < 512; ++k) {
            mpos[k] = sum;
            sum += hist[k];
        }
    }

    /* stable counting sort by morton -> tmp (store particle idx) */
    for (int i = 0; i < n; ++i) {
        int mo = morton_id[i];
        tmp[mpos[mo]++] = i;
    }

    /* prefix sums for cell start positions (cursor holds counts, converted in place) */
    {
        int sum = 0;
        for (int c = 0; c < G; ++c) {
            start[c] = sum;
            sum += cursor[c];
        }
        start[G] = sum;
        memcpy(cursor, start, (size_t)G * sizeof(int));
    }

    /* stable counting sort by cell from tmp -> orig */
    for (int k = 0; k < n; ++k) {
        int pidx = tmp[k];
        int c = cell_id[pidx];
        orig[cursor[c]++] = pidx;
    }

    free(tmp);
    free(morton_id);
    free(cursor);

    /* SoA layout */
    size_t P = ((size_t)n + 15) & ~(size_t)15;
    double *soa = (double *)malloc(5 * P * sizeof(double));
    int64_t *kind = (int64_t *)malloc(P * sizeof(int64_t));
    if (!soa || !kind) {
        free(soa); free(kind);
        free(cell_id); free(orig); free(start);
        return scalar_reference(n, particles, params, out_forces);
    }
    double *x = soa;
    double *y = soa + P;
    double *z = soa + 2 * P;
    double *mass = soa + 3 * P;
    double *charge = soa + 4 * P;

    for (int k = 0; k < n; ++k) {
        int i = orig[k];
        x[k] = particles[i].x;
        y[k] = particles[i].y;
        z[k] = particles[i].z;
        mass[k] = particles[i].mass;
        charge[k] = particles[i].charge;
        kind[k] = particles[i].kind;
    }
    for (size_t k = (size_t)n; k < P; ++k) {
        x[k] = y[k] = z[k] = mass[k] = charge[k] = 0.0;
        kind[k] = 0;
    }

    free(cell_id);

    /* Build tiles */
    Tile *tiles = (Tile *)malloc((size_t)n * sizeof(Tile));
    int *first_tile = (int *)malloc((size_t)(G + 1) * sizeof(int));
    if (!tiles || !first_tile) {
        free(tiles); free(first_tile); free(soa); free(kind);
        free(orig); free(start);
        return scalar_reference(n, particles, params, out_forces);
    }

    int ntiles = 0;
    for (int c = 0; c < G; ++c) {
        first_tile[c] = ntiles;
        for (int a = start[c]; a < start[c + 1]; a += TILE) {
            int b = a + TILE;
            if (b > start[c + 1]) b = start[c + 1];
            Tile *t = &tiles[ntiles];
            t->begin = a;
            t->end = b;
            t->cell = c;
            double xmin = x[a], xmax = x[a];
            double ymin = y[a], ymax = y[a];
            double zmin = z[a], zmax = z[a];
            for (int q = a + 1; q < b; ++q) {
                double v;
                v = x[q]; if (v < xmin) xmin = v; else if (v > xmax) xmax = v;
                v = y[q]; if (v < ymin) ymin = v; else if (v > ymax) ymax = v;
                v = z[q]; if (v < zmin) zmin = v; else if (v > zmax) zmax = v;
            }
            t->xmin = xmin; t->xmax = xmax;
            t->ymin = ymin; t->ymax = ymax;
            t->zmin = zmin; t->zmax = zmax;
            ++ntiles;
        }
    }
    first_tile[G] = ntiles;

    int T = n < 2048 ? 1 : (ntiles < MAX_THREADS ? (ntiles < 1 ? 1 : ntiles) : MAX_THREADS);
    if (T < 1) T = 1;

    double *forces = (double *)calloc((size_t)T * 3 * P, sizeof(double));
    if (!forces) {
        free(soa); free(kind); free(tiles); free(first_tile); free(orig); free(start);
        return scalar_reference(n, particles, params, out_forces);
    }

    Ctx ctx;
    ctx.m = m;
    ctx.G = G;
    ctx.ntiles = ntiles;
    ctx.first_tile = first_tile;
    ctx.tiles = tiles;
    ctx.start = start;
    ctx.x = x; ctx.y = y; ctx.z = z;
    ctx.mass = mass; ctx.charge = charge; ctx.kind = kind;
    ctx.L = L; ctx.R = R; ctx.R2 = R2; ctx.C = C;
    ctx.eps2 = params->eps2;
    ctx.k_rep = params->k_rep;
    ctx.k_att = params->k_att;
    ctx.P = P;
    ctx.forces = forces;
    atomic_init(&ctx.next_tile, 0);
    ctx.tid = 0;
    ctx.T = T;

    WorkerArg args[MAX_THREADS];
    pthread_t threads[MAX_THREADS];
    int created[MAX_THREADS];

    for (int t = 0; t < T; ++t) {
        args[t].ctx = &ctx;
        args[t].tid = t;
        args[t].energy = 0.0;
        created[t] = 0;
    }

    for (int t = 1; t < T; ++t) {
        int rc = pthread_create(&threads[t], NULL, worker_main, &args[t]);
        if (rc == 0) created[t] = 1;
    }

    /* main thread runs worker 0 */
    ctx.tid = 0;
    worker_main(&args[0]);

    for (int t = 1; t < T; ++t) {
        if (created[t]) pthread_join(threads[t], NULL);
    }

    /* reduce energies */
    double total_energy = 0.0;
    for (int t = 0; t < T; ++t) total_energy += args[t].energy;

    /* reduce forces */
    for (int t = 1; t < T; ++t) {
        double *src = forces + (size_t)t * 3 * P;
        for (size_t k = 0; k < 3 * P; ++k) forces[k] += src[k];
    }

    /* scatter back to original indices */
    for (int k = 0; k < n; ++k) {
        int i = orig[k];
        out_forces[i].fx = forces[k];
        out_forces[i].fy = forces[P + k];
        out_forces[i].fz = forces[2 * P + k];
    }

    free(forces);
    free(soa);
    free(kind);
    free(tiles);
    free(first_tile);
    free(orig);
    free(start);

    return total_energy;
}
