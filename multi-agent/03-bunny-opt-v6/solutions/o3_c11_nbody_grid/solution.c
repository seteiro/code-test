#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "contract.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define USE_NEON 1
#else
#define USE_NEON 0
#endif

#define MAX_GRID_DIM 64
#define MAX_THREADS 16

typedef struct {
    int32_t j_start;
    int32_t j_end;
    double sx;
    double sy;
    double sz;
} ForwardStrip;

typedef struct {
    double *px;
    double *py;
    double *pz;
    double *pm;
    double *pq;
    double *pk;
    int32_t *orig_idx;
    int32_t *p_cell;
    int32_t cap_n;

    int32_t *cell_start;
    int32_t *cell_write;
    int32_t *active_cells;
    int32_t *light_cells;
    int32_t cap_cells;

    // Per-thread force accumulators: [t * stride + s] for fx, fy, fz
    double *tfx;
    double *tfy;
    double *tfz;
    int32_t cap_tbuf_stride;
    int32_t cap_tbuf_threads;
} ScratchArena;

typedef struct {
    const ScratchArena *arena;
    Force3D *out_forces;
    int32_t n;
    int32_t tbuf_stride;
    int32_t num_threads;
    int32_t grid_n;
    int32_t num_active;
    int32_t batch_size;
    int32_t phase; // 0 = compute forces, 1 = parallel reduce
    double box_len;
    double cutoff2;
    double inv_cutoff2;
    double four_inv_rc2;
    double eps2;
    double k_rep;
    double k_att;
    _Atomic int32_t next_active;
    double thread_energy[MAX_THREADS];
} GridJob;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t start_cv;
    pthread_cond_t done_cv;
    pthread_t threads[MAX_THREADS];
    int32_t num_threads;
    int32_t initialized;
    uint64_t epoch;
    int32_t remaining;
    GridJob *job;
} ThreadPool;

static ScratchArena g_arena = {0};
static ThreadPool g_pool = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .start_cv = PTHREAD_COND_INITIALIZER,
    .done_cv = PTHREAD_COND_INITIALIZER,
    .num_threads = 1,
    .initialized = 0,
    .epoch = 0,
    .remaining = 0,
    .job = NULL,
};

static int ensure_arena(ScratchArena *a, int32_t n, int32_t num_cells, int32_t num_threads) {
    if (n > a->cap_n) {
        int32_t new_cap = n + 64;
        free(a->px); free(a->py); free(a->pz);
        free(a->pm); free(a->pq); free(a->pk);
        free(a->orig_idx); free(a->p_cell);
        size_t dbytes = (size_t)(new_cap + 8) * sizeof(double);
        size_t ibytes = (size_t)(new_cap + 8) * sizeof(int32_t);
        a->px = (double *)malloc(dbytes);
        a->py = (double *)malloc(dbytes);
        a->pz = (double *)malloc(dbytes);
        a->pm = (double *)malloc(dbytes);
        a->pq = (double *)malloc(dbytes);
        a->pk = (double *)malloc(dbytes);
        a->orig_idx = (int32_t *)malloc(ibytes);
        a->p_cell = (int32_t *)malloc(ibytes);
        if (!a->px || !a->py || !a->pz || !a->pm || !a->pq || !a->pk ||
            !a->orig_idx || !a->p_cell) {
            a->cap_n = 0;
            return 0;
        }
        a->cap_n = new_cap;
    }
    if (num_cells > a->cap_cells) {
        int32_t new_cap = num_cells + 64;
        free(a->cell_start);
        free(a->cell_write);
        free(a->active_cells);
        free(a->light_cells);
        a->cell_start = (int32_t *)malloc((size_t)(new_cap + 2) * sizeof(int32_t));
        a->cell_write = (int32_t *)malloc((size_t)(new_cap + 2) * sizeof(int32_t));
        a->active_cells = (int32_t *)malloc((size_t)(new_cap + 2) * sizeof(int32_t));
        a->light_cells = (int32_t *)malloc((size_t)(new_cap + 2) * sizeof(int32_t));
        if (!a->cell_start || !a->cell_write || !a->active_cells || !a->light_cells) {
            a->cap_cells = 0;
            return 0;
        }
        a->cap_cells = new_cap;
    }
    // Pad stride to multiple of 16 doubles (128 bytes = Apple M-series cache line)
    int32_t stride = (n + 15) & ~15;
    if (stride > a->cap_tbuf_stride || num_threads > a->cap_tbuf_threads) {
        int32_t new_stride = stride > a->cap_tbuf_stride ? (stride + 64) : a->cap_tbuf_stride;
        int32_t new_nt = num_threads > a->cap_tbuf_threads ? num_threads : a->cap_tbuf_threads;
        free(a->tfx); free(a->tfy); free(a->tfz);
        size_t tbytes = (size_t)new_nt * (size_t)new_stride * sizeof(double);
        a->tfx = (double *)malloc(tbytes);
        a->tfy = (double *)malloc(tbytes);
        a->tfz = (double *)malloc(tbytes);
        if (!a->tfx || !a->tfy || !a->tfz) {
            a->cap_tbuf_stride = 0;
            a->cap_tbuf_threads = 0;
            return 0;
        }
        a->cap_tbuf_stride = new_stride;
        a->cap_tbuf_threads = new_nt;
    }
    return 1;
}

static double direct_compute(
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
    const double rc2 = params->cutoff * params->cutoff;
    const double inv_rc2 = 1.0 / rc2;
    const double four_inv_rc2 = 4.0 * inv_rc2;
    const double eps2 = params->eps2;
    const double k_rep = params->k_rep;
    const double k_att = params->k_att;

    double total_energy = 0.0;
    for (int32_t i = 0; i < n; ++i) {
        const double xi = particles[i].x;
        const double yi = particles[i].y;
        const double zi = particles[i].z;
        const double krep_mi = k_rep * particles[i].mass;
        const double katt_qi = k_att * particles[i].charge;
        const int32_t ki = particles[i].kind;
        double fxi = 0.0, fyi = 0.0, fzi = 0.0;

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
            if (r2 < rc2) {
                double s = 1.0 - r2 * inv_rc2;
                double s2 = s * s;
                double inv_d2 = 1.0 / (r2 + eps2);
                double inv_d4 = inv_d2 * inv_d2;
                double c_pair = (ki == particles[j].kind) ? 1.0 : -0.5;
                double A = krep_mi * particles[j].mass;
                double B = katt_qi * particles[j].charge * c_pair;
                double g = A * inv_d4 - B * inv_d2;

                total_energy += s2 * g;

                double f_over_r = (four_inv_rc2 * s) * g
                                + 2.0 * s2 * inv_d4 * (2.0 * A * inv_d2 - B);
                double fx = f_over_r * dx;
                double fy = f_over_r * dy;
                double fz = f_over_r * dz;
                fxi += fx;
                fyi += fy;
                fzi += fz;
                out_forces[j].fx -= fx;
                out_forces[j].fy -= fy;
                out_forces[j].fz -= fz;
            }
        }
        out_forces[i].fx += fxi;
        out_forces[i].fy += fyi;
        out_forces[i].fz += fzi;
    }
    return total_energy;
}

#if USE_NEON
static inline void eval_pair2_newton_neon(
    float64x2_t dx,
    float64x2_t dy,
    float64x2_t dz,
    float64x2_t r2,
    uint64x2_t mask,
    int32_t j,
    const double *restrict pm,
    const double *restrict pq,
    const double *restrict pk,
    double *restrict fx_buf,
    double *restrict fy_buf,
    double *restrict fz_buf,
    float64x2_t v_krep_mi,
    float64x2_t v_katt_qi,
    float64x2_t v_ki,
    float64x2_t v_inv_rc2,
    float64x2_t v_four_inv_rc2,
    float64x2_t v_eps2,
    float64x2_t v_one,
    float64x2_t v_two,
    float64x2_t v_neg_half,
    float64x2_t *v_fx,
    float64x2_t *v_fy,
    float64x2_t *v_fz,
    float64x2_t *v_e
) {
    float64x2_t mj = vld1q_f64(pm + j);
    float64x2_t qj = vld1q_f64(pq + j);
    float64x2_t kj = vld1q_f64(pk + j);

    float64x2_t s = vfmsq_f64(v_one, r2, v_inv_rc2);
    float64x2_t s2 = vmulq_f64(s, s);

    // Fast Newton-Raphson reciprocal (3 steps -> full float64 precision)
    float64x2_t d2 = vaddq_f64(r2, v_eps2);
    float64x2_t inv_d2 = vrecpeq_f64(d2);
    inv_d2 = vmulq_f64(inv_d2, vrecpsq_f64(d2, inv_d2));
    inv_d2 = vmulq_f64(inv_d2, vrecpsq_f64(d2, inv_d2));
    inv_d2 = vmulq_f64(inv_d2, vrecpsq_f64(d2, inv_d2));
    float64x2_t inv_d4 = vmulq_f64(inv_d2, inv_d2);

    uint64x2_t same = vceqq_f64(v_ki, kj);
    float64x2_t c_pair = vbslq_f64(same, v_one, v_neg_half);

    float64x2_t A = vmulq_f64(v_krep_mi, mj);
    float64x2_t B = vmulq_f64(vmulq_f64(v_katt_qi, qj), c_pair);

    float64x2_t g = vfmsq_f64(vmulq_f64(A, inv_d4), B, inv_d2);
    float64x2_t phi = vmulq_f64(s2, g);

    float64x2_t inner = vfmsq_f64(vmulq_f64(vmulq_f64(v_two, A), inv_d2), v_one, B);
    float64x2_t term1 = vmulq_f64(vmulq_f64(v_four_inv_rc2, s), g);
    float64x2_t term2 = vmulq_f64(vmulq_f64(vmulq_f64(v_two, s2), inv_d4), inner);
    float64x2_t f_over_r = vaddq_f64(term1, term2);

    phi = vreinterpretq_f64_u64(vandq_u64(vreinterpretq_u64_f64(phi), mask));
    f_over_r = vreinterpretq_f64_u64(vandq_u64(vreinterpretq_u64_f64(f_over_r), mask));

    float64x2_t dfx = vmulq_f64(f_over_r, dx);
    float64x2_t dfy = vmulq_f64(f_over_r, dy);
    float64x2_t dfz = vmulq_f64(f_over_r, dz);

    *v_e  = vaddq_f64(*v_e, phi);
    *v_fx = vaddq_f64(*v_fx, dfx);
    *v_fy = vaddq_f64(*v_fy, dfy);
    *v_fz = vaddq_f64(*v_fz, dfz);

    // Newton's 3rd law reaction on j..j+1
    vst1q_f64(fx_buf + j, vsubq_f64(vld1q_f64(fx_buf + j), dfx));
    vst1q_f64(fy_buf + j, vsubq_f64(vld1q_f64(fy_buf + j), dfy));
    vst1q_f64(fz_buf + j, vsubq_f64(vld1q_f64(fz_buf + j), dfz));
}
#endif

static inline void eval_range_newton(
    int32_t j_begin,
    int32_t j_end,
    double xi, double yi, double zi,
    double krep_mi, double katt_qi, double ki,
    const double *restrict px,
    const double *restrict py,
    const double *restrict pz,
    const double *restrict pm,
    const double *restrict pq,
    const double *restrict pk,
    double *restrict fx_buf,
    double *restrict fy_buf,
    double *restrict fz_buf,
    double rc2,
    double inv_rc2,
    double four_inv_rc2,
    double eps2,
    double *acc_fx,
    double *acc_fy,
    double *acc_fz,
    double *acc_e
) {
    int32_t j = j_begin;
#if USE_NEON
    const float64x2_t vxi = vdupq_n_f64(xi);
    const float64x2_t vyi = vdupq_n_f64(yi);
    const float64x2_t vzi = vdupq_n_f64(zi);
    const float64x2_t v_rc2 = vdupq_n_f64(rc2);
    const float64x2_t v_inv_rc2 = vdupq_n_f64(inv_rc2);
    const float64x2_t v_four_inv_rc2 = vdupq_n_f64(four_inv_rc2);
    const float64x2_t v_eps2 = vdupq_n_f64(eps2);
    const float64x2_t v_krep_mi = vdupq_n_f64(krep_mi);
    const float64x2_t v_katt_qi = vdupq_n_f64(katt_qi);
    const float64x2_t v_ki = vdupq_n_f64(ki);
    const float64x2_t v_one = vdupq_n_f64(1.0);
    const float64x2_t v_two = vdupq_n_f64(2.0);
    const float64x2_t v_neg_half = vdupq_n_f64(-0.5);

    float64x2_t v_fx = vdupq_n_f64(0.0);
    float64x2_t v_fy = vdupq_n_f64(0.0);
    float64x2_t v_fz = vdupq_n_f64(0.0);
    float64x2_t v_e  = vdupq_n_f64(0.0);

    for (; j + 4 <= j_end; j += 4) {
        float64x2_t dx0 = vsubq_f64(vxi, vld1q_f64(px + j));
        float64x2_t dy0 = vsubq_f64(vyi, vld1q_f64(py + j));
        float64x2_t dz0 = vsubq_f64(vzi, vld1q_f64(pz + j));
        float64x2_t r2_0 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx0, dx0), dy0, dy0), dz0, dz0);

        float64x2_t dx1 = vsubq_f64(vxi, vld1q_f64(px + j + 2));
        float64x2_t dy1 = vsubq_f64(vyi, vld1q_f64(py + j + 2));
        float64x2_t dz1 = vsubq_f64(vzi, vld1q_f64(pz + j + 2));
        float64x2_t r2_1 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx1, dx1), dy1, dy1), dz1, dz1);

        uint64x2_t m0 = vcltq_f64(r2_0, v_rc2);
        uint64x2_t m1 = vcltq_f64(r2_1, v_rc2);
        uint64x2_t any = vorrq_u64(m0, m1);

        if ((vgetq_lane_u64(any, 0) | vgetq_lane_u64(any, 1)) != 0ULL) {
            if ((vgetq_lane_u64(m0, 0) | vgetq_lane_u64(m0, 1)) != 0ULL) {
                eval_pair2_newton_neon(dx0, dy0, dz0, r2_0, m0, j,
                                       pm, pq, pk, fx_buf, fy_buf, fz_buf,
                                       v_krep_mi, v_katt_qi, v_ki, v_inv_rc2, v_four_inv_rc2,
                                       v_eps2, v_one, v_two, v_neg_half,
                                       &v_fx, &v_fy, &v_fz, &v_e);
            }
            if ((vgetq_lane_u64(m1, 0) | vgetq_lane_u64(m1, 1)) != 0ULL) {
                eval_pair2_newton_neon(dx1, dy1, dz1, r2_1, m1, j + 2,
                                       pm, pq, pk, fx_buf, fy_buf, fz_buf,
                                       v_krep_mi, v_katt_qi, v_ki, v_inv_rc2, v_four_inv_rc2,
                                       v_eps2, v_one, v_two, v_neg_half,
                                       &v_fx, &v_fy, &v_fz, &v_e);
            }
        }
    }

    for (; j + 2 <= j_end; j += 2) {
        float64x2_t dx0 = vsubq_f64(vxi, vld1q_f64(px + j));
        float64x2_t dy0 = vsubq_f64(vyi, vld1q_f64(py + j));
        float64x2_t dz0 = vsubq_f64(vzi, vld1q_f64(pz + j));
        float64x2_t r2_0 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx0, dx0), dy0, dy0), dz0, dz0);
        uint64x2_t m0 = vcltq_f64(r2_0, v_rc2);
        if ((vgetq_lane_u64(m0, 0) | vgetq_lane_u64(m0, 1)) != 0ULL) {
            eval_pair2_newton_neon(dx0, dy0, dz0, r2_0, m0, j,
                                   pm, pq, pk, fx_buf, fy_buf, fz_buf,
                                   v_krep_mi, v_katt_qi, v_ki, v_inv_rc2, v_four_inv_rc2,
                                   v_eps2, v_one, v_two, v_neg_half,
                                   &v_fx, &v_fy, &v_fz, &v_e);
        }
    }

    *acc_fx += vaddvq_f64(v_fx);
    *acc_fy += vaddvq_f64(v_fy);
    *acc_fz += vaddvq_f64(v_fz);
    *acc_e  += vaddvq_f64(v_e);
#endif

    double sfx = 0.0, sfy = 0.0, sfz = 0.0, se = 0.0;
    for (; j < j_end; ++j) {
        double dx = xi - px[j];
        double dy = yi - py[j];
        double dz = zi - pz[j];
        double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < rc2) {
            double s = 1.0 - r2 * inv_rc2;
            double s2 = s * s;
            double inv_d2 = 1.0 / (r2 + eps2);
            double inv_d4 = inv_d2 * inv_d2;
            double c_pair = (ki == pk[j]) ? 1.0 : -0.5;
            double A = krep_mi * pm[j];
            double B = katt_qi * pq[j] * c_pair;
            double g = A * inv_d4 - B * inv_d2;
            se += s2 * g;
            double f_over_r = (four_inv_rc2 * s) * g
                            + 2.0 * s2 * inv_d4 * (2.0 * A * inv_d2 - B);
            double dfx = f_over_r * dx;
            double dfy = f_over_r * dy;
            double dfz = f_over_r * dz;
            sfx += dfx;
            sfy += dfy;
            sfz += dfz;
            fx_buf[j] -= dfx;
            fy_buf[j] -= dfy;
            fz_buf[j] -= dfz;
        }
    }
    *acc_fx += sfx;
    *acc_fy += sfy;
    *acc_fz += sfz;
    *acc_e  += se;
}

static inline void add_x_strips_for_row(
    int32_t row_base,
    int32_t cx,
    int32_t gn,
    double L,
    double sy,
    double sz,
    const int32_t *restrict cell_start,
    ForwardStrip *strips,
    int32_t *n_strips
) {
    if (cx > 0 && cx < gn - 1) {
        int32_t jb = cell_start[row_base + cx - 1];
        int32_t je = cell_start[row_base + cx + 2];
        if (jb < je) {
            strips[*n_strips] = (ForwardStrip){ jb, je, 0.0, sy, sz };
            (*n_strips)++;
        }
    } else if (cx == 0) {
        int32_t jb0 = cell_start[row_base];
        int32_t je0 = cell_start[row_base + 2];
        if (jb0 < je0) {
            strips[*n_strips] = (ForwardStrip){ jb0, je0, 0.0, sy, sz };
            (*n_strips)++;
        }
        int32_t jbw = cell_start[row_base + gn - 1];
        int32_t jew = cell_start[row_base + gn];
        if (jbw < jew) {
            strips[*n_strips] = (ForwardStrip){ jbw, jew, L, sy, sz };
            (*n_strips)++;
        }
    } else {
        int32_t jb0 = cell_start[row_base + gn - 2];
        int32_t je0 = cell_start[row_base + gn];
        if (jb0 < je0) {
            strips[*n_strips] = (ForwardStrip){ jb0, je0, 0.0, sy, sz };
            (*n_strips)++;
        }
        int32_t jbw = cell_start[row_base];
        int32_t jew = cell_start[row_base + 1];
        if (jbw < jew) {
            strips[*n_strips] = (ForwardStrip){ jbw, jew, -L, sy, sz };
            (*n_strips)++;
        }
    }
}

static void run_compute_phase(GridJob *job, int32_t tid) {
    const ScratchArena *a = job->arena;
    const double *restrict px = a->px;
    const double *restrict py = a->py;
    const double *restrict pz = a->pz;
    const double *restrict pm = a->pm;
    const double *restrict pq = a->pq;
    const double *restrict pk = a->pk;
    const int32_t *restrict cell_start = a->cell_start;
    const int32_t *restrict active_cells = a->active_cells;

    const int32_t n = job->n;
    const size_t offset = (size_t)tid * (size_t)job->tbuf_stride;
    double *restrict fx_buf = a->tfx + offset;
    double *restrict fy_buf = a->tfy + offset;
    double *restrict fz_buf = a->tfz + offset;

    memset(fx_buf, 0, (size_t)n * sizeof(double));
    memset(fy_buf, 0, (size_t)n * sizeof(double));
    memset(fz_buf, 0, (size_t)n * sizeof(double));

    const int32_t gn = job->grid_n;
    const int32_t gn2 = gn * gn;
    const int32_t num_active = job->num_active;
    const int32_t batch = job->batch_size;
    const double L = job->box_len;
    const double rc2 = job->cutoff2;
    const double inv_rc2 = job->inv_cutoff2;
    const double four_inv_rc2 = job->four_inv_rc2;
    const double eps2 = job->eps2;
    const double k_rep = job->k_rep;
    const double k_att = job->k_att;

    double local_energy = 0.0;
    ForwardStrip strips[10];

    for (;;) {
        int32_t start = atomic_fetch_add_explicit(&job->next_active, batch, memory_order_relaxed);
        if (start >= num_active) {
            break;
        }
        int32_t end = start + batch;
        if (end > num_active) {
            end = num_active;
        }

        for (int32_t idx = start; idx < end; ++idx) {
            const int32_t cid = active_cells[idx];
            const int32_t i_start = cell_start[cid];
            const int32_t i_end = cell_start[cid + 1];

            const int32_t cz = cid / gn2;
            const int32_t rem = cid - cz * gn2;
            const int32_t cy = rem / gn;
            const int32_t cx = rem - cy * gn;

            // Build the 13 forward neighbor cells collapsed into <= 9 contiguous strips
            int32_t n_strips = 0;

            // 1) oz = 0, oy = 0, ox = +1
            {
                int32_t nx = cx + 1;
                double sx = 0.0;
                if (nx >= gn) { nx = 0; sx = -L; }
                int32_t ncid = cz * gn2 + cy * gn + nx;
                int32_t jb = cell_start[ncid];
                int32_t je = cell_start[ncid + 1];
                if (jb < je) {
                    strips[n_strips++] = (ForwardStrip){ jb, je, sx, 0.0, 0.0 };
                }
            }

            // 2) oz = 0, oy = +1, ox in {-1, 0, +1}
            {
                int32_t ny = cy + 1;
                double sy = 0.0;
                if (ny >= gn) { ny = 0; sy = -L; }
                int32_t row_base = cz * gn2 + ny * gn;
                add_x_strips_for_row(row_base, cx, gn, L, sy, 0.0, cell_start, strips, &n_strips);
            }

            // 3) oz = +1, oy in {-1, 0, +1}, ox in {-1, 0, +1}
            {
                int32_t nz = cz + 1;
                double sz = 0.0;
                if (nz >= gn) { nz = 0; sz = -L; }
                int32_t z_off = nz * gn2;
                for (int32_t oy = -1; oy <= 1; ++oy) {
                    int32_t ny = cy + oy;
                    double sy = 0.0;
                    if (ny < 0) { ny = gn - 1; sy = L; }
                    else if (ny >= gn) { ny = 0; sy = -L; }
                    int32_t row_base = z_off + ny * gn;
                    add_x_strips_for_row(row_base, cx, gn, L, sy, sz, cell_start, strips, &n_strips);
                }
            }

            for (int32_t i = i_start; i < i_end; ++i) {
                const double x0 = px[i];
                const double y0 = py[i];
                const double z0 = pz[i];
                const double krep_mi = k_rep * pm[i];
                const double katt_qi = k_att * pq[i];
                const double ki = pk[i];

                double fxi = 0.0, fyi = 0.0, fzi = 0.0, ei = 0.0;

                // Self-cell pairs: j in [i + 1, i_end)
                if (i + 1 < i_end) {
                    eval_range_newton(i + 1, i_end, x0, y0, z0, krep_mi, katt_qi, ki,
                                      px, py, pz, pm, pq, pk, fx_buf, fy_buf, fz_buf,
                                      rc2, inv_rc2, four_inv_rc2, eps2,
                                      &fxi, &fyi, &fzi, &ei);
                }

                // 13 forward neighbor cells
                for (int32_t s = 0; s < n_strips; ++s) {
                    eval_range_newton(strips[s].j_start, strips[s].j_end,
                                      x0 + strips[s].sx, y0 + strips[s].sy, z0 + strips[s].sz,
                                      krep_mi, katt_qi, ki,
                                      px, py, pz, pm, pq, pk, fx_buf, fy_buf, fz_buf,
                                      rc2, inv_rc2, four_inv_rc2, eps2,
                                      &fxi, &fyi, &fzi, &ei);
                }

                fx_buf[i] += fxi;
                fy_buf[i] += fyi;
                fz_buf[i] += fzi;
                local_energy += ei;
            }
        }
    }

    job->thread_energy[tid] = local_energy;
}

static void run_reduce_phase(GridJob *job, int32_t tid) {
    const ScratchArena *a = job->arena;
    const int32_t n = job->n;
    const int32_t nt = job->num_threads;
    const int32_t stride = job->tbuf_stride;
    const int32_t *restrict orig_idx = a->orig_idx;
    Force3D *restrict out_forces = job->out_forces;

    const int32_t chunk = (n + nt - 1) / nt;
    const int32_t s0 = tid * chunk;
    int32_t s1 = s0 + chunk;
    if (s1 > n) s1 = n;
    if (s0 >= s1) return;

    const double *tfx = a->tfx;
    const double *tfy = a->tfy;
    const double *tfz = a->tfz;

    for (int32_t s = s0; s < s1; ++s) {
        double fx = tfx[s];
        double fy = tfy[s];
        double fz = tfz[s];
        for (int32_t t = 1; t < nt; ++t) {
            size_t idx = (size_t)t * (size_t)stride + (size_t)s;
            fx += tfx[idx];
            fy += tfy[idx];
            fz += tfz[idx];
        }
        int32_t oi = orig_idx[s];
        out_forces[oi].fx = fx;
        out_forces[oi].fy = fy;
        out_forces[oi].fz = fz;
    }
}

typedef struct {
    int32_t tid;
} WorkerArg;

static WorkerArg g_worker_args[MAX_THREADS];

static void *pool_worker_main(void *arg) {
    const int32_t tid = ((WorkerArg *)arg)->tid;
    uint64_t seen_epoch = 0;

    for (;;) {
        pthread_mutex_lock(&g_pool.lock);
        while (g_pool.epoch == seen_epoch) {
            pthread_cond_wait(&g_pool.start_cv, &g_pool.lock);
        }
        seen_epoch = g_pool.epoch;
        GridJob *job = g_pool.job;
        int32_t phase = job->phase;
        pthread_mutex_unlock(&g_pool.lock);

        if (phase == 0) {
            run_compute_phase(job, tid);
        } else {
            run_reduce_phase(job, tid);
        }

        pthread_mutex_lock(&g_pool.lock);
        g_pool.remaining -= 1;
        if (g_pool.remaining == 0) {
            pthread_cond_signal(&g_pool.done_cv);
        }
        pthread_mutex_unlock(&g_pool.lock);
    }
    return NULL;
}

static void init_thread_pool(void) {
    if (g_pool.initialized) {
        return;
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > MAX_THREADS) ncpu = MAX_THREADS;
    g_pool.num_threads = (int32_t)ncpu;

    for (int32_t t = 1; t < g_pool.num_threads; ++t) {
        g_worker_args[t].tid = t;
        if (pthread_create(&g_pool.threads[t], NULL, pool_worker_main, &g_worker_args[t]) != 0) {
            g_pool.num_threads = t;
            break;
        }
    }
    g_pool.initialized = 1;
}

static void dispatch_phase(GridJob *job, int32_t phase) {
    const int32_t nt = job->num_threads;
    job->phase = phase;
    if (nt > 1) {
        pthread_mutex_lock(&g_pool.lock);
        g_pool.job = job;
        g_pool.remaining = nt - 1;
        g_pool.epoch += 1;
        pthread_cond_broadcast(&g_pool.start_cv);
        pthread_mutex_unlock(&g_pool.lock);

        if (phase == 0) {
            run_compute_phase(job, 0);
        } else {
            run_reduce_phase(job, 0);
        }

        pthread_mutex_lock(&g_pool.lock);
        while (g_pool.remaining > 0) {
            pthread_cond_wait(&g_pool.done_cv, &g_pool.lock);
        }
        pthread_mutex_unlock(&g_pool.lock);
    } else {
        if (phase == 0) {
            run_compute_phase(job, 0);
        } else {
            run_reduce_phase(job, 0);
        }
    }
}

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
    const double cutoff = params->cutoff;
    int32_t grid_n = (int32_t)floor(L / cutoff);

    if (n <= 128 || grid_n < 3) {
        return direct_compute(n, particles, params, out_forces);
    }
    if (grid_n > MAX_GRID_DIM) {
        grid_n = MAX_GRID_DIM;
    }

    int32_t nt = 1;
    if (n >= 1500) {
        init_thread_pool();
        nt = g_pool.num_threads;
    }

    const int32_t num_cells = grid_n * grid_n * grid_n;
    if (!ensure_arena(&g_arena, n, num_cells, nt)) {
        return direct_compute(n, particles, params, out_forces);
    }

    int32_t *restrict cell_start = g_arena.cell_start;
    int32_t *restrict cell_write = g_arena.cell_write;
    int32_t *restrict active_cells = g_arena.active_cells;
    int32_t *restrict light_cells = g_arena.light_cells;
    int32_t *restrict p_cell = g_arena.p_cell;

    memset(cell_start, 0, (size_t)(num_cells + 1) * sizeof(int32_t));

    const double inv_cell = (double)grid_n / L;
    const int32_t gn = grid_n;
    const int32_t gn2 = gn * gn;

    // Pass 1: cell assignment + occupancy histogram
    for (int32_t i = 0; i < n; ++i) {
        int32_t cx = (int32_t)(particles[i].x * inv_cell);
        int32_t cy = (int32_t)(particles[i].y * inv_cell);
        int32_t cz = (int32_t)(particles[i].z * inv_cell);
        if (cx < 0) cx = 0; else if (cx >= gn) cx = gn - 1;
        if (cy < 0) cy = 0; else if (cy >= gn) cy = gn - 1;
        if (cz < 0) cz = 0; else if (cz >= gn) cz = gn - 1;
        int32_t cid = cz * gn2 + cy * gn + cx;
        p_cell[i] = cid;
        cell_start[cid + 1] += 1;
    }

    // Pass 2: prefix sum + 2-bucket heavy-first active cell compaction
    int32_t num_heavy = 0;
    int32_t num_light = 0;
    int32_t running = 0;
    for (int32_t c = 0; c < num_cells; ++c) {
        int32_t cnt = cell_start[c + 1];
        cell_start[c] = running;
        cell_write[c] = running;
        if (cnt > 0) {
            if (cnt >= 12) {
                active_cells[num_heavy++] = c;
            } else {
                light_cells[num_light++] = c;
            }
            running += cnt;
        }
    }
    cell_start[num_cells] = running;
    if (num_light > 0) {
        memcpy(active_cells + num_heavy, light_cells, (size_t)num_light * sizeof(int32_t));
    }
    const int32_t num_active = num_heavy + num_light;

    // Pass 3: counting-sort scatter into SoA arrays
    double *restrict px = g_arena.px;
    double *restrict py = g_arena.py;
    double *restrict pz = g_arena.pz;
    double *restrict pm = g_arena.pm;
    double *restrict pq = g_arena.pq;
    double *restrict pk = g_arena.pk;
    int32_t *restrict orig_idx = g_arena.orig_idx;

    for (int32_t i = 0; i < n; ++i) {
        int32_t cid = p_cell[i];
        int32_t dst = cell_write[cid]++;
        px[dst] = particles[i].x;
        py[dst] = particles[i].y;
        pz[dst] = particles[i].z;
        pm[dst] = particles[i].mass;
        pq[dst] = particles[i].charge;
        pk[dst] = (double)particles[i].kind;
        orig_idx[dst] = i;
    }

    const double rc2 = cutoff * cutoff;
    const double inv_rc2 = 1.0 / rc2;

    GridJob job;
    job.arena = &g_arena;
    job.out_forces = out_forces;
    job.n = n;
    job.tbuf_stride = g_arena.cap_tbuf_stride;
    job.num_threads = nt;
    job.grid_n = grid_n;
    job.num_active = num_active;
    job.batch_size = (num_heavy > 0) ? 2 : 8;
    job.phase = 0;
    job.box_len = L;
    job.cutoff2 = rc2;
    job.inv_cutoff2 = inv_rc2;
    job.four_inv_rc2 = 4.0 * inv_rc2;
    job.eps2 = params->eps2;
    job.k_rep = params->k_rep;
    job.k_att = params->k_att;
    atomic_init(&job.next_active, 0);
    for (int32_t t = 0; t < nt; ++t) {
        job.thread_energy[t] = 0.0;
    }

    dispatch_phase(&job, 0);
    dispatch_phase(&job, 1);

    double total_energy = 0.0;
    for (int32_t t = 0; t < nt; ++t) {
        total_energy += job.thread_energy[t];
    }
    return total_energy;
}
