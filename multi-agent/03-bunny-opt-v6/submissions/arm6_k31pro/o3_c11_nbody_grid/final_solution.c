#include "contract.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define USE_NEON 1
#else
#define USE_NEON 0
#endif

#ifndef TASK_CHUNK
#define TASK_CHUNK 32
#endif

#ifndef FULL_CAND
#define FULL_CAND 1
#endif

#ifndef DO_BRANCH
#if FULL_CAND
#define DO_BRANCH 1
#else
#define DO_BRANCH 1
#endif
#endif

#ifndef FOUR_WIDE
#define FOUR_WIDE 0
#endif

#ifndef USE_RECIP
#define USE_RECIP 0
#endif

#define MAX_THREADS 10
#define TASKS_PER_THREAD 16

/* ------------------------------------------------------------------ */
/* Scalar O(N^2) fallback (no sqrt / pow)                             */
/* ------------------------------------------------------------------ */

static double fallback_naive(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    for (int32_t i = 0; i < n; ++i) {
        out_forces[i].fx = 0.0;
        out_forces[i].fy = 0.0;
        out_forces[i].fz = 0.0;
    }

    const double L = params->box_len;
    const double half_L = 0.5 * L;
    const double cutoff = params->cutoff;
    const double cutoff2 = cutoff * cutoff;
    const double eps2 = params->eps2;
    const double k_rep = params->k_rep;
    const double k_att = params->k_att;

    double total_energy = 0.0;

    for (int32_t i = 0; i < n; ++i) {
        double xi = particles[i].x;
        double yi = particles[i].y;
        double zi = particles[i].z;
        double mi = particles[i].mass;
        double ci = particles[i].charge;
        int32_t ki = particles[i].kind;
        double repi = k_rep * mi;
        double atti = k_att * ci;
        double fix = 0.0, fiy = 0.0, fiz = 0.0;

        for (int32_t j = i + 1; j < n; ++j) {
            double dx = xi - particles[j].x;
            double dy = yi - particles[j].y;
            double dz = zi - particles[j].z;

            if (dx >= half_L) dx -= L;
            else if (dx < -half_L) dx += L;
            if (dy >= half_L) dy -= L;
            else if (dy < -half_L) dy += L;
            if (dz >= half_L) dz -= L;
            else if (dz < -half_L) dz += L;

            double r2 = dx * dx + dy * dy + dz * dz;
            if (!(r2 < cutoff2)) continue;

            double inv = 1.0 / (r2 + eps2);
            double inv2 = inv * inv;
            double inv3 = inv2 * inv;
            double u = r2 / cutoff2;
            double s = 1.0 - u;
            double s2 = s * s;

            double A = repi * particles[j].mass;
            double c = (ki == particles[j].kind) ? 1.0 : -0.5;
            double B = atti * particles[j].charge * c;
            double core = A * inv2 - B * inv;

            double phi = s2 * core;
            total_energy += phi;

            double f_over_r = (4.0 * s / cutoff2) * core
                            + 2.0 * s2 * (2.0 * A * inv3 - B * inv2);

            double fx = f_over_r * dx;
            double fy = f_over_r * dy;
            double fz = f_over_r * dz;

            fix += fx; fiy += fy; fiz += fz;
            out_forces[j].fx -= fx;
            out_forces[j].fy -= fy;
            out_forces[j].fz -= fz;
        }

        out_forces[i].fx += fix;
        out_forces[i].fy += fiy;
        out_forces[i].fz += fiz;
    }

    return total_energy;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t cell;
    int32_t begin, end;
    double weight;
} Task;

/* Per-invocation parameters shared by workers. */
typedef struct {
    int32_t n;
    double L, cutoff2, eps2, inv_cutoff2;
    int32_t nc;
    const double *x, *y, *z, *mass, *charge, *rep, *att;
    const int32_t *kind, *orig;
    const int32_t *cell_start;
    Task *tasks;
    int32_t ntasks;
    atomic_int next_task;
    atomic_llong next_red;
    double *tfx, *tfy, *tfz;
    double *tenergy;
    Force3D *out_forces;
    int nt;
    int n_red;
} GridCtx;

/* 13 forward half-stencil neighbors (in cell-lattice units) */
static const int8_t NB_OFF[13][3] = {
    { 1, 0, 0},
    {-1, 1, 0},{ 0, 1, 0},{ 1, 1, 0},
    {-1,-1, 1},{ 0,-1, 1},{ 1,-1, 1},
    {-1, 0, 1},{ 0, 0, 1},{ 1, 0, 1},
    {-1, 1, 1},{ 0, 1, 1},{ 1, 1, 1}
};

static inline int32_t wrap_axis(int32_t v, int32_t nc) {
    if (v < 0) v += nc;
    else if (v >= nc) v -= nc;
    return v;
}

typedef struct {
    double fx, fy, fz, e;
} LaneAcc;

#if USE_NEON
/* Vector accumulator: keep per-a sums in float64x2_t so interact_range_neon
   never extracts lanes inside the range loop; horizontal sum happens once
   per particle a. */
typedef struct {
    float64x2_t fx, fy, fz, e;
} VecAcc;
#endif

/* ------------------------------------------------------------------ */
/* Inner interaction loop: a against contiguous sorted range [b0, b1) */
/* ------------------------------------------------------------------ */

#if USE_NEON
static inline float64x2_t neq_mask_f64(int32x2_t vk, int32_t kinda) {
    /* cmeq yields 0 or -1 per 32-bit lane; vshll_n_s32 sign-extends each
       lane to 64 bits, giving full all-ones 64-bit masks for vbslq_f64. */
    int32x2_t eq = vceq_s32(vk, vdup_n_s32(kinda));
    return vreinterpretq_f64_s64(vshll_n_s32(eq, 0));
}

static inline void interact_block2(
    const float64x2_t vax, const float64x2_t vay, const float64x2_t vaz,
    const float64x2_t vcut2, const float64x2_t veps2, const float64x2_t vinvc2,
    const float64x2_t v4invc2, const float64x2_t vrep, const float64x2_t vatt,
    const float64x2_t vtwo, const float64x2_t vone, const float64x2_t vzero,
    const float64x2_t vmeghalf, int32_t kinda,
    const double * __restrict xb, const double * __restrict yb, const double * __restrict zb,
    const double * __restrict mb, const double * __restrict cb, const int32_t * __restrict kb,
    int32_t b,
    float64x2_t *vfxa, float64x2_t *vfya, float64x2_t *vfza, float64x2_t *venergy,
    double * __restrict fx_b, double * __restrict fy_b, double * __restrict fz_b
) {
    float64x2_t dx = vsubq_f64(vax, vld1q_f64(xb + b));
    float64x2_t dy = vsubq_f64(vay, vld1q_f64(yb + b));
    float64x2_t dz = vsubq_f64(vaz, vld1q_f64(zb + b));

    float64x2_t r2 = vmulq_f64(dx, dx);
    r2 = vfmaq_f64(r2, dy, dy);
    r2 = vfmaq_f64(r2, dz, dz);

    uint64x2_t active = vcltq_f64(r2, vcut2);
    /* bitwise-OR of both lane masks decides whether either lane is active */
#if DO_BRANCH
    if (!(active[0] | active[1])) return;
#endif

    float64x2_t vmb = vld1q_f64(mb + b);
    float64x2_t vcb = vld1q_f64(cb + b);
    int32x2_t vk = vld1_s32(kb + b);
    float64x2_t vc64 = neq_mask_f64(vk, kinda);
    float64x2_t vc = vbslq_f64(vreinterpretq_u64_f64(vc64), vone, vmeghalf);

    float64x2_t den = vaddq_f64(r2, veps2);
    float64x2_t inv;
#if USE_RECIP
    inv = vrecpeq_f64(den);
    inv = vmulq_f64(inv, vrecpsq_f64(den, inv));
    inv = vmulq_f64(inv, vrecpsq_f64(den, inv));
    inv = vmulq_f64(inv, vrecpsq_f64(den, inv));
#else
    inv = vdivq_f64(vone, den);
#endif
    float64x2_t u = vmulq_f64(r2, vinvc2);
    float64x2_t s = vsubq_f64(vone, u);

    float64x2_t A = vmulq_f64(vrep, vmb);
    float64x2_t B = vmulq_f64(vmulq_f64(vatt, vcb), vc);
    float64x2_t Ai = vmulq_f64(A, inv);
    float64x2_t C = vsubq_f64(Ai, B);
    float64x2_t G = vaddq_f64(Ai, C);
    float64x2_t w = vmulq_f64(s, inv);
    float64x2_t wc = vmulq_f64(w, C);

    float64x2_t phi = vmulq_f64(s, wc);
    float64x2_t wwG = vmulq_f64(vmulq_f64(w, w), G);
    float64x2_t f_over_r = vfmaq_f64(vmulq_f64(vtwo, wwG), v4invc2, wc);

    phi = vbslq_f64(active, phi, vzero);
    f_over_r = vbslq_f64(active, f_over_r, vzero);

    *venergy = vaddq_f64(*venergy, phi);

    float64x2_t fx = vmulq_f64(f_over_r, dx);
    float64x2_t fy = vmulq_f64(f_over_r, dy);
    float64x2_t fz = vmulq_f64(f_over_r, dz);

    *vfxa = vaddq_f64(*vfxa, fx);
    *vfya = vaddq_f64(*vfya, fy);
    *vfza = vaddq_f64(*vfza, fz);

    vst1q_f64(fx_b + b, vsubq_f64(vld1q_f64(fx_b + b), fx));
    vst1q_f64(fy_b + b, vsubq_f64(vld1q_f64(fy_b + b), fy));
    vst1q_f64(fz_b + b, vsubq_f64(vld1q_f64(fz_b + b), fz));
}

static inline void interact_range_neon(
    const GridCtx *g,
    int32_t a,
    int32_t b0,
    int32_t b1,
    double shx, double shy, double shz,
    double * __restrict fx_b,
    double * __restrict fy_b,
    double * __restrict fz_b,
    VecAcc *acc
) {
    const double cutoff2 = g->cutoff2;
    const double eps2 = g->eps2;
    const double inv_cutoff2 = g->inv_cutoff2;

    const double axv = g->x[a], ayv = g->y[a], azv = g->z[a];
    const double repa = g->rep[a];
    const double atta = g->att[a];
    const int32_t kinda = g->kind[a];
    const double * __restrict xb = g->x;
    const double * __restrict yb = g->y;
    const double * __restrict zb = g->z;
    const double * __restrict mb = g->mass;
    const double * __restrict cb = g->charge;
    const int32_t * __restrict kb = g->kind;

    const float64x2_t vax = vdupq_n_f64(axv + shx);
    const float64x2_t vay = vdupq_n_f64(ayv + shy);
    const float64x2_t vaz = vdupq_n_f64(azv + shz);
    const float64x2_t vcut2 = vdupq_n_f64(cutoff2);
    const float64x2_t veps2 = vdupq_n_f64(eps2);
    const float64x2_t vinvc2 = vdupq_n_f64(inv_cutoff2);
    const float64x2_t v4invc2 = vdupq_n_f64(4.0 * inv_cutoff2);
    const float64x2_t vrep = vdupq_n_f64(repa);
    const float64x2_t vatt = vdupq_n_f64(atta);
    const float64x2_t vtwo = vdupq_n_f64(2.0);
    const float64x2_t vone = vdupq_n_f64(1.0);
    const float64x2_t vzero = vdupq_n_f64(0.0);
    const float64x2_t vmeghalf = vdupq_n_f64(-0.5);

    float64x2_t vfx_a0 = vdupq_n_f64(0.0);
    float64x2_t vfy_a0 = vdupq_n_f64(0.0);
    float64x2_t vfz_a0 = vdupq_n_f64(0.0);
    float64x2_t ve0 = vdupq_n_f64(0.0);
#if FOUR_WIDE
    float64x2_t vfx_a1 = vdupq_n_f64(0.0);
    float64x2_t vfy_a1 = vdupq_n_f64(0.0);
    float64x2_t vfz_a1 = vdupq_n_f64(0.0);
    float64x2_t ve1 = vdupq_n_f64(0.0);
#endif

    int32_t b = b0;
#if FOUR_WIDE
    for (; b + 3 < b1; b += 4) {
        interact_block2(vax, vay, vaz, vcut2, veps2, vinvc2, v4invc2, vrep, vatt,
                        vtwo, vone, vzero, vmeghalf, kinda,
                        xb, yb, zb, mb, cb, kb, b,
                        &vfx_a0, &vfy_a0, &vfz_a0, &ve0, fx_b, fy_b, fz_b);
        interact_block2(vax, vay, vaz, vcut2, veps2, vinvc2, v4invc2, vrep, vatt,
                        vtwo, vone, vzero, vmeghalf, kinda,
                        xb, yb, zb, mb, cb, kb, b + 2,
                        &vfx_a1, &vfy_a1, &vfz_a1, &ve1, fx_b, fy_b, fz_b);
    }
#endif
    for (; b + 1 < b1; b += 2) {
        interact_block2(vax, vay, vaz, vcut2, veps2, vinvc2, v4invc2, vrep, vatt,
                        vtwo, vone, vzero, vmeghalf, kinda,
                        xb, yb, zb, mb, cb, kb, b,
                        &vfx_a0, &vfy_a0, &vfz_a0, &ve0, fx_b, fy_b, fz_b);
    }

    acc->e = vaddq_f64(acc->e, ve0);
    acc->fx = vaddq_f64(acc->fx, vfx_a0);
    acc->fy = vaddq_f64(acc->fy, vfy_a0);
    acc->fz = vaddq_f64(acc->fz, vfz_a0);
#if FOUR_WIDE
    acc->e = vaddq_f64(acc->e, ve1);
    acc->fx = vaddq_f64(acc->fx, vfx_a1);
    acc->fy = vaddq_f64(acc->fy, vfy_a1);
    acc->fz = vaddq_f64(acc->fz, vfz_a1);
#endif

    /* scalar tail: accumulate into lane 0 of the vector accumulators */
    const double axs = axv + shx, ays = ayv + shy, azs = azv + shz;
    double te = 0.0, tfx = 0.0, tfy = 0.0, tfz = 0.0;
    int tail_ran = 0;
    for (; b < b1; ++b) {
        tail_ran = 1;
        double dx = axs - xb[b];
        double dy = ays - yb[b];
        double dz = azs - zb[b];
        double r2 = dx * dx + dy * dy + dz * dz;
        if (!(r2 < cutoff2)) continue;

        double inv = 1.0 / (r2 + eps2);
        double u = r2 * inv_cutoff2;
        double s = 1.0 - u;
        double A = repa * mb[b];
        double c = (kinda == kb[b]) ? 1.0 : -0.5;
        double B = atta * cb[b] * c;
        double Ai = A * inv;
        double C = Ai - B;
        double G = Ai + C;
        double w = s * inv;
        double wc = w * C;
        double phi = s * wc;
        double f_over_r = 4.0 * inv_cutoff2 * wc + 2.0 * w * w * G;
        double fx = f_over_r * dx;
        double fy = f_over_r * dy;
        double fz = f_over_r * dz;
        te += phi;
        tfx += fx;
        tfy += fy;
        tfz += fz;
        fx_b[b] -= fx;
        fy_b[b] -= fy;
        fz_b[b] -= fz;
    }
    if (tail_ran) {
        /* fold tail scalars into lane 0 only (lane 1 must stay 0) */
        acc->e = vaddq_f64(acc->e, vsetq_lane_f64(te, vzero, 0));
        acc->fx = vaddq_f64(acc->fx, vsetq_lane_f64(tfx, vzero, 0));
        acc->fy = vaddq_f64(acc->fy, vsetq_lane_f64(tfy, vzero, 0));
        acc->fz = vaddq_f64(acc->fz, vsetq_lane_f64(tfz, vzero, 0));
    }
}
#endif /* USE_NEON */

#if !USE_NEON
static inline void interact_range_scalar(
    const GridCtx *g,
    int32_t a,
    int32_t b0,
    int32_t b1,
    double shx, double shy, double shz,
    double * __restrict fx_b,
    double * __restrict fy_b,
    double * __restrict fz_b,
    LaneAcc *acc
) {
    const double cutoff2 = g->cutoff2;
    const double eps2 = g->eps2;
    const double inv_cutoff2 = g->inv_cutoff2;

    const double axv = g->x[a] + shx, ayv = g->y[a] + shy, azv = g->z[a] + shz;
    const double repa = g->rep[a];
    const double atta = g->att[a];
    const int32_t kinda = g->kind[a];
    const double * __restrict xb = g->x;
    const double * __restrict yb = g->y;
    const double * __restrict zb = g->z;
    const double * __restrict mb = g->mass;
    const double * __restrict cb = g->charge;
    const int32_t * __restrict kb = g->kind;

    double fxa = 0.0, fya = 0.0, fza = 0.0, e = 0.0;

    for (int32_t b = b0; b < b1; ++b) {
        double dx = axv - xb[b];
        double dy = ayv - yb[b];
        double dz = azv - zb[b];
        double r2 = dx * dx + dy * dy + dz * dz;
        if (!(r2 < cutoff2)) continue;

        double inv = 1.0 / (r2 + eps2);
        double u = r2 * inv_cutoff2;
        double s = 1.0 - u;
        double A = repa * mb[b];
        double c = (kinda == kb[b]) ? 1.0 : -0.5;
        double B = atta * cb[b] * c;
        double Ai = A * inv;
        double C = Ai - B;
        double G = Ai + C;
        double w = s * inv;
        double wc = w * C;
        double phi = s * wc;
        double f_over_r = 4.0 * inv_cutoff2 * wc + 2.0 * w * w * G;
        double fx = f_over_r * dx;
        double fy = f_over_r * dy;
        double fz = f_over_r * dz;
        e += phi;
        fxa += fx;
        fya += fy;
        fza += fz;
        fx_b[b] -= fx;
        fy_b[b] -= fy;
        fz_b[b] -= fz;
    }

    acc->fx += fxa;
    acc->fy += fya;
    acc->fz += fza;
    acc->e += e;
}
#endif /* !USE_NEON */


/* ------------------------------------------------------------------ */
/* Persistent workspace                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    double *x, *y, *z, *mass, *charge, *rep, *att;
    int32_t *kind;
    int32_t *orig;
    int32_t *cell_start, *cell_count, *cursor;
    size_t cell_cap; /* cells */
    int32_t *part_cell;
    size_t part_cell_cap;
    Task *tasks;
    size_t tasks_cap;
    double *tfx, *tfy, *tfz;
    double *tenergy;
    size_t force_cap; /* doubles per thread */
    size_t n_cap;
    int nt_cap;
} Workspace;

static Workspace g_ws;

/* ------------------------------------------------------------------ */
/* Persistent thread pool                                              */
/* ------------------------------------------------------------------ */

static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_entry_mu = PTHREAD_MUTEX_INITIALIZER; /* serialise public entry */
static pthread_mutex_t g_run_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_run_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_done_cv = PTHREAD_COND_INITIALIZER;

static int g_pool_nt = 1;
static pthread_t g_pool_threads[MAX_THREADS];

static GridCtx * volatile g_job = NULL;
static uint64_t g_grid_gen = 0;
static uint64_t g_red_gen = 0;
static int g_workers_done = 0;
static int g_red_done = 0;
static int g_workers_needed = 0;

static int determine_nt(int32_t n) {
    long nprocs = sysconf(_SC_NPROCESSORS_ONLN);
    int nt;
    if (nprocs < 1 || n < 1024) {
        nt = 1;
    } else {
        nt = (int)nprocs;
        if (nt > MAX_THREADS) nt = MAX_THREADS;
    }
    if (nt < 1) nt = 1;
    return nt;
}

static void pool_init(void) {
    g_pool_nt = determine_nt(2000 * MAX_THREADS);
    if (g_pool_nt > MAX_THREADS) g_pool_nt = MAX_THREADS;
    if (g_pool_nt < 2) { g_pool_nt = 1; return; }
}

static void do_grid_worker(GridCtx *g, int tid) {
    const int32_t n = g->n;
    double * __restrict fx_t = g->tfx + (size_t)tid * (size_t)n;
    double * __restrict fy_t = g->tfy + (size_t)tid * (size_t)n;
    double * __restrict fz_t = g->tfz + (size_t)tid * (size_t)n;
    const int32_t nc = g->nc;
    const double L = g->L;
    const int32_t *cs = g->cell_start;
    const int32_t ntasks = g->ntasks;
    const Task *tasks = g->tasks;
    const int use_shift = (nc >= 4);

    double energy = 0.0;

    for (;;) {
        int t = atomic_fetch_add_explicit(&g->next_task, 1, memory_order_relaxed);
        if (t >= ntasks) break;
        Task task = tasks[t];
        const int32_t A = task.cell;
        const int32_t az = A % nc;
        const int32_t tmp = A / nc;
        const int32_t ay = tmp % nc;
        const int32_t ax = tmp / nc;
        const int32_t a_end = cs[A + 1];

        int32_t nb_first[13], nb_last[13];
        double shx[13], shy[13], shz[13];
        for (int k = 0; k < 13; ++k) {
            int32_t lx = ax + NB_OFF[k][0];
            int32_t ly = ay + NB_OFF[k][1];
            int32_t lz = az + NB_OFF[k][2];
            int32_t bx = wrap_axis(lx, nc);
            int32_t by = wrap_axis(ly, nc);
            int32_t bz = wrap_axis(lz, nc);
            int32_t B = (bx * nc + by) * nc + bz;
            nb_first[k] = cs[B];
            nb_last[k] = cs[B + 1];
            shx[k] = (lx < 0) ? L : (lx >= nc ? -L : 0.0);
            shy[k] = (ly < 0) ? L : (ly >= nc ? -L : 0.0);
            shz[k] = (lz < 0) ? L : (lz >= nc ? -L : 0.0);
        }

        for (int32_t a = task.begin; a < task.end; ++a) {
            if (use_shift) {
#if USE_NEON
                VecAcc vacc;
                vacc.fx = vacc.fy = vacc.fz = vacc.e = vdupq_n_f64(0.0);
                if (a + 1 < a_end) {
                    interact_range_neon(g, a, a + 1, a_end, 0.0, 0.0, 0.0, fx_t, fy_t, fz_t, &vacc);
                }
                for (int k = 0; k < 13; ++k) {
                    int32_t b0 = nb_first[k], b1 = nb_last[k];
                    if (b0 < b1) {
                        interact_range_neon(g, a, b0, b1, shx[k], shy[k], shz[k], fx_t, fy_t, fz_t, &vacc);
                    }
                }
                fx_t[a] += vgetq_lane_f64(vacc.fx, 0) + vgetq_lane_f64(vacc.fx, 1);
                fy_t[a] += vgetq_lane_f64(vacc.fy, 0) + vgetq_lane_f64(vacc.fy, 1);
                fz_t[a] += vgetq_lane_f64(vacc.fz, 0) + vgetq_lane_f64(vacc.fz, 1);
                energy += vgetq_lane_f64(vacc.e, 0) + vgetq_lane_f64(vacc.e, 1);
#else
                LaneAcc acc = { 0.0, 0.0, 0.0, 0.0 };
                if (a + 1 < a_end) {
                    interact_range_scalar(g, a, a + 1, a_end, 0.0, 0.0, 0.0, fx_t, fy_t, fz_t, &acc);
                }
                for (int k = 0; k < 13; ++k) {
                    int32_t b0 = nb_first[k], b1 = nb_last[k];
                    if (b0 < b1) {
                        interact_range_scalar(g, a, b0, b1, shx[k], shy[k], shz[k], fx_t, fy_t, fz_t, &acc);
                    }
                }
                fx_t[a] += acc.fx;
                fy_t[a] += acc.fy;
                fz_t[a] += acc.fz;
                energy += acc.e;
#endif
            } else {
                LaneAcc acc = { 0.0, 0.0, 0.0, 0.0 };
                const double half_L = 0.5 * L;
                for (int32_t b = (a + 1 < a_end ? a + 1 : a_end); b < a_end; ++b) {
                    double dx = g->x[a] - g->x[b];
                    double dy = g->y[a] - g->y[b];
                    double dz = g->z[a] - g->z[b];
                    if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
                    if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
                    if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;
                    double r2 = dx * dx + dy * dy + dz * dz;
                    if (!(r2 < g->cutoff2)) continue;
                    double inv = 1.0 / (r2 + g->eps2);
                    double u = r2 * g->inv_cutoff2;
                    double s = 1.0 - u;
                    double A2 = g->rep[a] * g->mass[b];
                    double c = (g->kind[a] == g->kind[b]) ? 1.0 : -0.5;
                    double B2 = g->att[a] * g->charge[b] * c;
                    double Ai = A2 * inv;
                    double C = Ai - B2;
                    double G = Ai + C;
                    double w = s * inv;
                    double wc = w * C;
                    double phi = s * wc;
                    double f_over_r = 4.0 * g->inv_cutoff2 * wc + 2.0 * w * w * G;
                    double fx = f_over_r * dx, fy = f_over_r * dy, fz = f_over_r * dz;
                    acc.e += phi; acc.fx += fx; acc.fy += fy; acc.fz += fz;
                    fx_t[b] -= fx; fy_t[b] -= fy; fz_t[b] -= fz;
                }
                for (int k = 0; k < 13; ++k) {
                    int32_t b0 = nb_first[k], b1 = nb_last[k];
                    for (int32_t b = b0; b < b1; ++b) {
                        double dx = g->x[a] - g->x[b];
                        double dy = g->y[a] - g->y[b];
                        double dz = g->z[a] - g->z[b];
                        if (dx >= half_L) dx -= L; else if (dx < -half_L) dx += L;
                        if (dy >= half_L) dy -= L; else if (dy < -half_L) dy += L;
                        if (dz >= half_L) dz -= L; else if (dz < -half_L) dz += L;
                        double r2 = dx * dx + dy * dy + dz * dz;
                        if (!(r2 < g->cutoff2)) continue;
                        double inv = 1.0 / (r2 + g->eps2);
                        double u = r2 * g->inv_cutoff2;
                        double s = 1.0 - u;
                        double A2 = g->rep[a] * g->mass[b];
                        double c = (g->kind[a] == g->kind[b]) ? 1.0 : -0.5;
                        double B2 = g->att[a] * g->charge[b] * c;
                        double Ai = A2 * inv;
                        double C = Ai - B2;
                        double G = Ai + C;
                        double w = s * inv;
                        double wc = w * C;
                        double phi = s * wc;
                        double f_over_r = 4.0 * g->inv_cutoff2 * wc + 2.0 * w * w * G;
                        double fx = f_over_r * dx, fy = f_over_r * dy, fz = f_over_r * dz;
                        acc.e += phi; acc.fx += fx; acc.fy += fy; acc.fz += fz;
                        fx_t[b] -= fx; fy_t[b] -= fy; fz_t[b] -= fz;
                    }
                }
                fx_t[a] += acc.fx;
                fy_t[a] += acc.fy;
                fz_t[a] += acc.fz;
                energy += acc.e;
            }
        }
    }

    g->tenergy[tid] = energy;
}

/* Parallel reduction of private forces + scatter. */
static void do_reduce_worker(GridCtx *g, int tid) {
    (void)tid;
    const int32_t n = g->n;
    const int act = g->nt;
    const int nred = g->n_red;
    const double * __restrict tfx = g->tfx;
    const double * __restrict tfy = g->tfy;
    const double * __restrict tfz = g->tfz;
    const int32_t * __restrict orig = g->orig;
    Force3D * __restrict out = g->out_forces;
    const size_t nn = (size_t)n;

    for (;;) {
        long r = atomic_fetch_add_explicit(&g->next_red, 1, memory_order_relaxed);
        if (r >= nred) break;
        int32_t k0 = (int32_t)((long)r * n / nred);
        int32_t k1 = (int32_t)((long)(r + 1) * n / nred);
        if (r + 1 == nred) k1 = n;
        int32_t k = k0;
#if USE_NEON
        for (; k + 1 < k1; k += 2) {
            /* tf[t*nn + k] and tf[t*nn + k+1] are 2 contiguous Force3D:
               de-interleave 6 doubles into fx,fy,fz 2-lane vectors */
            float64x2_t fx = vld1q_f64(tfx + k);
            float64x2_t fy = vld1q_f64(tfy + k);
            float64x2_t fz = vld1q_f64(tfz + k);
            for (int t = 1; t < act; ++t) {
                size_t idx = (size_t)t * nn + (size_t)k;
                fx = vaddq_f64(fx, vld1q_f64(tfx + idx));
                fy = vaddq_f64(fy, vld1q_f64(tfy + idx));
                fz = vaddq_f64(fz, vld1q_f64(tfz + idx));
            }
            double bx0 = vgetq_lane_f64(fx, 0), bx1 = vgetq_lane_f64(fx, 1);
            double by0 = vgetq_lane_f64(fy, 0), by1 = vgetq_lane_f64(fy, 1);
            double bz0 = vgetq_lane_f64(fz, 0), bz1 = vgetq_lane_f64(fz, 1);
            int32_t oi0 = orig[k], oi1 = orig[k + 1];
            out[oi0].fx = bx0; out[oi0].fy = by0; out[oi0].fz = bz0;
            out[oi1].fx = bx1; out[oi1].fy = by1; out[oi1].fz = bz1;
        }
#endif
        for (; k < k1; ++k) {
            double bx = tfx[k], by = tfy[k], bz = tfz[k];
            for (int t = 1; t < act; ++t) {
                size_t idx = (size_t)t * nn + (size_t)k;
                bx += tfx[idx]; by += tfy[idx]; bz += tfz[idx];
            }
            int32_t oi = orig[k];
            out[oi].fx = bx; out[oi].fy = by; out[oi].fz = bz;
        }
    }
    (void)nn;
}

static void worker_main(int tid) {
    uint64_t seen_grid = 0, seen_red = 0;
    pthread_mutex_lock(&g_run_mu);
    for (;;) {
        while (g_grid_gen == seen_grid) {
            pthread_cond_wait(&g_run_cv, &g_run_mu);
        }
        seen_grid = g_grid_gen;
        GridCtx *g = g_job;
        int needed = (tid < g->nt);
        pthread_mutex_unlock(&g_run_mu);

        if (needed) {
            do_grid_worker(g, tid);
        }

        pthread_mutex_lock(&g_run_mu);
        g_workers_done++;
        if (g_workers_done >= g_workers_needed) {
            pthread_cond_signal(&g_done_cv);
        }
        while (g_red_gen == seen_red) {
            pthread_cond_wait(&g_run_cv, &g_run_mu);
        }
        seen_red = g_red_gen;
        pthread_mutex_unlock(&g_run_mu);

        if (needed) {
            do_reduce_worker(g, tid);
        }

        pthread_mutex_lock(&g_run_mu);
        g_red_done++;
        if (g_red_done >= g_workers_needed) {
            pthread_cond_signal(&g_done_cv);
        }
    }
}

static void *worker_entry(void *arg) {
    int tid = (int)(intptr_t)arg;
    worker_main(tid);
    return NULL;
}

static int ensure_ws(size_t n, size_t ncells, int nthreads) {
    Workspace *ws = &g_ws;
    int ok = 1;

    if (ws->n_cap < n) {
        size_t nn = n + n / 4 + 64;
        double *x = realloc(ws->x, nn * sizeof(double));
        double *y = realloc(ws->y, nn * sizeof(double));
        double *z = realloc(ws->z, nn * sizeof(double));
        double *mass = realloc(ws->mass, nn * sizeof(double));
        double *charge = realloc(ws->charge, nn * sizeof(double));
        double *rep = realloc(ws->rep, nn * sizeof(double));
        double *att = realloc(ws->att, nn * sizeof(double));
        int32_t *kind = realloc(ws->kind, nn * sizeof(int32_t));
        int32_t *orig = realloc(ws->orig, nn * sizeof(int32_t));
        if (!x || !y || !z || !mass || !charge || !rep || !att || !kind || !orig) {
            ok = 0;
        } else {
            ws->x = x; ws->y = y; ws->z = z; ws->mass = mass; ws->charge = charge;
            ws->rep = rep; ws->att = att; ws->kind = kind; ws->orig = orig;
            ws->n_cap = nn;
        }
    }
    if (ok && ws->part_cell_cap < n) {
        size_t nn = n + n / 4 + 64;
        int32_t *pc = realloc(ws->part_cell, nn * sizeof(int32_t));
        if (!pc) ok = 0; else { ws->part_cell = pc; ws->part_cell_cap = nn; }
    }
    if (ok && ws->cell_cap < ncells) {
        int32_t *cs = realloc(ws->cell_start, (ncells + 1) * sizeof(int32_t));
        int32_t *cc = realloc(ws->cell_count, ncells * sizeof(int32_t));
        int32_t *cu = realloc(ws->cursor, ncells * sizeof(int32_t));
        if (!cs || !cc || !cu) ok = 0;
        else {
            ws->cell_start = cs; ws->cell_count = cc; ws->cursor = cu;
            ws->cell_cap = ncells;
        }
    }
    if (ok && ws->tasks_cap < n + 16) {
        size_t cap = n + 16;
        Task *tk = realloc(ws->tasks, cap * sizeof(Task));
        if (!tk) ok = 0; else { ws->tasks = tk; ws->tasks_cap = cap; }
    }
    if (ok && ws->force_cap < (size_t)nthreads * n) {
        size_t need = (size_t)nthreads * n;
        size_t cap = need + need / 4 + 256;
        double *tfx = realloc(ws->tfx, cap * sizeof(double));
        double *tfy = realloc(ws->tfy, cap * sizeof(double));
        double *tfz = realloc(ws->tfz, cap * sizeof(double));
        if (!tfx || !tfy || !tfz) ok = 0;
        else {
            ws->tfx = tfx; ws->tfy = tfy; ws->tfz = tfz;
            ws->force_cap = cap;
        }
    }
    if (ok && ws->nt_cap < nthreads) {
        double *te = realloc(ws->tenergy, (size_t)nthreads * sizeof(double));
        if (!te) ok = 0; else { ws->tenergy = te; ws->nt_cap = nthreads; }
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/* Grid construction                                                   */
/* ------------------------------------------------------------------ */

static int choose_nc(int32_t n, const SimParams *params) {
    const double L = params->box_len;
    const double cutoff = params->cutoff;
    int32_t nc = (int32_t)floor(L / cutoff);
    if (nc < 3) return 0;
    while (nc > 3 && (double)L / (double)nc < cutoff) nc--;

    size_t max_cells = (size_t)n * 8;
    if (max_cells < 512) max_cells = 512;

    for (;;) {
        if (nc <= 3) break;
        size_t c = (size_t)nc;
        if (c > max_cells / c || c * c > max_cells / c || c * c * c > max_cells) {
            nc = (nc * 3) / 4;
            if (nc < 3) nc = 3;
            continue;
        }
        break;
    }
    size_t c = (size_t)nc;
    if (c * c * c > max_cells) return 0;
    return nc;
}

typedef struct {
    double w;
    int32_t cell;
    int32_t begin, end;
} TaskW;

static int cmp_task_desc(const void *a, const void *b) {
    double wa = ((const TaskW *)a)->w;
    double wb = ((const TaskW *)b)->w;
    if (wa < wb) return 1;
    if (wa > wb) return -1;
    return 0;
}

static int build_grid(
    GridCtx *g,
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    int nthreads
) {
    const double L = params->box_len;
    const double cutoff = params->cutoff;
    const int32_t nc = choose_nc(n, params);
    if (nc < 3) return 0;
    const size_t ncells = (size_t)nc * (size_t)nc * (size_t)nc;

    if (!ensure_ws((size_t)n, ncells, nthreads)) return 0;
    Workspace *ws = &g_ws;

    g->n = n;
    g->L = L;
    g->cutoff2 = cutoff * cutoff;
    g->eps2 = params->eps2;
    g->inv_cutoff2 = 1.0 / g->cutoff2;
    g->nc = nc;

    int32_t *cell_count = ws->cell_count;
    int32_t *cell_start = ws->cell_start;
    int32_t *cursor = ws->cursor;
    int32_t *part_cell = ws->part_cell;

    memset(cell_count, 0, ncells * sizeof(int32_t));

    const double scale = (double)nc / L;
    for (int32_t i = 0; i < n; ++i) {
        double px = particles[i].x * scale;
        double py = particles[i].y * scale;
        double pz = particles[i].z * scale;
        int32_t ix = (int32_t)px;
        int32_t iy = (int32_t)py;
        int32_t iz = (int32_t)pz;
        ix = ix < 0 ? 0 : (ix >= nc ? nc - 1 : ix);
        iy = iy < 0 ? 0 : (iy >= nc ? nc - 1 : iy);
        iz = iz < 0 ? 0 : (iz >= nc ? nc - 1 : iz);
        int32_t cell = (ix * nc + iy) * nc + iz;
        part_cell[i] = cell;
        cell_count[cell]++;
    }

    /* prefix sum */
    int32_t acc = 0;
    for (size_t c = 0; c < ncells; ++c) {
        cell_start[c] = acc;
        cursor[c] = acc;
        acc += cell_count[c];
    }
    cell_start[ncells] = acc;

    /* scatter into sorted SoA */
    const double k_rep = params->k_rep;
    const double k_att = params->k_att;
    double *x = ws->x, *y = ws->y, *z = ws->z;
    double *mass = ws->mass, *charge = ws->charge;
    double *rep = ws->rep, *att = ws->att;
    int32_t *kind = ws->kind, *orig = ws->orig;
    for (int32_t i = 0; i < n; ++i) {
        int32_t cell = part_cell[i];
        int32_t pos = cursor[cell]++;
        x[pos] = particles[i].x;
        y[pos] = particles[i].y;
        z[pos] = particles[i].z;
        mass[pos] = particles[i].mass;
        charge[pos] = particles[i].charge;
        rep[pos] = k_rep * particles[i].mass;
        att[pos] = k_att * particles[i].charge;
        kind[pos] = particles[i].kind;
        orig[pos] = i;
    }

    g->x = x; g->y = y; g->z = z;
    g->mass = mass; g->charge = charge;
    g->rep = rep; g->att = att;
    g->kind = kind; g->orig = orig;
    g->cell_start = cell_start;

    /* build tasks */
    Task *tasks = ws->tasks;
    int32_t nt = 0;
    double *cell_work = NULL; /* computed inline, no extra malloc */
    (void)cell_work;

    /* count upper bound */
    int32_t max_tasks = 0;
    for (size_t c = 0; c < ncells; ++c) {
        int32_t cnt = cell_start[c + 1] - cell_start[c];
        if (cnt > 0) max_tasks += (cnt + TASK_CHUNK - 1) / TASK_CHUNK;
    }
    if (max_tasks < 1) max_tasks = 1;
    if ((size_t)max_tasks > ws->tasks_cap) {
        Task *tk = realloc(ws->tasks, (size_t)max_tasks * sizeof(Task));
        if (!tk) return 0;
        ws->tasks = tk;
        ws->tasks_cap = (size_t)max_tasks;
        tasks = tk;
    }

    double total_w = 0.0;
    double max_w = 0.0;
    for (int32_t cx = 0; cx < nc; ++cx) {
        for (int32_t cy = 0; cy < nc; ++cy) {
            for (int32_t cz = 0; cz < nc; ++cz) {
                int32_t c = (cx * nc + cy) * nc + cz;
                int32_t s = cell_start[c];
                int32_t e = cell_start[c + 1];
                int32_t cnt = e - s;
                if (cnt <= 0) continue;
                long nb_sum = 0;
                for (int k = 0; k < 13; ++k) {
                    int32_t bx = wrap_axis(cx + NB_OFF[k][0], nc);
                    int32_t by = wrap_axis(cy + NB_OFF[k][1], nc);
                    int32_t bz = wrap_axis(cz + NB_OFF[k][2], nc);
                    int32_t B = (bx * nc + by) * nc + bz;
                    nb_sum += cell_start[B + 1] - cell_start[B];
                }
                for (int32_t a = s; a < e; a += TASK_CHUNK) {
                    int32_t end = a + TASK_CHUNK;
                    if (end > e) end = e;
                    int32_t m = end - a; /* particles in task */
                    double nw = (double)m * (double)nb_sum;
                    double same = (double)m * (2.0 * (double)(e - a) - (double)m - 1.0) * 0.5;
                    double w = nw + same;
                    tasks[nt].cell = c;
                    tasks[nt].begin = a;
                    tasks[nt].end = end;
                    tasks[nt].weight = w;
                    total_w += w;
                    if (w > max_w) max_w = w;
                    ++nt;
                }
            }
        }
    }
    if (nt < 1) nt = 1;
    g->tasks = tasks;
    g->ntasks = nt;
    atomic_init(&g->next_task, 0);

    /* weighted descending sort only when skewed */
    double avg_w = total_w / (double)nt;
    if (nt > 1 && max_w > 8.0 * avg_w) {
        TaskW *tw = (TaskW *)malloc((size_t)nt * sizeof(TaskW));
        if (tw) {
            for (int32_t i = 0; i < nt; ++i) {
                tw[i].w = tasks[i].weight;
                tw[i].cell = tasks[i].cell;
                tw[i].begin = tasks[i].begin;
                tw[i].end = tasks[i].end;
            }
            qsort(tw, (size_t)nt, sizeof(TaskW), cmp_task_desc);
            for (int32_t i = 0; i < nt; ++i) {
                tasks[i].cell = tw[i].cell;
                tasks[i].begin = tw[i].begin;
                tasks[i].end = tw[i].end;
                tasks[i].weight = tw[i].w;
            }
            free(tw);
        }
    }

    return 1;
}

/* ------------------------------------------------------------------ */
/* Public entry                                                        */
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

    if (n == 1) {
        out_forces[0].fx = 0.0;
        out_forces[0].fy = 0.0;
        out_forces[0].fz = 0.0;
        return 0.0;
    }

    /* small inputs or nc<2: scalar O(N^2) */
    if (n < 64) {
        return fallback_naive(n, particles, params, out_forces);
    }

    pthread_mutex_lock(&g_entry_mu);
    pthread_once(&g_pool_once, pool_init);

    GridCtx g;
    memset(&g, 0, sizeof(g));

    /* ensure pool threads exist once */
#if !NO_POOL
    if (g_pool_nt > 1 && g_workers_needed == 0) {
        for (int t = 1; t < g_pool_nt; ++t) {
            if (pthread_create(&g_pool_threads[t], NULL, worker_entry, (void *)(intptr_t)t) != 0) {
                g_pool_nt = t; /* keep only created threads */
                break;
            }
        }
        g_workers_needed = g_pool_nt - 1;
    }
#else
    g_pool_nt = 1;
    g_workers_needed = 0;
#endif

    int nt = determine_nt(n);
    if (nt > g_pool_nt) nt = g_pool_nt;

    if (!build_grid(&g, n, particles, params, nt)) {
        pthread_mutex_unlock(&g_entry_mu);
        return fallback_naive(n, particles, params, out_forces);
    }

    /* allocate / reuse per-thread forces and clear current region */
    size_t alloc_doubles = (size_t)nt * (size_t)n;
    double *tfx = g_ws.tfx, *tfy = g_ws.tfy, *tfz = g_ws.tfz;
    double *tenergy = g_ws.tenergy;
    memset(tfx, 0, alloc_doubles * sizeof(double));
    memset(tfy, 0, alloc_doubles * sizeof(double));
    memset(tfz, 0, alloc_doubles * sizeof(double));
    memset(tenergy, 0, (size_t)nt * sizeof(double));

    g.tfx = tfx; g.tfy = tfy; g.tfz = tfz; g.tenergy = tenergy;
    g.nt = nt;
    g.out_forces = out_forces;
    {
        int nred = (n + 255) / 256;
        if (nred < nt * 4) nred = nt * 4;
        if (nred > n / 2) nred = n / 2;
        if (nred < 1) nred = 1;
        g.n_red = nred;
        atomic_init(&g.next_red, 0);
    }

    if (nt == 1) {
        do_grid_worker(&g, 0);
        do_reduce_worker(&g, 0);
    } else {
        pthread_mutex_lock(&g_run_mu);
        g_job = &g;
        g_workers_done = 0;
        g_red_done = 0;
        g_grid_gen++;
        pthread_cond_broadcast(&g_run_cv);
        pthread_mutex_unlock(&g_run_mu);

        do_grid_worker(&g, 0);

        pthread_mutex_lock(&g_run_mu);
        while (g_workers_done < g_workers_needed) {
            pthread_cond_wait(&g_done_cv, &g_run_mu);
        }
        g_red_gen++;
        pthread_cond_broadcast(&g_run_cv);
        pthread_mutex_unlock(&g_run_mu);

        do_reduce_worker(&g, 0);

        pthread_mutex_lock(&g_run_mu);
        while (g_red_done < g_workers_needed) {
            pthread_cond_wait(&g_done_cv, &g_run_mu);
        }
        pthread_mutex_unlock(&g_run_mu);
    }

    double total_energy = 0.0;
    for (int t = 0; t < nt; ++t) total_energy += tenergy[t];

    pthread_mutex_unlock(&g_entry_mu);
    return total_energy;
}
