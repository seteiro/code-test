#include "contract.h"

#include <arm_neon.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* =========================================================================
 * 1. 基础工具
 * ========================================================================= */

static inline double wrap_1d(double v, double L, double half_L) {
    if (v >= half_L) v -= L;
    else if (v < -half_L) v += L;
    return v;
}

static inline void *alloc_aligned64(size_t bytes) {
    size_t padded = (bytes + 63u) & ~(size_t)63u;
    if (padded == 0) padded = 64;
    void *p = aligned_alloc(64, padded);
    return p;
}

static inline double norm_coord(double x, double L, double inv_L) {
    if (x < 0.0) x += L;
    else if (x >= L) x -= L;
    if (x < 0.0 || x >= L) {
        x -= floor(x * inv_L) * L;
        if (x < 0.0) x += L;
        if (x >= L) x -= L;
    }
    return x;
}

static inline int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* =========================================================================
 * 2. 小规模单线程精确 FP64 直接 O(N^2) 路径（n <= 256）
 * ========================================================================= */

static double compute_direct(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    const double L = params->box_len;
    const double half_L = 0.5 * L;
    const double rc = params->cutoff;
    const double rc2 = rc * rc;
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

    double total_energy = 0.0;

    for (int32_t i = 0; i < n; ++i) {
        const double xi = particles[i].x;
        const double yi = particles[i].y;
        const double zi = particles[i].z;
        const double mi = particles[i].mass;
        const double qi = particles[i].charge;
        const double krm_i = k_rep * mi;
        const double kaq_i = k_att * qi;
        const int32_t ki = particles[i].kind;

        double fix = 0.0, fiy = 0.0, fiz = 0.0;

        for (int32_t j = i + 1; j < n; ++j) {
            double dx = wrap_1d(xi - particles[j].x, L, half_L);
            double dy = wrap_1d(yi - particles[j].y, L, half_L);
            double dz = wrap_1d(zi - particles[j].z, L, half_L);
            double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < rc2) {
                double s = 1.0 - r2 * inv_rc2;
                double s2 = s * s;
                double t = 1.0 / (r2 + eps2);
                double cp = (ki == particles[j].kind) ? 1.0 : -0.5;
                double A = krm_i * particles[j].mass;
                double B = (kaq_i * particles[j].charge) * cp;
                double At = A * t;
                double P = At - B;
                double Q = P * t;
                double t2 = t * t;
                double phi = s2 * Q;
                double fr = (four_inv_rc2 * s) * Q + (2.0 * s2 * t2) * (At + P);
                total_energy += phi;
                double fx = fr * dx;
                double fy = fr * dy;
                double fz = fr * dz;
                fix += fx;
                fiy += fy;
                fiz += fz;
                out_forces[j].fx -= fx;
                out_forces[j].fy -= fy;
                out_forces[j].fz -= fz;
            }
        }
        out_forces[i].fx += fix;
        out_forces[i].fy += fiy;
        out_forces[i].fz += fiz;
    }

    return total_energy;
}

/* =========================================================================
 * 3. 数据结构
 * ========================================================================= */

typedef struct __attribute__((aligned(64))) {
    double x, y, z;
    double mass, charge;
    double kind;
    int32_t compact_id;
    int32_t _pad;
} ParticleExact;

typedef struct {
    double x;
    int32_t orig_idx;
} TempP;

typedef struct {
    int32_t base, real_start, real_end, end;
    int32_t compact_start, count;
    int32_t left_cnt, right_cnt;
    int32_t cy, cz;
    double ymin, ymax, zmin, zmax;
} PencilInfo;

typedef struct {
    int32_t pencil_id;
    int32_t i_start, i_end;
    uint32_t est_work;
} WorkChunk;

typedef struct __attribute__((aligned(64))) {
    Force3D *f_local;
    uint8_t *touched_pencil;
    double local_energy;
    int32_t tid;
} ThreadScratch;

typedef struct {
    int dy_off, dz_off;
    double off_y, off_z;
    double rx_max;
} NbrOffset;

/* 邻居偏移模板：最多 K=2 -> 12 个半壳偏移 */
#define MAX_NBRS 12

typedef struct {
    int32_t M, K;
    int num_offs;
    int dy_off[MAX_NBRS];
    int dz_off[MAX_NBRS];
} GridShape;

/* =========================================================================
 * 4. 全局工作区与常驻线程池
 * ========================================================================= */

#define MAX_THREADS 16

static struct {
    int initialized;
    int num_threads;
    int use_threads;

    /* 缓冲容量 */
    int32_t cap_n;
    int32_t cap_total;
    int32_t cap_pencils;
    int32_t cap_chunks;

    /* 主数组 */
    double *norm_x;
    int32_t *p_pencil;
    int32_t *orig_of_compact;

    TempP *temp_p;
    int32_t *write_pos;

    PencilInfo *pencils;
    int32_t *nonempty;
    int32_t num_nonempty;

    double *sx_scan;
    float *fx32, *fy32, *fz32;
    ParticleExact *exact;

    WorkChunk *chunks;
    int32_t num_chunks;

    /* 线程私有 scratch */
    ThreadScratch *scratch;

    /* 线程池 */
    pthread_t *workers;
    pthread_mutex_t mtx;
    pthread_cond_t cv_start;
    atomic_uint_fast64_t job_gen;
    atomic_int active_workers;
    atomic_int sleeping_workers;
    atomic_int shutdown_flag;

    /* 当前 phase */
    atomic_int next_item;
    int current_phase;
    int started;

    /* 当前调用上下文（供 worker 使用） */
    Force3D *out_forces_ptr;
    int32_t n;
    const Particle *particles;
    SimParams params;
    GridShape shape;
    NbrOffset nbrs[MAX_NBRS];
    int num_nbrs;
    double rc_ghost;
    double inv_h;
    double L;
    double rc;
    double rc2;
} WS;

static void execute_phase(int32_t tid);

/* 阶段编号 */
enum {
    PHASE_SORT_PACK = 1,
    PHASE_COMPUTE = 2,
    PHASE_REDUCE = 3
};

static void pool_shutdown(void) {
    if (!WS.initialized) return;
    atomic_store_explicit(&WS.shutdown_flag, 1, memory_order_seq_cst);
    atomic_fetch_add_explicit(&WS.job_gen, 1, memory_order_seq_cst);
    pthread_mutex_lock(&WS.mtx);
    pthread_cond_broadcast(&WS.cv_start);
    pthread_mutex_unlock(&WS.mtx);
    for (int i = 0; i < WS.num_threads - 1; ++i) {
        pthread_join(WS.workers[i], NULL);
    }
    WS.initialized = 0;
    (void)WS;
}

static void *worker_main(void *arg) {
    int32_t tid = (int32_t)(intptr_t)arg;
    int64_t my_gen = (int64_t)atomic_load_explicit(&WS.job_gen, memory_order_acquire);
    for (;;) {
        /* 短自旋 */
        int spin = 0;
        while (atomic_load_explicit(&WS.job_gen, memory_order_acquire) == (uint64_t)my_gen) {
            if (spin++ >= 4000) break;
            __asm__ volatile("yield" ::: "memory");
        }
        if (atomic_load_explicit(&WS.job_gen, memory_order_acquire) == (uint64_t)my_gen) {
            pthread_mutex_lock(&WS.mtx);
            atomic_fetch_add_explicit(&WS.sleeping_workers, 1, memory_order_seq_cst);
            while (atomic_load_explicit(&WS.job_gen, memory_order_seq_cst) == (uint64_t)my_gen &&
                   !atomic_load_explicit(&WS.shutdown_flag, memory_order_seq_cst)) {
                pthread_cond_wait(&WS.cv_start, &WS.mtx);
            }
            atomic_fetch_sub_explicit(&WS.sleeping_workers, 1, memory_order_seq_cst);
            pthread_mutex_unlock(&WS.mtx);
        }
        if (atomic_load_explicit(&WS.shutdown_flag, memory_order_seq_cst)) return NULL;

        my_gen = (int64_t)atomic_load_explicit(&WS.job_gen, memory_order_acquire);
        /* 新任务到达：执行 phase */
        execute_phase(tid);
        atomic_fetch_sub_explicit(&WS.active_workers, 1, memory_order_acq_rel);
    }
}

/* =========================================================================
 * 5. 全局缓冲区扩容
 * ========================================================================= */

static void ensure_workspace(int32_t n, int32_t total_slots, int32_t num_pencils, int32_t num_chunks) {
    if (n > WS.cap_n) {
        int32_t new_n = n + (n >> 1) + 64;
        double *nx = (double *)alloc_aligned64((size_t)(new_n + 16) * sizeof(double));
        int32_t *pp = (int32_t *)alloc_aligned64((size_t)(new_n + 16) * sizeof(int32_t));
        int32_t *oc = (int32_t *)alloc_aligned64((size_t)(new_n + 16) * sizeof(int32_t));
        TempP *tp = (TempP *)alloc_aligned64((size_t)(new_n + 16) * sizeof(TempP));
        int32_t *wp = (int32_t *)alloc_aligned64((size_t)(new_n + 16) * sizeof(int32_t));

        if (!nx || !pp || !oc || !tp || !wp) {
            free(nx); free(pp); free(oc); free(tp); free(wp);
            return;
        }
        free(WS.norm_x); free(WS.p_pencil); free(WS.orig_of_compact);
        free(WS.temp_p); free(WS.write_pos);
        WS.norm_x = nx; WS.p_pencil = pp; WS.orig_of_compact = oc;
        WS.temp_p = tp; WS.write_pos = wp;
        WS.cap_n = new_n;

        /* 扩容各线程 f_local（务必清零）并置空指针 */
        for (int t = 0; t < WS.num_threads; ++t) {
            Force3D *nf = (Force3D *)alloc_aligned64((size_t)(new_n + 16) * sizeof(Force3D));
            if (!nf) continue;
            memset(nf, 0, (size_t)(new_n + 16) * sizeof(Force3D));
            free(WS.scratch[t].f_local);
            WS.scratch[t].f_local = nf;
        }
    }

    if (total_slots > WS.cap_total) {
        int32_t new_total = total_slots + (total_slots >> 1) + 256;
        double *sx = (double *)alloc_aligned64((size_t)(new_total + 16) * sizeof(double));
        float *fx = (float *)alloc_aligned64((size_t)(new_total + 16) * sizeof(float));
        float *fy = (float *)alloc_aligned64((size_t)(new_total + 16) * sizeof(float));
        float *fz = (float *)alloc_aligned64((size_t)(new_total + 16) * sizeof(float));
        ParticleExact *ex = (ParticleExact *)alloc_aligned64((size_t)(new_total + 16) * sizeof(ParticleExact));
        if (!sx || !fx || !fy || !fz || !ex) {
            free(sx); free(fx); free(fy); free(fz); free(ex);
            return;
        }
        free(WS.sx_scan); free(WS.fx32); free(WS.fy32); free(WS.fz32); free(WS.exact);
        WS.sx_scan = sx; WS.fx32 = fx; WS.fy32 = fy; WS.fz32 = fz; WS.exact = ex;
        WS.cap_total = new_total;
    }

    if (num_pencils > WS.cap_pencils) {
        int32_t new_p = num_pencils + (num_pencils >> 1) + 64;
        PencilInfo *pn = (PencilInfo *)alloc_aligned64((size_t)new_p * sizeof(PencilInfo));
        int32_t *ne = (int32_t *)alloc_aligned64((size_t)new_p * sizeof(int32_t));
        if (!pn || !ne) { free(pn); free(ne); return; }
        free(WS.pencils); free(WS.nonempty);
        WS.pencils = pn; WS.nonempty = ne;
        WS.cap_pencils = new_p;

        for (int t = 0; t < WS.num_threads; ++t) {
            uint8_t *tp = (uint8_t *)alloc_aligned64((size_t)new_p);
            if (!tp) continue;
            memset(tp, 0, (size_t)new_p);
            free(WS.scratch[t].touched_pencil);
            WS.scratch[t].touched_pencil = tp;
        }
    }

    if (num_chunks > WS.cap_chunks) {
        int32_t new_c = num_chunks + (num_chunks >> 1) + 256;
        WorkChunk *ck = (WorkChunk *)alloc_aligned64((size_t)new_c * sizeof(WorkChunk));
        if (!ck) return;
        free(WS.chunks);
        WS.chunks = ck;
        WS.cap_chunks = new_c;
    }
}

static void pool_init(void) {
    memset(&WS, 0, sizeof(WS));
    int nc = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (nc < 1) nc = 1;
    if (nc > MAX_THREADS) nc = MAX_THREADS;
    WS.num_threads = nc;
    WS.use_threads = (nc > 1) ? 1 : 0;

    pthread_mutex_init(&WS.mtx, NULL);
    pthread_cond_init(&WS.cv_start, NULL);
    atomic_store(&WS.job_gen, 0);
    atomic_store(&WS.active_workers, 0);
    atomic_store(&WS.sleeping_workers, 0);
    atomic_store(&WS.shutdown_flag, 0);
    atomic_store(&WS.next_item, 0);

    WS.scratch = (ThreadScratch *)alloc_aligned64((size_t)nc * sizeof(ThreadScratch));
    if (!WS.scratch) return;
    memset(WS.scratch, 0, (size_t)nc * sizeof(ThreadScratch));
    for (int t = 0; t < nc; ++t) WS.scratch[t].tid = t;

    if (nc > 1) {
        WS.workers = (pthread_t *)malloc((size_t)(nc - 1) * sizeof(pthread_t));
        if (!WS.workers) {
            WS.use_threads = (nc > 1) ? 1 : 0;
            WS.num_threads = 1;
        } else {
            for (int t = 1; t < nc; ++t) {
                pthread_create(&WS.workers[t - 1], NULL, worker_main, (void *)(intptr_t)t);
            }
            WS.started = 1;
            atexit(pool_shutdown);
        }
    }
    WS.initialized = 1;
}

/* =========================================================================
 * 6. 网格参数与半壳邻居表
 * ========================================================================= */

static void build_grid_shape(int32_t n, double L, double rc, GridShape *sh) {
    int32_t M_k2 = (int32_t)floor(2.0 * L / rc);
    int32_t M_k1 = (int32_t)floor(L / rc);
    int32_t M_cap = 96;
    while (M_cap > 8 && (int64_t)M_cap * M_cap > 2 * (int64_t)n) M_cap--;

    int32_t M, K;
    if (M_k2 >= 5 && M_k2 <= M_cap) {
        M = M_k2; K = 2;
    } else if (M_k1 >= 3) {
        M = (M_k1 <= M_cap) ? M_k1 : M_cap;
        K = 1;
    } else {
        M = 1; K = 0;
    }
    sh->M = M;
    sh->K = K;
    sh->num_offs = 0;
    for (int dy = -K; dy <= K; ++dy) {
        for (int dz = -K; dz <= K; ++dz) {
            if (dz > 0 || (dz == 0 && dy > 0)) {
                sh->dy_off[sh->num_offs] = dy;
                sh->dz_off[sh->num_offs] = dz;
                sh->num_offs++;
            }
        }
    }
}

/* =========================================================================
 * 7. 排序（手写插入 + 迭代三路快速排序，禁 qsort）
 * ========================================================================= */

static void sort_temp_p(TempP *a, int32_t cnt) {
    if (cnt <= 1) return;
    if (cnt <= 24) {
        for (int32_t i = 1; i < cnt; ++i) {
            TempP key = a[i];
            int32_t j = i - 1;
            while (j >= 0 && a[j].x > key.x) {
                a[j + 1] = a[j];
                --j;
            }
            a[j + 1] = key;
        }
        return;
    }
    /* 迭代三路快速排序 */
    int32_t lo = 0, hi = cnt - 1;
    int32_t stack_lo[64], stack_hi[64];
    int sp = 0;
    stack_lo[sp] = lo; stack_hi[sp] = hi; sp++;

    while (sp > 0) {
        sp--;
        lo = stack_lo[sp]; hi = stack_hi[sp];
        while (lo < hi) {
            if (hi - lo <= 24) {
                for (int32_t i = lo + 1; i <= hi; ++i) {
                    TempP key = a[i];
                    int32_t j = i - 1;
                    while (j >= lo && a[j].x > key.x) {
                        a[j + 1] = a[j];
                        --j;
                    }
                    a[j + 1] = key;
                }
                break;
            }
            /* 三数取中 */
            int32_t mid = lo + ((hi - lo) >> 1);
            double xlo = a[lo].x, xmid = a[mid].x, xhi = a[hi].x;
            double pivot;
            if (xlo < xmid) {
                if (xmid < xhi) pivot = xmid;
                else if (xlo < xhi) pivot = xhi;
                else pivot = xlo;
            } else {
                if (xlo < xhi) pivot = xlo;
                else if (xmid < xhi) pivot = xhi;
                else pivot = xmid;
            }
            /* 三路划分: [lo..lt) < pivot, [lt..gt] == pivot, (gt..hi] > pivot */
            int32_t lt = lo, i = lo, gt = hi;
            while (i <= gt) {
                if (a[i].x < pivot) {
                    TempP tmp = a[lt]; a[lt] = a[i]; a[i] = tmp;
                    lt++; i++;
                } else if (a[i].x > pivot) {
                    TempP tmp = a[i]; a[i] = a[gt]; a[gt] = tmp;
                    gt--;
                } else {
                    i++;
                }
            }
            /* 压入较大的区间，先处理较小 */
            int32_t left_len = lt - lo;
            int32_t right_len = hi - gt;
            if (left_len < right_len) {
                if (lt - 1 > lo) { stack_lo[sp] = lo; stack_hi[sp] = lt - 1; sp++; }
                lo = gt + 1;
            } else {
                if (gt + 1 < hi) { stack_lo[sp] = gt + 1; stack_hi[sp] = hi; sp++; }
                hi = lt - 1;
            }
        }
    }
}

/* =========================================================================
 * 8. 内层 NEON 精确计算
 * ========================================================================= */

/* 精算一组命中 |hits| 个 j 索引，并把结果累加到 *acc_*（i 的累加器）和 f_local[j] */
static inline void compute_hits_f64_neon(
    const int32_t *hits, int32_t nhits,
    double xi, double yi, double zi,
    double krm_i, double kaq_i, double ki,
    const ParticleExact *exact,
    Force3D *f_local,
    double *acc_e, double *acc_fx, double *acc_fy, double *acc_fz,
    double rc2, double inv_rc2, double four_inv_rc2, double eps2
) {
    float64x2_t v_xi = vdupq_n_f64(xi);
    float64x2_t v_yi = vdupq_n_f64(yi);
    float64x2_t v_zi = vdupq_n_f64(zi);
    float64x2_t v_rc2 = vdupq_n_f64(rc2);
    float64x2_t v_inv_rc2 = vdupq_n_f64(inv_rc2);
    float64x2_t v_four_inv_rc2 = vdupq_n_f64(four_inv_rc2);
    float64x2_t v_eps2 = vdupq_n_f64(eps2);
    float64x2_t v_one = vdupq_n_f64(1.0);
    float64x2_t v_neg_half = vdupq_n_f64(-0.5);
    float64x2_t v_zero = vdupq_n_f64(0.0);
    float64x2_t v_krm = vdupq_n_f64(krm_i);
    float64x2_t v_kaq = vdupq_n_f64(kaq_i);
    float64x2_t v_ki = vdupq_n_f64(ki);

    float64x2_t v_e = vdupq_n_f64(0.0);
    float64x2_t v_fx = vdupq_n_f64(0.0);
    float64x2_t v_fy = vdupq_n_f64(0.0);
    float64x2_t v_fz = vdupq_n_f64(0.0);

    int32_t k = 0;
    /* 4-wide 主循环：两组 float64x2_t 并行发射 vdivq */
    for (; k + 4 <= nhits; k += 4) {
        const ParticleExact *p0 = &exact[hits[k + 0]];
        const ParticleExact *p1 = &exact[hits[k + 1]];
        const ParticleExact *p2 = &exact[hits[k + 2]];
        const ParticleExact *p3 = &exact[hits[k + 3]];

        float64x2_t xj0 = vcombine_f64(vld1_f64(&p0->x), vld1_f64(&p1->x));
        float64x2_t yj0 = vcombine_f64(vld1_f64(&p0->y), vld1_f64(&p1->y));
        float64x2_t zj0 = vcombine_f64(vld1_f64(&p0->z), vld1_f64(&p1->z));
        float64x2_t mj0 = vcombine_f64(vld1_f64(&p0->mass), vld1_f64(&p1->mass));
        float64x2_t qj0 = vcombine_f64(vld1_f64(&p0->charge), vld1_f64(&p1->charge));
        float64x2_t kj0 = vcombine_f64(vld1_f64(&p0->kind), vld1_f64(&p1->kind));

        float64x2_t xj1 = vcombine_f64(vld1_f64(&p2->x), vld1_f64(&p3->x));
        float64x2_t yj1 = vcombine_f64(vld1_f64(&p2->y), vld1_f64(&p3->y));
        float64x2_t zj1 = vcombine_f64(vld1_f64(&p2->z), vld1_f64(&p3->z));
        float64x2_t mj1 = vcombine_f64(vld1_f64(&p2->mass), vld1_f64(&p3->mass));
        float64x2_t qj1 = vcombine_f64(vld1_f64(&p2->charge), vld1_f64(&p3->charge));
        float64x2_t kj1 = vcombine_f64(vld1_f64(&p2->kind), vld1_f64(&p3->kind));

        float64x2_t dx0 = vsubq_f64(v_xi, xj0);
        float64x2_t dy0 = vsubq_f64(v_yi, yj0);
        float64x2_t dz0 = vsubq_f64(v_zi, zj0);
        float64x2_t r20 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx0, dx0), dy0, dy0), dz0, dz0);

        float64x2_t dx1 = vsubq_f64(v_xi, xj1);
        float64x2_t dy1 = vsubq_f64(v_yi, yj1);
        float64x2_t dz1 = vsubq_f64(v_zi, zj1);
        float64x2_t r21 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx1, dx1), dy1, dy1), dz1, dz1);

        /* 连续发射两条除法 */
        float64x2_t t0 = vdivq_f64(v_one, vaddq_f64(r20, v_eps2));
        float64x2_t t1 = vdivq_f64(v_one, vaddq_f64(r21, v_eps2));

        uint64x2_t mask0 = vcltq_f64(r20, v_rc2);
        uint64x2_t mask1 = vcltq_f64(r21, v_rc2);

        float64x2_t s0 = vfmsq_f64(v_one, r20, v_inv_rc2);
        float64x2_t s1 = vfmsq_f64(v_one, r21, v_inv_rc2);
        float64x2_t s20 = vmulq_f64(s0, s0);
        float64x2_t s21 = vmulq_f64(s1, s1);

        float64x2_t cp0 = vbslq_f64(vceqq_f64(v_ki, kj0), v_one, v_neg_half);
        float64x2_t cp1 = vbslq_f64(vceqq_f64(v_ki, kj1), v_one, v_neg_half);
        float64x2_t A0 = vmulq_f64(v_krm, mj0);
        float64x2_t A1 = vmulq_f64(v_krm, mj1);
        float64x2_t B0 = vmulq_f64(vmulq_f64(v_kaq, qj0), cp0);
        float64x2_t B1 = vmulq_f64(vmulq_f64(v_kaq, qj1), cp1);

        float64x2_t At0 = vmulq_f64(A0, t0);
        float64x2_t At1 = vmulq_f64(A1, t1);
        float64x2_t P0 = vsubq_f64(At0, B0);
        float64x2_t P1 = vsubq_f64(At1, B1);
        float64x2_t Q0 = vmulq_f64(P0, t0);
        float64x2_t Q1 = vmulq_f64(P1, t1);
        float64x2_t t20 = vmulq_f64(t0, t0);
        float64x2_t t21 = vmulq_f64(t1, t1);

        float64x2_t phi0 = vmulq_f64(s20, Q0);
        float64x2_t phi1 = vmulq_f64(s21, Q1);
        float64x2_t c10 = vmulq_f64(v_four_inv_rc2, s0);
        float64x2_t c11 = vmulq_f64(v_four_inv_rc2, s1);
        float64x2_t c20 = vmulq_f64(vaddq_f64(s20, s20), t20);
        float64x2_t c21 = vmulq_f64(vaddq_f64(s21, s21), t21);
        float64x2_t fr0 = vfmaq_f64(vmulq_f64(c10, Q0), c20, vaddq_f64(At0, P0));
        float64x2_t fr1 = vfmaq_f64(vmulq_f64(c11, Q1), c21, vaddq_f64(At1, P1));

        phi0 = vbslq_f64(mask0, phi0, v_zero);
        phi1 = vbslq_f64(mask1, phi1, v_zero);
        fr0 = vbslq_f64(mask0, fr0, v_zero);
        fr1 = vbslq_f64(mask1, fr1, v_zero);

        float64x2_t fx0 = vmulq_f64(fr0, dx0);
        float64x2_t fy0 = vmulq_f64(fr0, dy0);
        float64x2_t fz0 = vmulq_f64(fr0, dz0);
        float64x2_t fx1 = vmulq_f64(fr1, dx1);
        float64x2_t fy1 = vmulq_f64(fr1, dy1);
        float64x2_t fz1 = vmulq_f64(fr1, dz1);

        v_e = vaddq_f64(v_e, phi0);
        v_e = vaddq_f64(v_e, phi1);
        v_fx = vaddq_f64(v_fx, fx0);
        v_fx = vaddq_f64(v_fx, fx1);
        v_fy = vaddq_f64(v_fy, fy0);
        v_fy = vaddq_f64(v_fy, fy1);
        v_fz = vaddq_f64(v_fz, fz0);
        v_fz = vaddq_f64(v_fz, fz1);

        Force3D *fj0 = &f_local[p0->compact_id];
        fj0->fx -= vgetq_lane_f64(fx0, 0);
        fj0->fy -= vgetq_lane_f64(fy0, 0);
        fj0->fz -= vgetq_lane_f64(fz0, 0);
        Force3D *fj1 = &f_local[p1->compact_id];
        fj1->fx -= vgetq_lane_f64(fx0, 1);
        fj1->fy -= vgetq_lane_f64(fy0, 1);
        fj1->fz -= vgetq_lane_f64(fz0, 1);
        Force3D *fj2 = &f_local[p2->compact_id];
        fj2->fx -= vgetq_lane_f64(fx1, 0);
        fj2->fy -= vgetq_lane_f64(fy1, 0);
        fj2->fz -= vgetq_lane_f64(fz1, 0);
        Force3D *fj3 = &f_local[p3->compact_id];
        fj3->fx -= vgetq_lane_f64(fx1, 1);
        fj3->fy -= vgetq_lane_f64(fy1, 1);
        fj3->fz -= vgetq_lane_f64(fz1, 1);
    }

    *acc_e += vgetq_lane_f64(v_e, 0) + vgetq_lane_f64(v_e, 1);
    *acc_fx += vgetq_lane_f64(v_fx, 0) + vgetq_lane_f64(v_fx, 1);
    *acc_fy += vgetq_lane_f64(v_fy, 0) + vgetq_lane_f64(v_fy, 1);
    *acc_fz += vgetq_lane_f64(v_fz, 0) + vgetq_lane_f64(v_fz, 1);
    v_e = vdupq_n_f64(0.0);
    v_fx = vdupq_n_f64(0.0);
    v_fy = vdupq_n_f64(0.0);
    v_fz = vdupq_n_f64(0.0);

    /* 剩余 2-wide */
    for (; k + 2 <= nhits; k += 2) {
        const ParticleExact *p0 = &exact[hits[k + 0]];
        const ParticleExact *p1 = &exact[hits[k + 1]];

        float64x2_t xj = vcombine_f64(vld1_f64(&p0->x), vld1_f64(&p1->x));
        float64x2_t yj = vcombine_f64(vld1_f64(&p0->y), vld1_f64(&p1->y));
        float64x2_t zj = vcombine_f64(vld1_f64(&p0->z), vld1_f64(&p1->z));
        float64x2_t mj = vcombine_f64(vld1_f64(&p0->mass), vld1_f64(&p1->mass));
        float64x2_t qj = vcombine_f64(vld1_f64(&p0->charge), vld1_f64(&p1->charge));
        float64x2_t kj = vcombine_f64(vld1_f64(&p0->kind), vld1_f64(&p1->kind));

        float64x2_t dx = vsubq_f64(v_xi, xj);
        float64x2_t dy = vsubq_f64(v_yi, yj);
        float64x2_t dz = vsubq_f64(v_zi, zj);
        float64x2_t r2 = vfmaq_f64(vfmaq_f64(vmulq_f64(dx, dx), dy, dy), dz, dz);

        uint64x2_t mask = vcltq_f64(r2, v_rc2);
        float64x2_t t = vdivq_f64(v_one, vaddq_f64(r2, v_eps2));
        float64x2_t s = vfmsq_f64(v_one, r2, v_inv_rc2);
        float64x2_t s2 = vmulq_f64(s, s);
        float64x2_t cp = vbslq_f64(vceqq_f64(v_ki, kj), v_one, v_neg_half);
        float64x2_t A = vmulq_f64(v_krm, mj);
        float64x2_t B = vmulq_f64(vmulq_f64(v_kaq, qj), cp);

        float64x2_t At = vmulq_f64(A, t);
        float64x2_t P = vsubq_f64(At, B);
        float64x2_t Q = vmulq_f64(P, t);
        float64x2_t t2 = vmulq_f64(t, t);
        float64x2_t phi = vmulq_f64(s2, Q);
        float64x2_t c1 = vmulq_f64(v_four_inv_rc2, s);
        float64x2_t c2 = vmulq_f64(vaddq_f64(s2, s2), t2);
        float64x2_t fr = vfmaq_f64(vmulq_f64(c1, Q), c2, vaddq_f64(At, P));

        phi = vbslq_f64(mask, phi, v_zero);
        fr = vbslq_f64(mask, fr, v_zero);

        float64x2_t fx = vmulq_f64(fr, dx);
        float64x2_t fy = vmulq_f64(fr, dy);
        float64x2_t fz = vmulq_f64(fr, dz);

        v_e = vaddq_f64(v_e, phi);
        v_fx = vaddq_f64(v_fx, fx);
        v_fy = vaddq_f64(v_fy, fy);
        v_fz = vaddq_f64(v_fz, fz);

        Force3D *fj0 = &f_local[p0->compact_id];
        fj0->fx -= vgetq_lane_f64(fx, 0);
        fj0->fy -= vgetq_lane_f64(fy, 0);
        fj0->fz -= vgetq_lane_f64(fz, 0);
        Force3D *fj1 = &f_local[p1->compact_id];
        fj1->fx -= vgetq_lane_f64(fx, 1);
        fj1->fy -= vgetq_lane_f64(fy, 1);
        fj1->fz -= vgetq_lane_f64(fz, 1);
    }

    *acc_e += vgetq_lane_f64(v_e, 0) + vgetq_lane_f64(v_e, 1);
    *acc_fx += vgetq_lane_f64(v_fx, 0) + vgetq_lane_f64(v_fx, 1);
    *acc_fy += vgetq_lane_f64(v_fy, 0) + vgetq_lane_f64(v_fy, 1);
    *acc_fz += vgetq_lane_f64(v_fz, 0) + vgetq_lane_f64(v_fz, 1);

    /* 剩余 1 标量 */
    for (; k < nhits; ++k) {
        const ParticleExact *p0 = &exact[hits[k]];
        double dx = xi - p0->x;
        double dy = yi - p0->y;
        double dz = zi - p0->z;
        double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < rc2) {
            double s = 1.0 - r2 * inv_rc2;
            double s2 = s * s;
            double t = 1.0 / (r2 + eps2);
            double cp = (ki == p0->kind) ? 1.0 : -0.5;
            double A = krm_i * p0->mass;
            double B = (kaq_i * p0->charge) * cp;
            double At = A * t;
            double P = At - B;
            double Q = P * t;
            double t2 = t * t;
            double phi = s2 * Q;
            double fr = (four_inv_rc2 * s) * Q + (2.0 * s2 * t2) * (At + P);
            *acc_e += phi;
            double fx = fr * dx;
            double fy = fr * dy;
            double fz = fr * dz;
            *acc_fx += fx;
            *acc_fy += fy;
            *acc_fz += fz;
            Force3D *fj = &f_local[p0->compact_id];
            fj->fx -= fx;
            fj->fy -= fy;
            fj->fz -= fz;
        }
    }
}

/* 阶段 A：8-wide FP32 粗筛 + 刷 hits */
static inline void process_window(
    int32_t j_start, int32_t j_stop,
    double xi, double yi, double zi,
    double krm_i, double kaq_i, double ki,
    const float *fx32, const float *fy32, const float *fz32,
    const ParticleExact *exact,
    Force3D *f_local,
    double *acc_e, double *acc_fx, double *acc_fy, double *acc_fz,
    float rc2_f32_hi,
    double rc2, double inv_rc2, double four_inv_rc2, double eps2
) {
    if (j_start >= j_stop) return;

    float32x4_t vxi = vdupq_n_f32((float)xi);
    float32x4_t vyi = vdupq_n_f32((float)yi);
    float32x4_t vzi = vdupq_n_f32((float)zi);
    float32x4_t vrc2 = vdupq_n_f32(rc2_f32_hi);
    uint32x4_t w_lo = (uint32x4_t){1u, 2u, 4u, 8u};
    uint32x4_t w_hi = (uint32x4_t){16u, 32u, 64u, 128u};

    int32_t hits[64];
    int32_t nhits = 0;

    int32_t j = j_start;
    for (; j + 8 <= j_stop; j += 8) {
        float32x4_t dx0 = vsubq_f32(vxi, vld1q_f32(fx32 + j));
        float32x4_t dy0 = vsubq_f32(vyi, vld1q_f32(fy32 + j));
        float32x4_t dz0 = vsubq_f32(vzi, vld1q_f32(fz32 + j));
        float32x4_t r20 = vfmaq_f32(vfmaq_f32(vmulq_f32(dx0, dx0), dy0, dy0), dz0, dz0);
        uint32x4_t m0 = vcltq_f32(r20, vrc2);

        float32x4_t dx1 = vsubq_f32(vxi, vld1q_f32(fx32 + j + 4));
        float32x4_t dy1 = vsubq_f32(vyi, vld1q_f32(fy32 + j + 4));
        float32x4_t dz1 = vsubq_f32(vzi, vld1q_f32(fz32 + j + 4));
        float32x4_t r21 = vfmaq_f32(vfmaq_f32(vmulq_f32(dx1, dx1), dy1, dy1), dz1, dz1);
        uint32x4_t m1 = vcltq_f32(r21, vrc2);

        uint32_t bits = vaddvq_u32(vorrq_u32(vandq_u32(m0, w_lo), vandq_u32(m1, w_hi)));
        while (bits) {
            int lane = __builtin_ctz(bits);
            hits[nhits++] = j + lane;
            bits &= bits - 1u;
        }
        if (nhits >= 48) {
            compute_hits_f64_neon(hits, nhits, xi, yi, zi, krm_i, kaq_i, ki,
                                  exact, f_local, acc_e, acc_fx, acc_fy, acc_fz,
                                  rc2, inv_rc2, four_inv_rc2, eps2);
            nhits = 0;
        }
    }
    for (; j + 4 <= j_stop; j += 4) {
        float32x4_t dx0 = vsubq_f32(vxi, vld1q_f32(fx32 + j));
        float32x4_t dy0 = vsubq_f32(vyi, vld1q_f32(fy32 + j));
        float32x4_t dz0 = vsubq_f32(vzi, vld1q_f32(fz32 + j));
        float32x4_t r20 = vfmaq_f32(vfmaq_f32(vmulq_f32(dx0, dx0), dy0, dy0), dz0, dz0);
        uint32x4_t m0 = vcltq_f32(r20, vrc2);
        uint32_t bits = vaddvq_u32(vandq_u32(m0, w_lo));
        while (bits) {
            int lane = __builtin_ctz(bits);
            hits[nhits++] = j + lane;
            bits &= bits - 1u;
        }
        if (nhits >= 48) {
            compute_hits_f64_neon(hits, nhits, xi, yi, zi, krm_i, kaq_i, ki,
                                  exact, f_local, acc_e, acc_fx, acc_fy, acc_fz,
                                  rc2, inv_rc2, four_inv_rc2, eps2);
            nhits = 0;
        }
    }
    for (; j < j_stop; ++j) {
        float dx = (float)xi - fx32[j];
        float dy = (float)yi - fy32[j];
        float dz = (float)zi - fz32[j];
        float r2 = dx * dx + dy * dy + dz * dz;
        if (r2 < rc2_f32_hi) {
            hits[nhits++] = j;
            if (nhits >= 48) {
                compute_hits_f64_neon(hits, nhits, xi, yi, zi, krm_i, kaq_i, ki,
                                      exact, f_local, acc_e, acc_fx, acc_fy, acc_fz,
                                      rc2, inv_rc2, four_inv_rc2, eps2);
                nhits = 0;
            }
        }
    }
    if (nhits > 0) {
        compute_hits_f64_neon(hits, nhits, xi, yi, zi, krm_i, kaq_i, ki,
                              exact, f_local, acc_e, acc_fx, acc_fy, acc_fz,
                              rc2, inv_rc2, four_inv_rc2, eps2);
    }
}

/* 无分支 lower_bound: 返回 [lo, hi) 中首个 sx_scan >= target 的位置 */
static inline int32_t lower_bound_sx(const double *sx, int32_t lo, int32_t hi, double target) {
    while (lo < hi) {
        int32_t mid = lo + ((hi - lo) >> 1);
        if (sx[mid] < target) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* =========================================================================
 * 9. 三个阶段的具体执行
 * ========================================================================= */

static void phase_sort_pack(int32_t tid) {
    (void)tid;
    for (;;) {
        int32_t idx = atomic_fetch_add_explicit(&WS.next_item, 1, memory_order_relaxed);
        if (idx >= WS.num_nonempty) break;
        int32_t p = WS.nonempty[idx];
        PencilInfo *pi = &WS.pencils[p];
        int32_t cnt = pi->count;
        if (cnt <= 0) continue;

        TempP *tp = &WS.temp_p[pi->compact_start];
        sort_temp_p(tp, cnt);

        const Particle *particles = WS.particles;
        const double L = WS.L;
        const double rc_ghost = WS.rc_ghost;

        int32_t real_s = pi->real_start;
        double ymin = 1e300, ymax = -1e300, zmin = 1e300, zmax = -1e300;
        int32_t compact_s = pi->compact_start;

        for (int32_t k = 0; k < cnt; ++k) {
            int32_t oid = tp[k].orig_idx;
            const Particle *pp = &particles[oid];
            double y = pp->y;
            double z = pp->z;
            if (y < 0.0) y += L; else if (y >= L) y -= L;
            if (z < 0.0) z += L; else if (z >= L) z -= L;
            if (y < 0.0 || y >= L) y = norm_coord(y, L, 1.0 / L);
            if (z < 0.0 || z >= L) z = norm_coord(z, L, 1.0 / L);
            if (y < ymin) ymin = y;
            if (y > ymax) ymax = y;
            if (z < zmin) zmin = z;
            if (z > zmax) zmax = z;

            int32_t slot = real_s + k;
            double x = tp[k].x;
            WS.sx_scan[slot] = x;
            WS.fx32[slot] = (float)x;
            WS.fy32[slot] = (float)y;
            WS.fz32[slot] = (float)z;
            ParticleExact *ex = &WS.exact[slot];
            ex->x = x; ex->y = y; ex->z = z;
            ex->mass = pp->mass;
            ex->charge = pp->charge;
            ex->kind = (double)pp->kind;
            ex->compact_id = compact_s + k;
            ex->_pad = 0;

            WS.orig_of_compact[compact_s + k] = oid;
        }
        pi->ymin = ymin; pi->ymax = ymax;
        pi->zmin = zmin; pi->zmax = zmax;

        /* 右侧 Ghost */
        int32_t r = 0;
        int32_t r_end = pi->end;
        int32_t r_dst = pi->real_end;
        for (int32_t k = 0; k < cnt; ++k) {
            double x = WS.sx_scan[real_s + k];
            if (x <= rc_ghost) {
                double xg = x + L;
                int32_t slot = r_dst + r;
                WS.sx_scan[slot] = xg;
                WS.fx32[slot] = (float)xg;
                WS.fy32[slot] = WS.fy32[real_s + k];
                WS.fz32[slot] = WS.fz32[real_s + k];
                ParticleExact *ex = &WS.exact[slot];
                ex->x = xg;
                ex->y = WS.exact[real_s + k].y;
                ex->z = WS.exact[real_s + k].z;
                ex->mass = WS.exact[real_s + k].mass;
                ex->charge = WS.exact[real_s + k].charge;
                ex->kind = WS.exact[real_s + k].kind;
                ex->compact_id = WS.exact[real_s + k].compact_id;
                ex->_pad = 0;
                r++;
            } else {
                break;
            }
        }
        (void)r_end;
        /* 左侧 Ghost（正序复制保持升序） */
        int32_t k_lo = cnt;
        for (int32_t k = cnt - 1; k >= 0; --k) {
            if (WS.sx_scan[real_s + k] >= L - rc_ghost) k_lo = k;
            else break;
        }
        int32_t l_dst = pi->base;
        int32_t l = 0;
        for (int32_t k = k_lo; k < cnt; ++k) {
            double x = WS.sx_scan[real_s + k];
            double xg = x - L;
            int32_t slot = l_dst + l;
            WS.sx_scan[slot] = xg;
            WS.fx32[slot] = (float)xg;
            WS.fy32[slot] = WS.fy32[real_s + k];
            WS.fz32[slot] = WS.fz32[real_s + k];
            ParticleExact *ex = &WS.exact[slot];
            ex->x = xg;
            ex->y = WS.exact[real_s + k].y;
            ex->z = WS.exact[real_s + k].z;
            ex->mass = WS.exact[real_s + k].mass;
            ex->charge = WS.exact[real_s + k].charge;
            ex->kind = WS.exact[real_s + k].kind;
            ex->compact_id = WS.exact[real_s + k].compact_id;
            ex->_pad = 0;
            l++;
        }
    }
}

/* 计算一个 WorkChunk 的核心力与能量（供 compute phase 调用） */
static inline void execute_chunk(const WorkChunk *wc, ThreadScratch *ts) {
    const int32_t pencil_id = wc->pencil_id;
    const PencilInfo *A = &WS.pencils[pencil_id];
    const int32_t i_start = wc->i_start;
    const int32_t i_end = wc->i_end;
    const int32_t chunk_len = i_end - i_start;
    if (chunk_len <= 0) return;

    const double *sx_scan = WS.sx_scan;
    const float *fx32 = WS.fx32;
    const float *fy32 = WS.fy32;
    const float *fz32 = WS.fz32;
    const ParticleExact *exact = WS.exact;
    Force3D *f_local = ts->f_local;

    const double L = WS.L;
    const double rc = WS.rc;
    const double rc2 = WS.rc2;
    const double inv_rc2 = 1.0 / rc2;
    const double four_inv_rc2 = 4.0 * inv_rc2;
    const double eps2 = WS.params.eps2;
    const double k_rep = WS.params.k_rep;
    const double k_att = WS.params.k_att;
    const double rc_safe = rc + 4e-6 * L;
    const float rc2_f32_hi = (float)(rc_safe * rc_safe * (1.0 + 1e-5));
    const double rc_pad = rc * (1.0 + 1e-12);

    double acc_fx[32], acc_fy[32], acc_fz[32];
    for (int32_t idx = 0; idx < chunk_len; ++idx) {
        acc_fx[idx] = 0.0; acc_fy[idx] = 0.0; acc_fz[idx] = 0.0;
    }
    double local_e = 0.0;

    /* chunk YZ 包围盒 */
    double c_ymin = 1e300, c_ymax = -1e300, c_zmin = 1e300, c_zmax = -1e300;
    for (int32_t idx = 0; idx < chunk_len; ++idx) {
        const ParticleExact *ei = &exact[i_start + idx];
        if (ei->y < c_ymin) c_ymin = ei->y;
        if (ei->y > c_ymax) c_ymax = ei->y;
        if (ei->z < c_zmin) c_zmin = ei->z;
        if (ei->z > c_zmax) c_zmax = ei->z;
    }

    ts->touched_pencil[pencil_id] = 1;

    /* 5.1 同铅笔 (A, A) */
    {
        int32_t j_hi = i_start + 1;
        for (int32_t idx = 0; idx < chunk_len; ++idx) {
            int32_t i = i_start + idx;
            if (j_hi < i + 1) j_hi = i + 1;
            double xi = sx_scan[i];
            double xlimit = xi + rc_pad;
            while (j_hi < A->end && sx_scan[j_hi] < xlimit) j_hi++;
            if (i + 1 < j_hi) {
                const ParticleExact *ei = &exact[i];
                double krm_i = k_rep * ei->mass;
                double kaq_i = k_att * ei->charge;
                process_window(i + 1, j_hi, xi, ei->y, ei->z, krm_i, kaq_i, ei->kind,
                               fx32, fy32, fz32, exact, f_local,
                               &local_e, &acc_fx[idx], &acc_fy[idx], &acc_fz[idx],
                               rc2_f32_hi, rc2, inv_rc2, four_inv_rc2, eps2);
            }
            /* K=0 (M=1) 退化：唯一铅笔，需覆盖左侧 ghost 以处理跨 x 周期边界的对 */
            if (WS.shape.K == 0 && A->base < A->real_start) {
                int32_t l_lo = lower_bound_sx(sx_scan, A->base, A->real_start, xi - rc_pad);
                if (l_lo < A->real_start) {
                    const ParticleExact *ei = &exact[i];
                    double krm_i = k_rep * ei->mass;
                    double kaq_i = k_att * ei->charge;
                    process_window(l_lo, A->real_start, xi, ei->y, ei->z, krm_i, kaq_i, ei->kind,
                                   fx32, fy32, fz32, exact, f_local,
                                   &local_e, &acc_fx[idx], &acc_fy[idx], &acc_fz[idx],
                                   rc2_f32_hi, rc2, inv_rc2, four_inv_rc2, eps2);
                }
            }
        }
    }

    /* 5.2 半壳邻居铅笔 (A, B) */
    for (int nb = 0; nb < WS.num_nbrs; ++nb) {
        const NbrOffset *nbr = &WS.nbrs[nb];
        int32_t ny_raw = A->cy + nbr->dy_off;
        int32_t nz_raw = A->cz + nbr->dz_off;
        int32_t ny = ny_raw, nz = nz_raw;
        double off_y = 0.0, off_z = 0.0;
        if (ny_raw >= WS.shape.M) { ny = ny_raw - WS.shape.M; off_y = +L; }
        else if (ny_raw < 0) { ny = ny_raw + WS.shape.M; off_y = -L; }
        if (nz_raw >= WS.shape.M) { nz = nz_raw - WS.shape.M; off_z = +L; }
        else if (nz_raw < 0) { nz = nz_raw + WS.shape.M; off_z = -L; }
        int32_t B_id = nz * WS.shape.M + ny;
        const PencilInfo *B = &WS.pencils[B_id];
        if (B->count == 0) continue;

        double rx_max = nbr->rx_max;

        /* Chunk 级 AABB 剔除 */
        double cy0 = c_ymin - off_y, cy1 = c_ymax - off_y;
        double cz0 = c_zmin - off_z, cz1 = c_zmax - off_z;
        double dyg = (cy1 < B->ymin) ? (B->ymin - cy1) : ((cy0 > B->ymax) ? (cy0 - B->ymax) : 0.0);
        double dzg = (cz1 < B->zmin) ? (B->zmin - cz1) : ((cz0 > B->zmax) ? (cz0 - B->zmax) : 0.0);
        if (dyg * dyg + dzg * dzg >= rc2 * (1.0 + 1e-12)) continue;

        /* 二分定位 j_lo */
        int32_t j_lo = lower_bound_sx(sx_scan, B->base, B->end, sx_scan[i_start] - rx_max);
        if (j_lo >= B->end || sx_scan[j_lo] >= sx_scan[i_end - 1] + rx_max) continue;

        ts->touched_pencil[B_id] = 1;
        int32_t j_hi = j_lo;

        for (int32_t idx = 0; idx < chunk_len; ++idx) {
            int32_t i = i_start + idx;
            const ParticleExact *ei = &exact[i];
            double xi = ei->x;
            double yi_adj = ei->y - off_y;
            double zi_adj = ei->z - off_z;

            double dy_g = (yi_adj < B->ymin) ? (B->ymin - yi_adj) : ((yi_adj > B->ymax) ? (yi_adj - B->ymax) : 0.0);
            double dz_g = (zi_adj < B->zmin) ? (B->zmin - zi_adj) : ((zi_adj > B->zmax) ? (zi_adj - B->zmax) : 0.0);
            double rem2 = rc2 - (dy_g * dy_g + dz_g * dz_g);
            if (rem2 <= -1e-12 * rc2) continue;
            double rx_i = sqrt(rem2 > 0.0 ? rem2 : 0.0) + 1e-9 * rc;

            double lo_target = xi - rx_max;
            while (j_lo < B->end && sx_scan[j_lo] < lo_target) j_lo++;
            if (j_hi < j_lo) j_hi = j_lo;
            double hi_target = xi + rx_max;
            while (j_hi < B->end && sx_scan[j_hi] < hi_target) j_hi++;
            if (j_lo >= j_hi) continue;

            int32_t j_start, j_stop;
            if (j_hi - j_lo <= 16) {
                j_start = j_lo;
                j_stop = j_hi;
            } else {
                j_start = lower_bound_sx(sx_scan, j_lo, j_hi, xi - rx_i);
                j_stop = lower_bound_sx(sx_scan, j_lo, j_hi, xi + rx_i);
            }
            if (j_start >= j_stop) continue;

            double krm_i = k_rep * ei->mass;
            double kaq_i = k_att * ei->charge;
            process_window(j_start, j_stop, xi, yi_adj, zi_adj, krm_i, kaq_i, ei->kind,
                           fx32, fy32, fz32, exact, f_local,
                           &local_e, &acc_fx[idx], &acc_fy[idx], &acc_fz[idx],
                           rc2_f32_hi, rc2, inv_rc2, four_inv_rc2, eps2);
        }
    }

    /* 一次性写回 i 的累加结果 */
    int32_t base_c = A->compact_start + (i_start - A->real_start);
    for (int32_t idx = 0; idx < chunk_len; ++idx) {
        f_local[base_c + idx].fx += acc_fx[idx];
        f_local[base_c + idx].fy += acc_fy[idx];
        f_local[base_c + idx].fz += acc_fz[idx];
    }
    ts->local_energy += local_e;
}

static void phase_compute(int32_t tid) {
    ThreadScratch *ts = &WS.scratch[tid];
    ts->local_energy = 0.0;
    for (;;) {
        int32_t idx = atomic_fetch_add_explicit(&WS.next_item, 1, memory_order_relaxed);
        if (idx >= WS.num_chunks) break;
        execute_chunk(&WS.chunks[idx], ts);
    }
}

static void phase_reduce(int32_t tid) {
    (void)tid;
    for (;;) {
        int32_t idx = atomic_fetch_add_explicit(&WS.next_item, 1, memory_order_relaxed);
        if (idx >= WS.num_nonempty) break;
        int32_t p = WS.nonempty[idx];
        PencilInfo *pi = &WS.pencils[p];
        int32_t act[MAX_THREADS];
        int32_t n_act = 0;
        for (int32_t t = 0; t < WS.num_threads; ++t) {
            if (WS.scratch[t].touched_pencil[p]) {
                WS.scratch[t].touched_pencil[p] = 0;
                act[n_act++] = t;
            }
        }
        int32_t cs = pi->compact_start;
        int32_t cnt = pi->count;
        for (int32_t c = cs; c < cs + cnt; ++c) {
            double fx = 0.0, fy = 0.0, fz = 0.0;
            for (int32_t a = 0; a < n_act; ++a) {
                int32_t t = act[a];
                fx += WS.scratch[t].f_local[c].fx;
                fy += WS.scratch[t].f_local[c].fy;
                fz += WS.scratch[t].f_local[c].fz;
                WS.scratch[t].f_local[c].fx = 0.0;
                WS.scratch[t].f_local[c].fy = 0.0;
                WS.scratch[t].f_local[c].fz = 0.0;
            }
            int32_t oid = WS.orig_of_compact[c];
            Force3D *out = WS.out_forces_ptr;
            out[oid].fx = fx;
            out[oid].fy = fy;
            out[oid].fz = fz;
        }
    }
}

/* =========================================================================
 * 10. 任务派发
 * ========================================================================= */

static void execute_phase(int32_t tid) {
    switch (WS.current_phase) {
        case PHASE_SORT_PACK: phase_sort_pack(tid); break;
        case PHASE_COMPUTE: phase_compute(tid); break;
        case PHASE_REDUCE: phase_reduce(tid); break;
        default: break;
    }
}

static void pool_run_phase(int phase) {
    WS.current_phase = phase;
    atomic_store_explicit(&WS.next_item, 0, memory_order_relaxed);
    if (!WS.use_threads || WS.num_threads <= 1) {
        execute_phase(0);
        return;
    }
    atomic_store_explicit(&WS.active_workers, WS.num_threads - 1, memory_order_release);
    atomic_fetch_add_explicit(&WS.job_gen, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&WS.sleeping_workers, memory_order_seq_cst) > 0) {
        pthread_mutex_lock(&WS.mtx);
        pthread_cond_broadcast(&WS.cv_start);
        pthread_mutex_unlock(&WS.mtx);
    }
    execute_phase(0);
    while (atomic_load_explicit(&WS.active_workers, memory_order_acquire) > 0) {
        __asm__ volatile("yield" ::: "memory");
    }
}

/* =========================================================================
 * 11. 主入口
 * ========================================================================= */

double compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL) {
        return 0.0;
    }

    if (n <= 256) {
        return compute_direct(n, particles, params, out_forces);
    }

    if (!WS.initialized) {
        pool_init();
        if (!WS.initialized) {
            /* 退化：初始化失败走直接路径 */
            return compute_direct(n, particles, params, out_forces);
        }
    }

    const double L = params->box_len;
    const double inv_L = 1.0 / L;
    const double rc = params->cutoff;
    const double rc2 = rc * rc;
    double rc_ghost = rc * (1.0 + 1e-9);
    if (rc_ghost >= 0.5 * L) rc_ghost = rc;

    /* Step 1：归一化、计数 */
    GridShape sh;
    build_grid_shape(n, L, rc, &sh);
    const int32_t M = sh.M;
    const int32_t num_pencils = M * M;
    const double h = L / (double)M;
    const double inv_h = 1.0 / h;

    /* 先确保主数组容量：total 精确值在计数后才知，先保证至少 n 槽 */
    ensure_workspace(n, n, num_pencils, 0);

    WS.n = n;
    WS.particles = particles;
    WS.params = *params;
    WS.shape = sh;
    WS.rc_ghost = rc_ghost;
    WS.inv_h = inv_h;
    WS.L = L;
    WS.rc = rc;
    WS.rc2 = rc2;
    WS.out_forces_ptr = out_forces;

    /* 清零 pencils 元数据 */
    for (int32_t p = 0; p < num_pencils; ++p) {
        PencilInfo *pi = &WS.pencils[p];
        pi->count = 0;
        pi->left_cnt = 0;
        pi->right_cnt = 0;
        pi->cy = p % M;
        pi->cz = p / M;
        pi->ymin = 1e300; pi->ymax = -1e300;
        pi->zmin = 1e300; pi->zmax = -1e300;
    }

    const double L_g = L - rc_ghost;
    for (int32_t i = 0; i < n; ++i) {
        const Particle *pp = &particles[i];
        double x = norm_coord(pp->x, L, inv_L);
        double y = pp->y;
        double z = pp->z;
        WS.norm_x[i] = x;
        int32_t cy = clamp_i32((int32_t)(y * inv_h), 0, M - 1);
        int32_t cz = clamp_i32((int32_t)(z * inv_h), 0, M - 1);
        int32_t pid = cz * M + cy;
        WS.p_pencil[i] = pid;
        PencilInfo *pi = &WS.pencils[pid];
        pi->count++;
        if (x >= L_g) pi->left_cnt++;
        if (x <= rc_ghost) pi->right_cnt++;
    }

    /* 收集非空铅笔 + 前缀和 */
    int32_t cnt_nonempty = 0;
    int32_t slot_cursor = 0;
    int32_t comp_cursor = 0;
    for (int32_t p = 0; p < num_pencils; ++p) {
        PencilInfo *pi = &WS.pencils[p];
        if (pi->count == 0) {
            pi->base = pi->real_start = pi->real_end = pi->end = slot_cursor;
            pi->compact_start = comp_cursor;
            continue;
        }
        int32_t lc = pi->left_cnt;
        int32_t rc_ = pi->right_cnt;
        pi->base = slot_cursor;
        pi->real_start = slot_cursor + lc;
        pi->real_end = pi->real_start + pi->count;
        pi->end = pi->real_end + rc_;
        slot_cursor = pi->end;
        pi->compact_start = comp_cursor;
        comp_cursor += pi->count;
        WS.nonempty[cnt_nonempty++] = p;
    }
    WS.num_nonempty = cnt_nonempty;

    /* 精确扩容：slot_cursor 已是总槽数 */
    ensure_workspace(n, slot_cursor + 16, num_pencils, 0);

    /* Step 2：散射 TempP */
    for (int32_t p = 0; p < num_pencils; ++p) {
        WS.write_pos[p] = WS.pencils[p].compact_start;
    }
    for (int32_t i = 0; i < n; ++i) {
        int32_t p = WS.p_pencil[i];
        int32_t w = WS.write_pos[p]++;
        WS.temp_p[w].x = WS.norm_x[i];
        WS.temp_p[w].orig_idx = i;
    }

    /* 准备邻居表 */
    WS.num_nbrs = 0;
    for (int k = 0; k < sh.num_offs; ++k) {
        int dy_off = sh.dy_off[k];
        int dz_off = sh.dz_off[k];
        int ay = (dy_off < 0 ? -dy_off : dy_off) > 1 ? (abs(dy_off) - 1) : 0;
        int az = (dz_off < 0 ? -dz_off : dz_off) > 1 ? (abs(dz_off) - 1) : 0;
        double min_yz2 = (ay * h) * (ay * h) + (az * h) * (az * h);
        if (min_yz2 >= rc2) continue;
        NbrOffset *nb = &WS.nbrs[WS.num_nbrs++];
        nb->dy_off = dy_off;
        nb->dz_off = dz_off;
        nb->off_y = 0.0;
        nb->off_z = 0.0;
        nb->rx_max = sqrt(rc2 - min_yz2) + 1e-9 * rc;
    }

    /* Step 3：排序打包 */
    pool_run_phase(PHASE_SORT_PACK);

    /* Step 4：构建 Heavy-First 工作块 */
    /* 需要先按 est_work 计数排序 */
    int32_t nchunks = 0;
    {
        /* 先估算最大块数：每铅笔 ceil(count/chunk_sz) */
        int32_t need = 0;
        for (int32_t idx = 0; idx < cnt_nonempty; ++idx) {
            int32_t p = WS.nonempty[idx];
            need += (WS.pencils[p].count + 15) / 16 + 1;
        }
        if (need > WS.cap_chunks) {
            ensure_workspace(n, slot_cursor + 16, num_pencils, need);
        }
    }

    WorkChunk *tmp_chunks = (WorkChunk *)malloc((size_t)WS.cap_chunks * sizeof(WorkChunk));
    /* 用固定栈式数组做计数排序 */
    uint32_t bucket_cnt[32];
    for (int b = 0; b < 32; ++b) bucket_cnt[b] = 0;

    /* 第一遍：生成原始 chunk 并统计桶 */
    /* 为了排序，先把 chunk 放进 WS.chunks（原始顺序），再计数排序到 tmp */
    {
        /* 重新申请，确保是 cap_chunks */
        for (int32_t idx = 0; idx < cnt_nonempty; ++idx) {
            int32_t p = WS.nonempty[idx];
            PencilInfo *pi = &WS.pencils[p];
            int32_t cnt = pi->count;
            /* 计算 nbr_sum */
            int32_t nbr_sum = cnt;
            for (int nb = 0; nb < WS.num_nbrs; ++nb) {
                int32_t ny_raw = pi->cy + WS.nbrs[nb].dy_off;
                int32_t nz_raw = pi->cz + WS.nbrs[nb].dz_off;
                int32_t ny = ny_raw >= M ? ny_raw - M : (ny_raw < 0 ? ny_raw + M : ny_raw);
                int32_t nz = nz_raw >= M ? nz_raw - M : (nz_raw < 0 ? nz_raw + M : nz_raw);
                int32_t B_id = nz * M + ny;
                nbr_sum += WS.pencils[B_id].count;
            }
            int32_t chunk_sz = (cnt >= 256 || nbr_sum >= 1024) ? 16 : 32;
            for (int32_t s = pi->real_start; s < pi->real_end; s += chunk_sz) {
                int32_t e = s + chunk_sz;
                if (e > pi->real_end) e = pi->real_end;
                WorkChunk *wc = &WS.chunks[nchunks];
                wc->pencil_id = p;
                wc->i_start = s;
                wc->i_end = e;
                uint32_t ew = (uint32_t)(e - s) * (uint32_t)nbr_sum;
                wc->est_work = ew;
                int b = ew ? (31 - __builtin_clz(ew)) : 0;
                bucket_cnt[b]++;
                nchunks++;
            }
        }
    }
    /* 按桶降序输出：先计算每个桶的起始偏移（降序排列） */
    {
        int32_t offset[32];
        int32_t acc = 0;
        for (int b = 31; b >= 0; --b) {
            offset[b] = acc;
            acc += (int32_t)bucket_cnt[b];
        }
        int32_t cur[32];
        for (int b = 0; b < 32; ++b) cur[b] = offset[b];
        for (int32_t c = 0; c < nchunks; ++c) {
            uint32_t ew = WS.chunks[c].est_work;
            int b = ew ? (31 - __builtin_clz(ew)) : 0;
            tmp_chunks[cur[b]++] = WS.chunks[c];
        }
        memcpy(WS.chunks, tmp_chunks, (size_t)nchunks * sizeof(WorkChunk));
    }
    free(tmp_chunks);
    WS.num_chunks = nchunks;

    /* Step 5：计算 */
    pool_run_phase(PHASE_COMPUTE);

    /* Step 6：归约 + 清零 */
    pool_run_phase(PHASE_REDUCE);

    double total_energy = 0.0;
    for (int t = 0; t < WS.num_threads; ++t) {
        total_energy += WS.scratch[t].local_energy;
    }
    return total_energy;
}
