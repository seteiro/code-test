#include "contract.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>


#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if defined(__linux__) || defined(__APPLE__) || defined(__unix__)
#define GRID_USE_THREADS 1
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#else
#define GRID_USE_THREADS 0
#endif

#define SMALL_N 1024
#define TASK_CHUNK 64
#define POOL_MAX 10
#define MAX_OFF 63

/* ------------------------------------------------------------------ */
/* Small-N direct O(n^2) reference-quality fast path                   */
/* ------------------------------------------------------------------ */

static double direct_core(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    const double L = params->box_len;
    const double half_L = 0.5 * L;
    const double cutoff = params->cutoff;
    const double rc2 = cutoff * cutoff;
    const double inv_rc2 = 1.0 / rc2;
    const double four_inv_rc2 = 4.0 * inv_rc2;
    const double eps2 = params->eps2;
    const double k_rep = params->k_rep;
    const double k_att = params->k_att;

    for (int32_t i = 0; i < n; ++i) {
        out_forces[i].fx = 0.0;
        out_forces[i].fy = 0.0;
        out_forces[i].fz = 0.0;
    }

    double energy = 0.0;

    for (int32_t i = 0; i < n; ++i) {
        const double xi = particles[i].x;
        const double yi = particles[i].y;
        const double zi = particles[i].z;
        const double m_i = k_rep * particles[i].mass;
        const double q_i = k_att * particles[i].charge;
        const int32_t ki = particles[i].kind;

        double fx_acc = 0.0, fy_acc = 0.0, fz_acc = 0.0;

        for (int32_t j = i + 1; j < n; ++j) {
            double dx = xi - particles[j].x;
            dx -= (dx >= half_L) ? L : 0.0;
            dx += (dx < -half_L) ? L : 0.0;
            double dy = yi - particles[j].y;
            dy -= (dy >= half_L) ? L : 0.0;
            dy += (dy < -half_L) ? L : 0.0;
            double dz = zi - particles[j].z;
            dz -= (dz >= half_L) ? L : 0.0;
            dz += (dz < -half_L) ? L : 0.0;

            const double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < rc2) {
                const double inv = 1.0 / (r2 + eps2);
                const double s = 1.0 - r2 * inv_rc2;
                const double s2 = s * s;
                const double inv2 = inv * inv;

                const double A = m_i * particles[j].mass;
                const double cpair = (ki == particles[j].kind) ? 1.0 : -0.5;
                const double B = (q_i * particles[j].charge) * cpair;

                const double Ai = A * inv;
                const double tt = inv * (Ai - B);
                const double phi = s2 * tt;
                const double u = 2.0 * Ai - B;
                const double f_over_r = four_inv_rc2 * s * tt
                                      + 2.0 * s2 * inv2 * u;

                const double fx = f_over_r * dx;
                const double fy = f_over_r * dy;
                const double fz = f_over_r * dz;

                fx_acc += fx;
                fy_acc += fy;
                fz_acc += fz;
                out_forces[j].fx -= fx;
                out_forces[j].fy -= fy;
                out_forces[j].fz -= fz;
                energy += phi;
            }
        }

        out_forces[i].fx += fx_acc;
        out_forces[i].fy += fy_acc;
        out_forces[i].fz += fz_acc;
    }

    return energy;
}

/* ------------------------------------------------------------------ */
/* Shared structures                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    int8_t dx, dy, dz;
} OffEntry;

typedef struct {
    int32_t cell;
    int32_t i0;
    int32_t i1;
    float cost;
} Task;

typedef struct {
    /* particle-level SoA */
    int32_t cap_n;
    double *sx, *sy, *sz, *sm, *sq, *skind;
    int32_t *orig;
    Task *tasks;
    Task *tasks_scratch;  /* scratch for task sort */
    int32_t *order;       /* scratch for task sort */

    /* cell-level */
    int32_t cap_cells;
    int32_t *counts;
    int32_t *starts;

    /* per-thread force buffers */
    size_t cap_bytes;
    double *fbuf;
} Workspace;

static Workspace *g_ws = NULL;

#if GRID_USE_THREADS
static atomic_flag g_ws_lock = ATOMIC_FLAG_INIT;
#endif

static inline int cell_coord_of(double v, double inv_cell, int G) {
    int c = (int)(v * inv_cell);
    if (c < 0) c = 0;
    else if (c >= G) c = G - 1;
    return c;
}

static int build_offs(OffEntry *offs, int R) {
    int noffs = 0;
    for (int dx = -R; dx <= R; ++dx) {
        for (int dy = -R; dy <= R; ++dy) {
            for (int dz = -R; dz <= R; ++dz) {
                if (dx < 0) continue;
                if (dx == 0 && dy < 0) continue;
                if (dx == 0 && dy == 0 && dz < 0) continue;
                offs[noffs].dx = (int8_t)dx;
                offs[noffs].dy = (int8_t)dy;
                offs[noffs].dz = (int8_t)dz;
                ++noffs;
                if (noffs >= MAX_OFF) return noffs;
            }
        }
    }
    return noffs;
}

/* ------------------------------------------------------------------ */
/* Job                                                                 */
/* ------------------------------------------------------------------ */

#if GRID_USE_THREADS
typedef struct {
    /* read-only */
    const double *sx, *sy, *sz, *sm, *sq, *skind;
    const int32_t *orig, *starts;
    const Task *tasks;
    int ntasks;
    int G, cells, use_shift;
    double h, L, half_L;
    double rc2, rc2_safe, inv_rc2, two_inv_rc2, four_inv_rc2;
    double eps2, k_rep, k_att;
    OffEntry offs[MAX_OFF];
    int noffs;
    int self_idx;

    /* outputs */
    double *fbuf;
    size_t pad_n, stride, fbytes;
    double tid_energy[POOL_MAX];

    atomic_int next_task;
} Job;
#else
typedef struct {
    const double *sx, *sy, *sz, *sm, *sq, *skind;
    const int32_t *orig, *starts;
    const Task *tasks;
    int ntasks;
    int G, cells, use_shift;
    double h, L, half_L;
    double rc2, rc2_safe, inv_rc2, two_inv_rc2, four_inv_rc2;
    double eps2, k_rep, k_att;
    OffEntry offs[MAX_OFF];
    int noffs;
    int self_idx;
    double *fbuf;
    size_t pad_n, stride, fbytes;
    double tid_energy[1];
    int next_task;
} Job;
#endif

#if GRID_USE_THREADS
typedef union {
    char buf[256];
    Job job;
} JobSlot;
#endif

/* ------------------------------------------------------------------ */
/* Interaction kernels                                                 */
/* ------------------------------------------------------------------ */

static inline void pair_scalar(
    const Job *job,
    double m_i, double q_i, double kind_i,
    int32_t j,
    double dx, double dy, double dz, double r2,
    double *lfx, double *lfy, double *lfz,
    double *fx_acc, double *fy_acc, double *fz_acc,
    double *energy
) {
    const double inv = 1.0 / (r2 + job->eps2);
    const double s = 1.0 - r2 * job->inv_rc2;
    const double s2 = s * s;

    const double A = m_i * job->sm[j];
    const double cpair = (kind_i == job->skind[j]) ? 1.0 : -0.5;
    const double B = (q_i * job->sq[j]) * cpair;

    const double Ai = A * inv;
    const double w = Ai - B;
    const double phi = s2 * (inv * w);
    const double u = Ai + w;
    const double sinv = s * inv;
    const double f = (sinv + sinv) * (job->two_inv_rc2 * w + sinv * u);

    const double fx = f * dx;
    const double fy = f * dy;
    const double fz = f * dz;

    *fx_acc += fx;
    *fy_acc += fy;
    *fz_acc += fz;
    lfx[j] -= fx;
    lfy[j] -= fy;
    lfz[j] -= fz;
    *energy += phi;
}

/* Fixed-shift kernel: displacement is ((xi+shx) - xj), no per-pair wrap. */
static inline void interact_range_shift(
    const Job *job,
    double xis, double yis, double zis,
    double m_i, double q_i, double kind_i,
    int32_t js, int32_t je,
    double *lfx, double *lfy, double *lfz,
    double *fx_acc, double *fy_acc, double *fz_acc,
    double *energy
) {
    const double rc2 = job->rc2;
    const double *sx = job->sx;
    const double *sy = job->sy;
    const double *sz = job->sz;

    int32_t j = js;

#if defined(__ARM_NEON)
    {
        const float64x2_t rc2v = vdupq_n_f64(rc2);
        const float64x2_t eps2v = vdupq_n_f64(job->eps2);
        const float64x2_t onev = vdupq_n_f64(1.0);
        const float64x2_t zerov = vdupq_n_f64(0.0);
        const float64x2_t inv_rc2v = vdupq_n_f64(job->inv_rc2);
        const float64x2_t two_inv_rc2v = vdupq_n_f64(job->two_inv_rc2);
        const float64x2_t neg_half_onev = vdupq_n_f64(-0.5);
        const float64x2_t xisv = vdupq_n_f64(xis);
        const float64x2_t yisv = vdupq_n_f64(yis);
        const float64x2_t zisv = vdupq_n_f64(zis);
        const float64x2_t m_i_v = vdupq_n_f64(m_i);
        const float64x2_t q_i_v = vdupq_n_f64(q_i);
        const float64x2_t kind_i_v = vdupq_n_f64(kind_i);

        for (; j + 1 < je; j += 2) {
            float64x2_t dx = vsubq_f64(xisv, vld1q_f64(&sx[j]));
            float64x2_t dy = vsubq_f64(yisv, vld1q_f64(&sy[j]));
            float64x2_t dz = vsubq_f64(zisv, vld1q_f64(&sz[j]));

            float64x2_t r2v = vaddq_f64(
                vaddq_f64(vmulq_f64(dx, dx), vmulq_f64(dy, dy)),
                vmulq_f64(dz, dz));

            uint64x2_t act = vcltq_f64(r2v, rc2v);
            uint64_t m0 = vgetq_lane_u64(act, 0);
            uint64_t m1 = vgetq_lane_u64(act, 1);
            if (!(m0 | m1)) continue;

            float64x2_t r2m = vminq_f64(r2v, rc2v);
            float64x2_t inv = vdivq_f64(onev, vaddq_f64(r2m, eps2v));
            float64x2_t sv = vfmsq_f64(onev, r2m, inv_rc2v);
            sv = vbslq_f64(act, sv, zerov);

            float64x2_t s2v = vmulq_f64(sv, sv);

            float64x2_t mj = vld1q_f64(&job->sm[j]);
            float64x2_t qj = vld1q_f64(&job->sq[j]);
            float64x2_t kj = vld1q_f64(&job->skind[j]);
            float64x2_t cpair = vbslq_f64(vceqq_f64(kj, kind_i_v), onev, neg_half_onev);

            float64x2_t A = vmulq_f64(m_i_v, mj);
            float64x2_t B = vmulq_f64(vmulq_f64(q_i_v, qj), cpair);
            float64x2_t Ai = vmulq_f64(A, inv);
            float64x2_t w = vsubq_f64(Ai, B);
            float64x2_t iw = vmulq_f64(inv, w);
            float64x2_t phi = vmulq_f64(s2v, iw);
            float64x2_t u = vaddq_f64(Ai, w);
            float64x2_t sinv = vmulq_f64(sv, inv);
            float64x2_t inner = vfmaq_f64(vmulq_f64(sinv, u), two_inv_rc2v, w);
            float64x2_t f = vmulq_f64(vaddq_f64(sinv, sinv), inner);

            float64x2_t fx = vmulq_f64(f, dx);
            float64x2_t fy = vmulq_f64(f, dy);
            float64x2_t fz = vmulq_f64(f, dz);

            vst1q_f64(&lfx[j], vsubq_f64(vld1q_f64(&lfx[j]), fx));
            vst1q_f64(&lfy[j], vsubq_f64(vld1q_f64(&lfy[j]), fy));
            vst1q_f64(&lfz[j], vsubq_f64(vld1q_f64(&lfz[j]), fz));

            *fx_acc += vgetq_lane_f64(fx, 0) + vgetq_lane_f64(fx, 1);
            *fy_acc += vgetq_lane_f64(fy, 0) + vgetq_lane_f64(fy, 1);
            *fz_acc += vgetq_lane_f64(fz, 0) + vgetq_lane_f64(fz, 1);
            *energy += vgetq_lane_f64(phi, 0) + vgetq_lane_f64(phi, 1);
        }
    }
#endif

    for (; j < je; ++j) {
        const double dx = xis - sx[j];
        const double dy = yis - sy[j];
        const double dz = zis - sz[j];
        const double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < rc2) {
            pair_scalar(job, m_i, q_i, kind_i, j,
                        dx, dy, dz, r2, lfx, lfy, lfz,
                        fx_acc, fy_acc, fz_acc, energy);
        }
    }
}

/* Generic per-pair-wrap kernel (G < 2R+1 fallback). */
static inline void interact_range_wrap(
    const Job *job,
    double xi, double yi, double zi,
    double m_i, double q_i, double kind_i,
    int32_t js, int32_t je,
    double *lfx, double *lfy, double *lfz,
    double *fx_acc, double *fy_acc, double *fz_acc,
    double *energy
) {
    const double L = job->L;
    const double half_L = job->half_L;
    const double rc2 = job->rc2;
    const double *sx = job->sx;
    const double *sy = job->sy;
    const double *sz = job->sz;

    for (int32_t j = js; j < je; ++j) {
        double dx = xi - sx[j];
        dx -= (dx >= half_L) ? L : 0.0;
        dx += (dx < -half_L) ? L : 0.0;
        double dy = yi - sy[j];
        dy -= (dy >= half_L) ? L : 0.0;
        dy += (dy < -half_L) ? L : 0.0;
        double dz = zi - sz[j];
        dz -= (dz >= half_L) ? L : 0.0;
        dz += (dz < -half_L) ? L : 0.0;
        const double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < rc2) {
            pair_scalar(job, m_i, q_i, kind_i, j,
                        dx, dy, dz, r2, lfx, lfy, lfz,
                        fx_acc, fy_acc, fz_acc, energy);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Worker body                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t s, e;
    double shx, shy, shz;
    int8_t dx, dy, dz;
    int self;
} Nb;

static void run_worker(Job *J, double *lfx, double *lfy, double *lfz, int tid) {
    const int G = J->G;
    const int cells = J->cells;
    const int32_t *starts = J->starts;
    const double *sx = J->sx, *sy = J->sy, *sz = J->sz;
    const double *sm = J->sm, *sq = J->sq, *skind = J->skind;
    const int use_shift = J->use_shift;
    const double h = J->h;
    const double rc2_safe = J->rc2_safe;
    const int noffs = J->noffs;
    const int self_idx = J->self_idx;
    const int G2 = G * G;

    double energy = 0.0;

    for (;;) {
#if GRID_USE_THREADS
        int t = atomic_fetch_add_explicit(&J->next_task, 1, memory_order_relaxed);
#else
        int t = J->next_task++;
#endif
        if (t >= J->ntasks) break;

        const Task task = J->tasks[t];
        const int a = task.cell;

        Nb nb[MAX_OFF];
        int nnz = 0;

        if (use_shift) {
            const int ix = a / G2;
            const int iy = (a / G) % G;
            const int iz = a % G;

            for (int k = 0; k < noffs; ++k) {
                const int dxc = J->offs[k].dx;
                const int dyc = J->offs[k].dy;
                const int dzc = J->offs[k].dz;

                const int rawx = ix + dxc, rawy = iy + dyc, rawz = iz + dzc;
                int nx, ny, nz;
                double shx = 0.0, shy = 0.0, shz = 0.0;

                if (rawx < 0) { nx = rawx + G; shx = +J->L; }
                else if (rawx >= G) { nx = rawx - G; shx = -J->L; }
                else nx = rawx;
                if (rawy < 0) { ny = rawy + G; shy = +J->L; }
                else if (rawy >= G) { ny = rawy - G; shy = -J->L; }
                else ny = rawy;
                if (rawz < 0) { nz = rawz + G; shz = +J->L; }
                else if (rawz >= G) { nz = rawz - G; shz = -J->L; }
                else nz = rawz;

                const int b = (nx * G + ny) * G + nz;
                const int bs = starts[b], be = starts[b + 1];
                if (bs >= be) continue;

                Nb *e = &nb[nnz++];
                e->s = bs;
                e->e = be;
                e->shx = shx; e->shy = shy; e->shz = shz;
                e->dx = (int8_t)dxc; e->dy = (int8_t)dyc; e->dz = (int8_t)dzc;
                e->self = (k == self_idx);
            }
        } else {
            for (int b = a; b < cells; ++b) {
                const int bs = starts[b], be = starts[b + 1];
                if (bs >= be) continue;
                Nb *e = &nb[nnz++];
                e->s = bs; e->e = be;
                e->shx = e->shy = e->shz = 0.0;
                e->dx = e->dy = e->dz = 0;
                e->self = (b == a);
            }
        }

        const int cx = a / G2;
        const int cy = (a / G) % G;
        const int cz = a % G;

        for (int32_t i = task.i0; i < task.i1; ++i) {
            const double xi = sx[i];
            const double yi = sy[i];
            const double zi = sz[i];
            const double m_i = J->k_rep * sm[i];
            const double q_i = J->k_att * sq[i];
            const double kind_i = skind[i];

            double fx_acc = 0.0, fy_acc = 0.0, fz_acc = 0.0;

            double lx = 0.0, ly = 0.0, lz = 0.0;
            if (use_shift) {
                lx = xi - (double)cx * h;
                ly = yi - (double)cy * h;
                lz = zi - (double)cz * h;
            }

            for (int k = 0; k < nnz; ++k) {
                int32_t js = nb[k].s;
                const int32_t je = nb[k].e;
                if (nb[k].self) js = i + 1;
                if (js >= je) continue;

                if (use_shift && (je - js) > 1) {
                    const int dxc = nb[k].dx, dyc = nb[k].dy, dzc = nb[k].dz;
                    double ex = 0.0, ey = 0.0, ez = 0.0;
                    if (dxc > 0) ex = (double)dxc * h - lx;
                    else if (dxc < 0) ex = lx - (double)(dxc + 1) * h;
                    if (dyc > 0) ey = (double)dyc * h - ly;
                    else if (dyc < 0) ey = ly - (double)(dyc + 1) * h;
                    if (dzc > 0) ez = (double)dzc * h - lz;
                    else if (dzc < 0) ez = lz - (double)(dzc + 1) * h;
                    if (ex < 0.0) ex = 0.0;
                    if (ey < 0.0) ey = 0.0;
                    if (ez < 0.0) ez = 0.0;
                    if (ex * ex + ey * ey + ez * ez > rc2_safe) continue;
                    /* fallthrough */
                }

                if (use_shift) {
                    interact_range_shift(
                        J, xi + nb[k].shx, yi + nb[k].shy, zi + nb[k].shz,
                        m_i, q_i, kind_i, js, je,
                        lfx, lfy, lfz, &fx_acc, &fy_acc, &fz_acc, &energy);
                } else {
                    interact_range_wrap(
                        J, xi, yi, zi, m_i, q_i, kind_i, js, je,
                        lfx, lfy, lfz, &fx_acc, &fy_acc, &fz_acc, &energy);
                }
            }

            lfx[i] += fx_acc;
            lfy[i] += fy_acc;
            lfz[i] += fz_acc;
        }
    }

    J->tid_energy[tid] = energy;
}

/* ------------------------------------------------------------------ */
/* Persistent thread pool                                              */
/* ------------------------------------------------------------------ */

#if GRID_USE_THREADS
static pthread_t g_threads[POOL_MAX];
static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_gen = 0;
static Job * volatile g_job = NULL;
static int g_wake = 0;
static atomic_int g_done = 0;
static atomic_int g_sleepers = 0;

static void *pool_worker(void *vp) {
    const int tid = (int)(intptr_t)vp;
    uint64_t seen = 0;
    for (;;) {
        /* spin briefly, then park */
        uint64_t g;
        int spins = 0;
        while ((g = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE)) == seen ||
               tid > __atomic_load_n(&g_wake, __ATOMIC_ACQUIRE)) {
            if (++spins > 4000) {
                pthread_mutex_lock(&g_pool_mu);
                atomic_fetch_add_explicit(&g_sleepers, 1, memory_order_relaxed);
                while (__atomic_load_n(&g_gen, __ATOMIC_ACQUIRE) == seen ||
                       tid > __atomic_load_n(&g_wake, __ATOMIC_ACQUIRE)) {
                    pthread_cond_wait(&g_pool_cv, &g_pool_mu);
                }
                atomic_fetch_sub_explicit(&g_sleepers, 1, memory_order_relaxed);
                pthread_mutex_unlock(&g_pool_mu);
                spins = 0;
            }
        }
        seen = g;
        Job *J = g_job;
        double *lfx = J->fbuf + (size_t)tid * J->stride;
        double *lfy = lfx + J->pad_n;
        double *lfz = lfy + J->pad_n;
        memset(lfx, 0, J->stride * sizeof(double));
        run_worker(J, lfx, lfy, lfz, tid);
        atomic_fetch_add_explicit(&g_done, 1, memory_order_release);
    }
    return NULL;
}

static void pool_init(void) {
    long nc = sysconf(_SC_NPROCESSORS_ONLN);
    if (nc < 1) nc = 1;
    if (nc > POOL_MAX) nc = POOL_MAX;
    for (int t = 1; t < (int)nc; ++t) {
        if (pthread_create(&g_threads[t - 1], NULL, pool_worker,
                           (void *)(intptr_t)t) == 0) {
            pthread_detach(g_threads[t - 1]);
        }
    }
}
#endif

/* ------------------------------------------------------------------ */
/* Workspace management                                                */
/* ------------------------------------------------------------------ */

static Workspace *ws_helper(int32_t n, int32_t cells, size_t fbuf_bytes) {
    Workspace *ws = g_ws;
    if (ws == NULL) {
        ws = (Workspace *)calloc(1, sizeof(Workspace));
        if (ws == NULL) return NULL;
        g_ws = ws;
    }
    if (ws->cap_n < n) {
        int32_t cn = n;
        free(ws->sx); free(ws->sy); free(ws->sz);
        free(ws->sm); free(ws->sq); free(ws->skind);
        free(ws->orig); free(ws->tasks); free(ws->tasks_scratch); free(ws->order);
        ws->sx = (double *)malloc((size_t)cn * sizeof(double));
        ws->sy = (double *)malloc((size_t)cn * sizeof(double));
        ws->sz = (double *)malloc((size_t)cn * sizeof(double));
        ws->sm = (double *)malloc((size_t)cn * sizeof(double));
        ws->sq = (double *)malloc((size_t)cn * sizeof(double));
        ws->skind = (double *)malloc((size_t)cn * sizeof(double));
        ws->orig = (int32_t *)malloc((size_t)cn * sizeof(int32_t));
        ws->tasks = (Task *)malloc((size_t)cn * sizeof(Task));
        ws->tasks_scratch = (Task *)malloc((size_t)cn * sizeof(Task));
        ws->order = (int32_t *)malloc((size_t)cn * sizeof(int32_t));
        ws->cap_n = cn;
        if (ws->sx == NULL || ws->sy == NULL || ws->sz == NULL ||
            ws->sm == NULL || ws->sq == NULL || ws->skind == NULL ||
            ws->orig == NULL || ws->tasks == NULL ||
            ws->tasks_scratch == NULL || ws->order == NULL) {
            ws->cap_n = 0;
            return NULL;
        }
    }
    if (ws->cap_cells < cells) {
        free(ws->counts); free(ws->starts);
        ws->counts = (int32_t *)malloc((size_t)cells * sizeof(int32_t));
        ws->starts = (int32_t *)malloc((size_t)(cells + 1) * sizeof(int32_t));
        ws->cap_cells = cells;
        if (ws->counts == NULL || ws->starts == NULL) {
            ws->cap_cells = 0;
            return NULL;
        }
    }
    if (ws->cap_bytes < fbuf_bytes) {
        free(ws->fbuf);
        ws->fbuf = (double *)malloc(fbuf_bytes);
        ws->cap_bytes = (ws->fbuf != NULL) ? fbuf_bytes : 0;
        if (ws->fbuf == NULL) return NULL;
    }
    return ws;
}

/* Task cost comparator: sort descending. */
static const Task *g_sort_tasks = NULL;
static int cmp_task_cost(const void *pa, const void *pb) {
    const int32_t ia = *(const int32_t *)pa;
    const int32_t ib = *(const int32_t *)pb;
    const float ca = g_sort_tasks[ia].cost;
    const float cb = g_sort_tasks[ib].cost;
    if (ca < cb) return 1;
    if (ca > cb) return -1;
    return (ia < ib) ? -1 : (ia > ib);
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
        return direct_core(n, particles, params, out_forces);
    }

#if GRID_USE_THREADS
    while (atomic_flag_test_and_set_explicit(&g_ws_lock, memory_order_acquire)) {
        struct timespec ts = { 0, 1000 };
        nanosleep(&ts, NULL);
    }
#endif

    const double L = params->box_len;
    const double half_L = 0.5 * L;
    const double cutoff = params->cutoff;
    const double rc2 = cutoff * cutoff;
    int64_t max_cells = (int64_t)n * 2 + 4096;
    int cap = (int)cbrt((double)max_cells);
    if (cap < 2) cap = 2;

    int G;
    double ratio = L / cutoff;
    if (ratio >= (double)cap) G = cap;
    else G = (int)floor(ratio);
    if (G < 2) G = 2;
    while (G > 2 && (double)L / (double)G < cutoff * (1.0 + 1e-12)) --G;
    const int cells = G * G * G;
    const double inv_cell = (double)G / L;
    const double h = L / (double)G;

    int R = 1;
    const int use_shift = (G >= 2 * R + 1);

    int T = 1;
#if GRID_USE_THREADS
    if (n >= 16384) {
        long nc = sysconf(_SC_NPROCESSORS_ONLN);
        if (nc < 1) nc = 1;
        if (nc > POOL_MAX) nc = POOL_MAX;
        T = (int)nc;
    }
#endif

    const size_t pad_n = ((size_t)n + 7u) & ~(size_t)7u;
    const size_t stride = 3u * pad_n;
    const size_t fbuf_bytes = (size_t)T * stride * sizeof(double);

    Workspace *ws = ws_helper(n, cells, fbuf_bytes);
    if (ws == NULL) {
#if GRID_USE_THREADS
        atomic_flag_clear_explicit(&g_ws_lock, memory_order_release);
#endif
        return direct_core(n, particles, params, out_forces);
    }

    int32_t *counts = ws->counts;
    int32_t *starts = ws->starts;
    double *sx = ws->sx, *sy = ws->sy, *sz = ws->sz;
    double *sm = ws->sm, *sq = ws->sq, *skind = ws->skind;
    int32_t *orig = ws->orig;
    Task *tasks = ws->tasks;
    int32_t *order = ws->order;
    double *fbuf = ws->fbuf;

    /* ---------- counting sort ---------- */
    memset(counts, 0, (size_t)cells * sizeof(int32_t));
    for (int32_t i = 0; i < n; ++i) {
        const int ix = cell_coord_of(particles[i].x, inv_cell, G);
        const int iy = cell_coord_of(particles[i].y, inv_cell, G);
        const int iz = cell_coord_of(particles[i].z, inv_cell, G);
        counts[(ix * G + iy) * G + iz]++;
    }
    starts[0] = 0;
    for (int c = 0; c < cells; ++c) starts[c + 1] = starts[c] + counts[c];

    memcpy(counts, starts, (size_t)cells * sizeof(int32_t));
    for (int32_t i = 0; i < n; ++i) {
        const int ix = cell_coord_of(particles[i].x, inv_cell, G);
        const int iy = cell_coord_of(particles[i].y, inv_cell, G);
        const int iz = cell_coord_of(particles[i].z, inv_cell, G);
        const int c = (ix * G + iy) * G + iz;
        const int pos = counts[c]++;
        sx[pos] = particles[i].x;
        sy[pos] = particles[i].y;
        sz[pos] = particles[i].z;
        sm[pos] = particles[i].mass;
        sq[pos] = particles[i].charge;
        skind[pos] = (double)particles[i].kind;
        orig[pos] = i;
    }

    OffEntry offs[MAX_OFF];
    int noffs = build_offs(offs, R);
    int self_idx = 0;
    for (int k = 0; k < noffs; ++k) {
        if (offs[k].dx == 0 && offs[k].dy == 0 && offs[k].dz == 0) { self_idx = k; break; }
    }

    /* ---------- build tasks ---------- */
    const int G2 = G * G;
    int ntasks = 0;
    for (int c = 0; c < cells; ++c) {
        const int s = starts[c], e = starts[c + 1];
        if (s >= e) continue;
        const int cnt = e - s;

        int nbcount = 0;
        if (G >= 2) {
            const int ix = c / G2;
            const int iy = (c / G) % G;
            const int iz = c % G;
            for (int k = 0; k < noffs; ++k) {
                int nx = ix + offs[k].dx; if (nx < 0) nx += G; else if (nx >= G) nx -= G;
                int ny = iy + offs[k].dy; if (ny < 0) ny += G; else if (ny >= G) ny -= G;
                int nz = iz + offs[k].dz; if (nz < 0) nz += G; else if (nz >= G) nz -= G;
                const int b = (nx * G + ny) * G + nz;
                int bc = starts[b + 1] - starts[b];
                if (b == c && bc > 0) bc--;
                nbcount += bc;
            }
        } else {
            nbcount = n;
        }
        const float total_cost = (float)cnt * (0.5f * (float)cnt + (float)nbcount);

        int chunk = TASK_CHUNK;
        if (total_cost > 0.0f && cnt > 8) {
            const float target = 6000.0f;
            if (total_cost > target) {
                int want = (int)(total_cost / target + 0.5f);
                if (want < 1) want = 1;
                if (want > cnt) want = cnt;
                chunk = (cnt + want - 1) / want;
                if (chunk < 8) chunk = 8;
                if (chunk > TASK_CHUNK) chunk = TASK_CHUNK;
            }
        }
        for (int p = s; p < e; p += chunk) {
            int q = p + chunk;
            if (q > e) q = e;
            tasks[ntasks].cell = c;
            tasks[ntasks].i0 = p;
            tasks[ntasks].i1 = q;
            tasks[ntasks].cost = total_cost * (float)(q - p) / (float)cnt;
            ++ntasks;
        }
    }

    /* sort tasks descending by cost (LPT) */
    if (ntasks > 1) {
        for (int t = 0; t < ntasks; ++t) order[t] = t;
        g_sort_tasks = tasks;
        qsort(order, (size_t)ntasks, sizeof(int32_t), cmp_task_cost);
        /* permute into a temporary region: reuse order by copying tasks out
           to a scratch array allocated once inside workspace tasks tail? simplest:
           use the fbuf-independent scratch via a small second array */
        Task *scratch = ws->tasks_scratch;
        for (int t = 0; t < ntasks; ++t) scratch[t] = tasks[order[t]];
        memcpy(tasks, scratch, (size_t)ntasks * sizeof(Task));
    }

#if GRID_USE_THREADS
    if (T > ntasks) T = ntasks;
    if (T < 1) T = 1;
#endif

    Job job;
    memset(&job, 0, sizeof(job));
    job.sx = sx; job.sy = sy; job.sz = sz;
    job.sm = sm; job.sq = sq; job.skind = skind;
    job.orig = orig;
    job.starts = starts;
    job.tasks = tasks;
    job.ntasks = ntasks;
    job.G = G;
    job.cells = cells;
    job.use_shift = use_shift;
    job.h = h;
    job.L = L;
    job.half_L = half_L;
    job.rc2 = rc2;
    job.rc2_safe = rc2 * (1.0 + 1e-10);
    job.inv_rc2 = 1.0 / rc2;
    job.two_inv_rc2 = 2.0 * job.inv_rc2;
    job.four_inv_rc2 = 4.0 * job.inv_rc2;
    job.eps2 = params->eps2;
    job.k_rep = params->k_rep;
    job.k_att = params->k_att;
    for (int k = 0; k < noffs; ++k) job.offs[k] = offs[k];
    job.noffs = noffs;
    job.self_idx = self_idx;
    job.fbuf = fbuf;
    job.pad_n = pad_n;
    job.stride = stride;

    double *ax = fbuf;
    double *ay = fbuf + pad_n;
    double *az = fbuf + 2u * pad_n;

#if GRID_USE_THREADS
    atomic_init(&job.next_task, 0);
#else
    job.next_task = 0;
#endif

    if (T <= 1) {
        memset(ax, 0, stride * sizeof(double));
        run_worker(&job, ax, ay, az, 0);
    } else {
#if GRID_USE_THREADS
        /* parallel clear of per-thread buffers (main clears its own here) */
        memset(ax, 0, stride * sizeof(double));

        pthread_once(&g_pool_once, pool_init);
        const int nw = T - 1;
        atomic_store_explicit(&g_done, 0, memory_order_relaxed);
        g_job = &job;
        __atomic_store_n(&g_wake, nw, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_gen, 1, __ATOMIC_RELEASE);
        if (atomic_load_explicit(&g_sleepers, memory_order_acquire) > 0) {
            pthread_mutex_lock(&g_pool_mu);
            pthread_cond_broadcast(&g_pool_cv);
            pthread_mutex_unlock(&g_pool_mu);
        }

        run_worker(&job, ax, ay, az, 0);

        int spins = 0;
        while (atomic_load_explicit(&g_done, memory_order_acquire) < nw) {
            if (++spins > 20000) { struct timespec ts = {0, 20000}; nanosleep(&ts, NULL); spins = 0; }
        }
#endif
    }

    double total_energy = 0.0;
    for (int t = 0; t < T; ++t) total_energy += job.tid_energy[t];

    /* ---------- fused merge + scatter ---------- */
    for (int32_t i = 0; i < n; ++i) {
        double fx = ax[i], fy = ay[i], fz = az[i];
        for (int t = 1; t < T; ++t) {
            const double *tb = fbuf + (size_t)t * stride;
            fx += tb[i];
            fy += tb[i + pad_n];
            fz += tb[i + 2u * pad_n];
        }
        const int32_t oi = orig[i];
        out_forces[oi].fx = fx;
        out_forces[oi].fy = fy;
        out_forces[oi].fz = fz;
    }

#if GRID_USE_THREADS
    atomic_flag_clear_explicit(&g_ws_lock, memory_order_release);
#endif
    return total_energy;
}
