#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "contract.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ===================================================================== */
/* 常量与基础数据结构                                                     */
/* ===================================================================== */

#define MAX_THREADS 16
#define MAX_GRID_DIM 32
#define MAX_CELLS (MAX_GRID_DIM * MAX_GRID_DIM * MAX_GRID_DIM)
#define BLOCK_SHIFT 6
#define BLOCK_SIZE (1 << BLOCK_SHIFT)

#define MAX_TREE_DEPTH 6
#define LEAF_MAX_PARTICLES 48
#define LEAF_MERGE_FRAC 0.22

#define SPIN_LIMIT 300000
#define WORK_LOAD_TARGET 6144

/* 13 个正向半空间偏移向量：字典序 (ox, oy, oz) > (0, 0, 0) */
static const int32_t HALF_SHELL[13][3] = {
    { 1, -1, -1}, { 1, -1,  0}, { 1, -1,  1},
    { 1,  0, -1}, { 1,  0,  0}, { 1,  0,  1},
    { 1,  1, -1}, { 1,  1,  0}, { 1,  1,  1},
    { 0,  1, -1}, { 0,  1,  0}, { 0,  1,  1},
    { 0,  0,  1}
};

/* 8 个 octant 枚举（不再使用，保留以维持结构清晰） */

typedef struct {
    int32_t start, end;
    int32_t nb_owner_tid, nb_start, nb_end;
    int32_t self_all_inside;
    double min_x, max_x;
    double min_y, max_y;
    double min_z, max_z;
} Tile;

typedef struct {
    int32_t j_start, j_end;
    int32_t all_inside;
    double shift_x, shift_y, shift_z;
    double s_min_x, s_max_x;
    double s_min_y, s_max_y;
    double s_min_z, s_max_z;
} NeighborTile;

typedef struct {
    int32_t tile_id;
    int32_t tile_end;   /* 覆盖 tiles[tile_id .. tile_end) 的完整区间 */
    int32_t i_begin, i_end;
} WorkItem;

typedef struct {
    double *fx, *fy, *fz;
    uint8_t *dirty;
    int32_t cap_padded_n;
    int32_t tid;
    double energy;

    /* Stage E 线程私有 Grow-Only 邻接池 / 工作项池 */
    NeighborTile *nb_pool;
    int32_t cap_nb;
    int32_t num_nb;
    WorkItem *local_work;
    int32_t cap_work;
    int32_t num_local_work;
    int32_t num_tiles_local;
} ThreadWorkspace;

typedef struct {
    /* 线程池 */
    int32_t num_threads;
    pthread_t threads[MAX_THREADS];
    int32_t worker_tid[MAX_THREADS];

    pthread_mutex_t pool_mtx;
    pthread_cond_t cond_start;
    int32_t sleeping_count;

    _Atomic uint32_t active_gen;
    int32_t active_threads;
    _Atomic int32_t finished_workers;

    /* 调度与同步 */
    _Atomic int32_t next_work_idx;
    _Atomic int32_t next_cell_idx;
    _Atomic int32_t next_nb_cell_idx;
    _Atomic int32_t barrier_count;
    _Atomic uint32_t barrier_gen;

    /* 每次任务参数（只读快照） */
    int32_t cur_n;
    int32_t cur_G;
    int32_t cur_num_cells;
    int32_t cur_num_work;
    double cur_L, cur_cutoff, cur_cutoff2, cur_inv_rc2, cur_four_inv_rc2, cur_eps2;
    double cur_k_rep, cur_k_att;

    /* 重排 SoA 缓冲 */
    double *px, *py, *pz;
    double *pmass, *pcharge;
    int64_t *pkind;
    int32_t *orig_idx;
    int32_t cap_n;

    /* Stage A 输入缓存 */
    double *in_x, *in_y, *in_z;
    int32_t *in_cid;
    int32_t cap_in;

    int32_t cap_cells;
    int32_t *cell_count;
    int32_t *cell_start;
    int32_t *cell_tile_start;
    int32_t *cell_tile_end;
    int32_t *non_empty_cells;
    double *cell_min_x, *cell_max_x, *cell_min_y, *cell_max_y, *cell_min_z, *cell_max_z;
    int32_t *local_counts;   /* [MAX_THREADS * MAX_CELLS] */
    int32_t *local_offsets;  /* [MAX_THREADS * MAX_CELLS] */

    /* Stage B 分片前缀元数据 */
    int32_t seg_count[MAX_THREADS];
    int32_t seg_nonempty[MAX_THREADS];
    int32_t seg_prefix[MAX_THREADS];
    int32_t seg_nonempty_prefix[MAX_THREADS];

    Tile *tiles;
    int32_t cap_tiles;
    int32_t num_tiles;
    int32_t num_non_empty;

    WorkItem *work_items;
    int32_t cap_work;

    /* 每线程力缓冲 */
    ThreadWorkspace workers[MAX_THREADS];
    int32_t cap_padded_n;

    Force3D *cur_out_forces;
    const Particle *cur_particles;
} GlobalContext;

static GlobalContext g_ctx;
static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_api_mtx = PTHREAD_MUTEX_INITIALIZER;

static void *xrealloc(void *p, size_t sz) {
    void *q = realloc(p, sz ? sz : 1);
    if (!q) {
        fprintf(stderr, "out of memory\n");
        abort();
    }
    return q;
}

static inline void cpu_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

/* ===================================================================== */
/* 快速路径：Direct All-Pairs（小规模 / 超大截断半径）                     */
/* ===================================================================== */

static double direct_all_pairs(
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
    if (n == 1) return 0.0;

    const double L = params->box_len;
    const double half_L = 0.5 * L;
    const double cutoff = params->cutoff;
    const double cutoff2 = cutoff * cutoff;
    const double inv_rc2 = 1.0 / cutoff2;
    const double four_inv_rc2 = 4.0 * inv_rc2;
    const double eps2 = params->eps2;
    const double k_rep = params->k_rep;
    const double k_att = params->k_att;

    double total_energy = 0.0;

    for (int32_t i = 0; i < n; ++i) {
        const double xi = particles[i].x;
        const double yi = particles[i].y;
        const double zi = particles[i].z;
        const double kmassi = k_rep * particles[i].mass;
        const double kchargei = k_att * particles[i].charge;
        const int32_t kindi = particles[i].kind;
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
            if (r2 < cutoff2) {
                double u = r2 * inv_rc2;
                double s = 1.0 - u;
                double s2 = s * s;
                double inv_d2 = 1.0 / (r2 + eps2);
                double inv_d4 = inv_d2 * inv_d2;
                double c_pair = (kindi == particles[j].kind) ? 1.0 : -0.5;
                double A = kmassi * particles[j].mass;
                double B = (kchargei * particles[j].charge) * c_pair;

                double A_d2 = A * inv_d2;
                double AmB = A_d2 - B;
                double term1 = AmB * inv_d2;
                double term2 = (A_d2 + AmB) * inv_d4;

                total_energy += s2 * term1;

                double f_over_r = (four_inv_rc2 * s) * term1
                                + (s2 + s2) * term2;
                double dfx = f_over_r * dx;
                double dfy = f_over_r * dy;
                double dfz = f_over_r * dz;

                fix += dfx;
                fiy += dfy;
                fiz += dfz;
                out_forces[j].fx -= dfx;
                out_forces[j].fy -= dfy;
                out_forces[j].fz -= dfz;
            }
        }
        out_forces[i].fx += fix;
        out_forces[i].fy += fiy;
        out_forces[i].fz += fiz;
    }
    return total_energy;
}

/* ===================================================================== */
/* 64 粒子分块懒清零                                                      */
/* ===================================================================== */

static inline void touch_range(ThreadWorkspace *w, int32_t start, int32_t end) {
    if (end <= start) return;
    int32_t b0 = start >> BLOCK_SHIFT;
    int32_t b1 = (end - 1) >> BLOCK_SHIFT;
    for (int32_t b = b0; b <= b1; ++b) {
        if (!w->dirty[b]) {
            w->dirty[b] = 1;
            size_t off = (size_t)b << BLOCK_SHIFT;
            memset(w->fx + off, 0, (size_t)BLOCK_SIZE * sizeof(double));
            memset(w->fy + off, 0, (size_t)BLOCK_SIZE * sizeof(double));
            memset(w->fz + off, 0, (size_t)BLOCK_SIZE * sizeof(double));
        }
    }
}

/* ===================================================================== */
/* 内层计算内核：NEON 4-wide (2x2) + Montgomery 合并除法                   */
/* ===================================================================== */

typedef struct {
    double kmassi, kchargei;
    int64_t kindi;
} ParticleScalars;

static inline ParticleScalars make_scalars(const GlobalContext *ctx, int32_t i) {
    ParticleScalars ps;
    ps.kmassi = ctx->cur_k_rep * ctx->pmass[i];
    ps.kchargei = ctx->cur_k_att * ctx->pcharge[i];
    ps.kindi = ctx->pkind[i];
    return ps;
}

#if defined(__aarch64__)

/* ---------- 1x2 通用掩码内核（单 i 粒子） ---------- */
static inline __attribute__((always_inline)) double inner_kernel_1x2(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    double xi_s, double yi_s, double zi_s,
    ParticleScalars ps,
    int32_t j_begin, int32_t j_end,
    double *acc_fx, double *acc_fy, double *acc_fz
) {
    const double *px = ctx->px;
    const double *py = ctx->py;
    const double *pz = ctx->pz;
    const double *pmass = ctx->pmass;
    const double *pcharge = ctx->pcharge;
    const int64_t *pkind = ctx->pkind;
    double *w_fx = w->fx;
    double *w_fy = w->fy;
    double *w_fz = w->fz;

    const double cutoff2 = ctx->cur_cutoff2;
    const double inv_rc2 = ctx->cur_inv_rc2;
    const double four_inv_rc2 = ctx->cur_four_inv_rc2;
    const double eps2 = ctx->cur_eps2;

    const float64x2_t vxi = vdupq_n_f64(xi_s);
    const float64x2_t vyi = vdupq_n_f64(yi_s);
    const float64x2_t vzi = vdupq_n_f64(zi_s);
    const float64x2_t vkmassi = vdupq_n_f64(ps.kmassi);
    const float64x2_t vkchargei = vdupq_n_f64(ps.kchargei);
    const int64x2_t vkindi = vdupq_n_s64(ps.kindi);

    float64x2_t vfix = vdupq_n_f64(0.0);
    float64x2_t vfiy = vdupq_n_f64(0.0);
    float64x2_t vfiz = vdupq_n_f64(0.0);
    float64x2_t vepot = vdupq_n_f64(0.0);

    const float64x2_t vone = vdupq_n_f64(1.0);
    const float64x2_t vzero = vdupq_n_f64(0.0);
    const float64x2_t vneg_half = vdupq_n_f64(-0.5);
    const float64x2_t vrc2 = vdupq_n_f64(cutoff2);
    const float64x2_t vinv_rc2 = vdupq_n_f64(inv_rc2);
    const float64x2_t vfour_inv_rc2 = vdupq_n_f64(four_inv_rc2);
    const float64x2_t veps2 = vdupq_n_f64(eps2);

    int32_t j = j_begin;
    for (; j + 1 < j_end; j += 2) {
        const float64x2_t vdx = vsubq_f64(vxi, vld1q_f64(px + j));
        const float64x2_t vdy = vsubq_f64(vyi, vld1q_f64(py + j));
        const float64x2_t vdz = vsubq_f64(vzi, vld1q_f64(pz + j));

        float64x2_t vr2 = vmulq_f64(vdx, vdx);
        vr2 = vfmaq_f64(vr2, vdy, vdy);
        vr2 = vfmaq_f64(vr2, vdz, vdz);

        const uint64x2_t vmask = vcltq_f64(vr2, vrc2);
        if (vget_lane_u64(vreinterpret_u64_u32(vmovn_u64(vmask)), 0) == 0ULL) {
            continue;
        }

        const float64x2_t vu = vmulq_f64(vr2, vinv_rc2);
        const float64x2_t vs = vsubq_f64(vone, vu);
        const float64x2_t vs2 = vmulq_f64(vs, vs);
        const float64x2_t vinv_d2 = vdivq_f64(vone, vaddq_f64(vr2, veps2));
        const float64x2_t vinv_d4 = vmulq_f64(vinv_d2, vinv_d2);

        const float64x2_t vc_pair =
            vbslq_f64(vceqq_s64(vkindi, vld1q_s64(pkind + j)), vone, vneg_half);

        const float64x2_t vA = vmulq_f64(vkmassi, vld1q_f64(pmass + j));
        const float64x2_t vB = vmulq_f64(vmulq_f64(vkchargei, vld1q_f64(pcharge + j)), vc_pair);

        const float64x2_t vA_d2 = vmulq_f64(vA, vinv_d2);
        const float64x2_t vAmB = vsubq_f64(vA_d2, vB);
        const float64x2_t vterm1 = vmulq_f64(vAmB, vinv_d2);
        const float64x2_t vterm2 = vmulq_f64(vaddq_f64(vA_d2, vAmB), vinv_d4);

        float64x2_t vphi = vmulq_f64(vs2, vterm1);
        float64x2_t vf_over_r = vmulq_f64(vmulq_f64(vfour_inv_rc2, vs), vterm1);
        vf_over_r = vfmaq_f64(vf_over_r, vaddq_f64(vs2, vs2), vterm2);

        vphi = vbslq_f64(vmask, vphi, vzero);
        vf_over_r = vbslq_f64(vmask, vf_over_r, vzero);

        vepot = vaddq_f64(vepot, vphi);

        const float64x2_t vdfx = vmulq_f64(vf_over_r, vdx);
        const float64x2_t vdfy = vmulq_f64(vf_over_r, vdy);
        const float64x2_t vdfz = vmulq_f64(vf_over_r, vdz);

        vfix = vaddq_f64(vfix, vdfx);
        vfiy = vaddq_f64(vfiy, vdfy);
        vfiz = vaddq_f64(vfiz, vdfz);

        vst1q_f64(w_fx + j, vsubq_f64(vld1q_f64(w_fx + j), vdfx));
        vst1q_f64(w_fy + j, vsubq_f64(vld1q_f64(w_fy + j), vdfy));
        vst1q_f64(w_fz + j, vsubq_f64(vld1q_f64(w_fz + j), vdfz));
    }

    double phi_acc = vaddvq_f64(vepot);
    double fix = vaddvq_f64(vfix);
    double fiy = vaddvq_f64(vfiy);
    double fiz = vaddvq_f64(vfiz);

    for (; j < j_end; ++j) {
        const double dx = xi_s - px[j];
        const double dy = yi_s - py[j];
        const double dz = zi_s - pz[j];
        const double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 >= cutoff2) continue;

        const double u = r2 * inv_rc2;
        const double s = 1.0 - u;
        const double s2 = s * s;
        const double inv_d2 = 1.0 / (r2 + eps2);
        const double inv_d4 = inv_d2 * inv_d2;
        const double c_pair = (ps.kindi == pkind[j]) ? 1.0 : -0.5;
        const double A = ps.kmassi * pmass[j];
        const double B = (ps.kchargei * pcharge[j]) * c_pair;
        const double A_d2 = A * inv_d2;
        const double AmB = A_d2 - B;
        const double term1 = AmB * inv_d2;
        const double term2 = (A_d2 + AmB) * inv_d4;

        phi_acc += s2 * term1;
        const double f_over_r = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
        const double dfx = f_over_r * dx;
        const double dfy = f_over_r * dy;
        const double dfz = f_over_r * dz;

        fix += dfx;
        fiy += dfy;
        fiz += dfz;
        w_fx[j] -= dfx;
        w_fy[j] -= dfy;
        w_fz[j] -= dfz;
    }

    *acc_fx = fix;
    *acc_fy = fiy;
    *acc_fz = fiz;
    return phi_acc;
}

/* ---------- 1x2 全命中免分支内核（单 i 粒子） ---------- */
static inline __attribute__((always_inline)) double inner_kernel_1x2_all_inside(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    double xi_s, double yi_s, double zi_s,
    ParticleScalars ps,
    int32_t j_begin, int32_t j_end,
    double *acc_fx, double *acc_fy, double *acc_fz
) {
    const double *px = ctx->px;
    const double *py = ctx->py;
    const double *pz = ctx->pz;
    const double *pmass = ctx->pmass;
    const double *pcharge = ctx->pcharge;
    const int64_t *pkind = ctx->pkind;
    double *w_fx = w->fx;
    double *w_fy = w->fy;
    double *w_fz = w->fz;

    const double inv_rc2 = ctx->cur_inv_rc2;
    const double four_inv_rc2 = ctx->cur_four_inv_rc2;
    const double eps2 = ctx->cur_eps2;

    const float64x2_t vxi = vdupq_n_f64(xi_s);
    const float64x2_t vyi = vdupq_n_f64(yi_s);
    const float64x2_t vzi = vdupq_n_f64(zi_s);
    const float64x2_t vkmassi = vdupq_n_f64(ps.kmassi);
    const float64x2_t vkchargei = vdupq_n_f64(ps.kchargei);
    const int64x2_t vkindi = vdupq_n_s64(ps.kindi);

    float64x2_t vfix = vdupq_n_f64(0.0);
    float64x2_t vfiy = vdupq_n_f64(0.0);
    float64x2_t vfiz = vdupq_n_f64(0.0);
    float64x2_t vepot = vdupq_n_f64(0.0);

    const float64x2_t vone = vdupq_n_f64(1.0);
    const float64x2_t vneg_half = vdupq_n_f64(-0.5);
    const float64x2_t vinv_rc2 = vdupq_n_f64(inv_rc2);
    const float64x2_t vfour_inv_rc2 = vdupq_n_f64(four_inv_rc2);
    const float64x2_t veps2 = vdupq_n_f64(eps2);

    int32_t j = j_begin;
    for (; j + 1 < j_end; j += 2) {
        const float64x2_t vdx = vsubq_f64(vxi, vld1q_f64(px + j));
        const float64x2_t vdy = vsubq_f64(vyi, vld1q_f64(py + j));
        const float64x2_t vdz = vsubq_f64(vzi, vld1q_f64(pz + j));

        float64x2_t vr2 = vmulq_f64(vdx, vdx);
        vr2 = vfmaq_f64(vr2, vdy, vdy);
        vr2 = vfmaq_f64(vr2, vdz, vdz);

        const float64x2_t vs = vsubq_f64(vone, vmulq_f64(vr2, vinv_rc2));
        const float64x2_t vs2 = vmulq_f64(vs, vs);
        const float64x2_t vinv_d2 = vdivq_f64(vone, vaddq_f64(vr2, veps2));
        const float64x2_t vinv_d4 = vmulq_f64(vinv_d2, vinv_d2);

        const float64x2_t vc_pair =
            vbslq_f64(vceqq_s64(vkindi, vld1q_s64(pkind + j)), vone, vneg_half);

        const float64x2_t vA = vmulq_f64(vkmassi, vld1q_f64(pmass + j));
        const float64x2_t vB = vmulq_f64(vmulq_f64(vkchargei, vld1q_f64(pcharge + j)), vc_pair);

        const float64x2_t vA_d2 = vmulq_f64(vA, vinv_d2);
        const float64x2_t vAmB = vsubq_f64(vA_d2, vB);
        const float64x2_t vterm1 = vmulq_f64(vAmB, vinv_d2);
        const float64x2_t vterm2 = vmulq_f64(vaddq_f64(vA_d2, vAmB), vinv_d4);

        vepot = vfmaq_f64(vepot, vs2, vterm1);

        float64x2_t vf_over_r = vmulq_f64(vmulq_f64(vfour_inv_rc2, vs), vterm1);
        vf_over_r = vfmaq_f64(vf_over_r, vaddq_f64(vs2, vs2), vterm2);

        const float64x2_t vdfx = vmulq_f64(vf_over_r, vdx);
        const float64x2_t vdfy = vmulq_f64(vf_over_r, vdy);
        const float64x2_t vdfz = vmulq_f64(vf_over_r, vdz);

        vfix = vaddq_f64(vfix, vdfx);
        vfiy = vaddq_f64(vfiy, vdfy);
        vfiz = vaddq_f64(vfiz, vdfz);

        vst1q_f64(w_fx + j, vsubq_f64(vld1q_f64(w_fx + j), vdfx));
        vst1q_f64(w_fy + j, vsubq_f64(vld1q_f64(w_fy + j), vdfy));
        vst1q_f64(w_fz + j, vsubq_f64(vld1q_f64(w_fz + j), vdfz));
    }

    double phi_acc = vaddvq_f64(vepot);
    double fix = vaddvq_f64(vfix);
    double fiy = vaddvq_f64(vfiy);
    double fiz = vaddvq_f64(vfiz);

    for (; j < j_end; ++j) {
        const double dx = xi_s - px[j];
        const double dy = yi_s - py[j];
        const double dz = zi_s - pz[j];
        const double r2 = dx * dx + dy * dy + dz * dz;
        const double u = r2 * inv_rc2;
        const double s = 1.0 - u;
        const double s2 = s * s;
        const double inv_d2 = 1.0 / (r2 + eps2);
        const double inv_d4 = inv_d2 * inv_d2;
        const double c_pair = (ps.kindi == pkind[j]) ? 1.0 : -0.5;
        const double A = ps.kmassi * pmass[j];
        const double B = (ps.kchargei * pcharge[j]) * c_pair;
        const double A_d2 = A * inv_d2;
        const double AmB = A_d2 - B;
        const double term1 = AmB * inv_d2;
        const double term2 = (A_d2 + AmB) * inv_d4;

        phi_acc += s2 * term1;
        const double f_over_r = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
        const double dfx = f_over_r * dx;
        const double dfy = f_over_r * dy;
        const double dfz = f_over_r * dz;

        fix += dfx;
        fiy += dfy;
        fiz += dfz;
        w_fx[j] -= dfx;
        w_fy[j] -= dfy;
        w_fz[j] -= dfz;
    }

    *acc_fx = fix;
    *acc_fy = fiy;
    *acc_fz = fiz;
    return phi_acc;
}

/* ---------- 2x2 全命中免分支极速内核 ---------- */
static inline __attribute__((always_inline)) double inner_kernel_2x2_all_inside(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    double xi0, double yi0, double zi0, ParticleScalars ps0,
    double xi1, double yi1, double zi1, ParticleScalars ps1,
    int32_t j_begin, int32_t j_end,
    double *af0x, double *af0y, double *af0z,
    double *af1x, double *af1y, double *af1z
) {
    const double *px = ctx->px;
    const double *py = ctx->py;
    const double *pz = ctx->pz;
    const double *pmass = ctx->pmass;
    const double *pcharge = ctx->pcharge;
    const int64_t *pkind = ctx->pkind;
    double *w_fx = w->fx;
    double *w_fy = w->fy;
    double *w_fz = w->fz;

    const double inv_rc2 = ctx->cur_inv_rc2;
    const double four_inv_rc2 = ctx->cur_four_inv_rc2;
    const double eps2 = ctx->cur_eps2;

    const float64x2_t vx0 = vdupq_n_f64(xi0), vy0 = vdupq_n_f64(yi0), vz0 = vdupq_n_f64(zi0);
    const float64x2_t vx1 = vdupq_n_f64(xi1), vy1 = vdupq_n_f64(yi1), vz1 = vdupq_n_f64(zi1);
    const float64x2_t vkm0 = vdupq_n_f64(ps0.kmassi), vkc0 = vdupq_n_f64(ps0.kchargei);
    const float64x2_t vkm1 = vdupq_n_f64(ps1.kmassi), vkc1 = vdupq_n_f64(ps1.kchargei);
    const int64x2_t vkd0 = vdupq_n_s64(ps0.kindi), vkd1 = vdupq_n_s64(ps1.kindi);

    float64x2_t f0x = vdupq_n_f64(0.0), f0y = vdupq_n_f64(0.0), f0z = vdupq_n_f64(0.0);
    float64x2_t f1x = vdupq_n_f64(0.0), f1y = vdupq_n_f64(0.0), f1z = vdupq_n_f64(0.0);
    float64x2_t epot = vdupq_n_f64(0.0);

    const float64x2_t vone = vdupq_n_f64(1.0);
    const float64x2_t vneg_half = vdupq_n_f64(-0.5);
    const float64x2_t vinv_rc2 = vdupq_n_f64(inv_rc2);
    const float64x2_t vfour_inv_rc2 = vdupq_n_f64(four_inv_rc2);
    const float64x2_t veps2 = vdupq_n_f64(eps2);

    int32_t j = j_begin;
    for (; j + 1 < j_end; j += 2) {
        const float64x2_t vjx = vld1q_f64(px + j);
        const float64x2_t vjy = vld1q_f64(py + j);
        const float64x2_t vjz = vld1q_f64(pz + j);
        const float64x2_t vjm = vld1q_f64(pmass + j);
        const float64x2_t vjc = vld1q_f64(pcharge + j);
        const int64x2_t vjk = vld1q_s64(pkind + j);

        const float64x2_t dx0 = vsubq_f64(vx0, vjx);
        const float64x2_t dy0 = vsubq_f64(vy0, vjy);
        const float64x2_t dz0 = vsubq_f64(vz0, vjz);
        const float64x2_t dx1 = vsubq_f64(vx1, vjx);
        const float64x2_t dy1 = vsubq_f64(vy1, vjy);
        const float64x2_t dz1 = vsubq_f64(vz1, vjz);

        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0);
        r20 = vfmaq_f64(r20, dz0, dz0);

        float64x2_t r21 = vmulq_f64(dx1, dx1);
        r21 = vfmaq_f64(r21, dy1, dy1);
        r21 = vfmaq_f64(r21, dz1, dz1);

        /* Montgomery 双路合并除法：1 条 vdivq_f64 完成 4 对粒子 */
        const float64x2_t vd0 = vaddq_f64(r20, veps2);
        const float64x2_t vd1 = vaddq_f64(r21, veps2);
        const float64x2_t vinv_prod = vdivq_f64(vone, vmulq_f64(vd0, vd1));
        const float64x2_t inv0 = vmulq_f64(vinv_prod, vd1);
        const float64x2_t inv1 = vmulq_f64(vinv_prod, vd0);
        const float64x2_t invd4_0 = vmulq_f64(inv0, inv0);
        const float64x2_t invd4_1 = vmulq_f64(inv1, inv1);

        const float64x2_t cp0 =
            vbslq_f64(vceqq_s64(vkd0, vjk), vone, vneg_half);
        const float64x2_t cp1 =
            vbslq_f64(vceqq_s64(vkd1, vjk), vone, vneg_half);

        const float64x2_t A0 = vmulq_f64(vkm0, vjm);
        const float64x2_t B0 = vmulq_f64(vmulq_f64(vkc0, vjc), cp0);
        const float64x2_t A1 = vmulq_f64(vkm1, vjm);
        const float64x2_t B1 = vmulq_f64(vmulq_f64(vkc1, vjc), cp1);

        const float64x2_t A0d2 = vmulq_f64(A0, inv0);
        const float64x2_t AmB0 = vsubq_f64(A0d2, B0);
        const float64x2_t term1_0 = vmulq_f64(AmB0, inv0);
        const float64x2_t term2_0 = vmulq_f64(vaddq_f64(A0d2, AmB0), invd4_0);

        const float64x2_t A1d2 = vmulq_f64(A1, inv1);
        const float64x2_t AmB1 = vsubq_f64(A1d2, B1);
        const float64x2_t term1_1 = vmulq_f64(AmB1, inv1);
        const float64x2_t term2_1 = vmulq_f64(vaddq_f64(A1d2, AmB1), invd4_1);

        const float64x2_t s0 = vsubq_f64(vone, vmulq_f64(r20, vinv_rc2));
        const float64x2_t s2_0 = vmulq_f64(s0, s0);
        epot = vfmaq_f64(epot, s2_0, term1_0);
        float64x2_t fr0 = vmulq_f64(vmulq_f64(vfour_inv_rc2, s0), term1_0);
        fr0 = vfmaq_f64(fr0, vaddq_f64(s2_0, s2_0), term2_0);

        const float64x2_t s1 = vsubq_f64(vone, vmulq_f64(r21, vinv_rc2));
        const float64x2_t s2_1 = vmulq_f64(s1, s1);
        epot = vfmaq_f64(epot, s2_1, term1_1);
        float64x2_t fr1 = vmulq_f64(vmulq_f64(vfour_inv_rc2, s1), term1_1);
        fr1 = vfmaq_f64(fr1, vaddq_f64(s2_1, s2_1), term2_1);

        const float64x2_t df0x = vmulq_f64(fr0, dx0);
        const float64x2_t df0y = vmulq_f64(fr0, dy0);
        const float64x2_t df0z = vmulq_f64(fr0, dz0);
        const float64x2_t df1x = vmulq_f64(fr1, dx1);
        const float64x2_t df1y = vmulq_f64(fr1, dy1);
        const float64x2_t df1z = vmulq_f64(fr1, dz1);

        f0x = vaddq_f64(f0x, df0x);
        f0y = vaddq_f64(f0y, df0y);
        f0z = vaddq_f64(f0z, df0z);
        f1x = vaddq_f64(f1x, df1x);
        f1y = vaddq_f64(f1y, df1y);
        f1z = vaddq_f64(f1z, df1z);

        /* 合并 i0 与 i1 对同一 j 块的反作用力，Load-Sub-Store 只做 1 次 */
        vst1q_f64(w_fx + j, vsubq_f64(vld1q_f64(w_fx + j), vaddq_f64(df0x, df1x)));
        vst1q_f64(w_fy + j, vsubq_f64(vld1q_f64(w_fy + j), vaddq_f64(df0y, df1y)));
        vst1q_f64(w_fz + j, vsubq_f64(vld1q_f64(w_fz + j), vaddq_f64(df0z, df1z)));
    }

    double phi_acc = vaddvq_f64(epot);
    double r0x = vaddvq_f64(f0x), r0y = vaddvq_f64(f0y), r0z = vaddvq_f64(f0z);
    double r1x = vaddvq_f64(f1x), r1y = vaddvq_f64(f1y), r1z = vaddvq_f64(f1z);

    for (; j < j_end; ++j) {
        const double jx = px[j], jy = py[j], jz = pz[j];
        const double jm = pmass[j], jc = pcharge[j];
        const int64_t jk = pkind[j];

        /* i0 */
        {
            const double dx = xi0 - jx, dy = yi0 - jy, dz = zi0 - jz;
            const double r2 = dx * dx + dy * dy + dz * dz;
            const double s = 1.0 - r2 * inv_rc2;
            const double s2 = s * s;
            const double inv = 1.0 / (r2 + eps2);
            const double inv4 = inv * inv;
            const double cp = (ps0.kindi == jk) ? 1.0 : -0.5;
            const double A = ps0.kmassi * jm;
            const double B = (ps0.kchargei * jc) * cp;
            const double Ad2 = A * inv;
            const double AmB = Ad2 - B;
            const double term1 = AmB * inv;
            const double term2 = (Ad2 + AmB) * inv4;
            phi_acc += s2 * term1;
            const double fr = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
            const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
            r0x += dfx; r0y += dfy; r0z += dfz;
            w_fx[j] -= dfx; w_fy[j] -= dfy; w_fz[j] -= dfz;
        }
        /* i1 */
        {
            const double dx = xi1 - jx, dy = yi1 - jy, dz = zi1 - jz;
            const double r2 = dx * dx + dy * dy + dz * dz;
            const double s = 1.0 - r2 * inv_rc2;
            const double s2 = s * s;
            const double inv = 1.0 / (r2 + eps2);
            const double inv4 = inv * inv;
            const double cp = (ps1.kindi == jk) ? 1.0 : -0.5;
            const double A = ps1.kmassi * jm;
            const double B = (ps1.kchargei * jc) * cp;
            const double Ad2 = A * inv;
            const double AmB = Ad2 - B;
            const double term1 = AmB * inv;
            const double term2 = (Ad2 + AmB) * inv4;
            phi_acc += s2 * term1;
            const double fr = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
            const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
            r1x += dfx; r1y += dfy; r1z += dfz;
            w_fx[j] -= dfx; w_fy[j] -= dfy; w_fz[j] -= dfz;
        }
    }

    *af0x = r0x; *af0y = r0y; *af0z = r0z;
    *af1x = r1x; *af1y = r1y; *af1z = r1z;
    return phi_acc;
}

/* ---------- 2x2 通用掩码内核 ---------- */
static inline __attribute__((always_inline)) double inner_kernel_2x2(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    double xi0, double yi0, double zi0, ParticleScalars ps0,
    double xi1, double yi1, double zi1, ParticleScalars ps1,
    int32_t j_begin, int32_t j_end,
    double *af0x, double *af0y, double *af0z,
    double *af1x, double *af1y, double *af1z
) {
    const double *px = ctx->px;
    const double *py = ctx->py;
    const double *pz = ctx->pz;
    const double *pmass = ctx->pmass;
    const double *pcharge = ctx->pcharge;
    const int64_t *pkind = ctx->pkind;
    double *w_fx = w->fx;
    double *w_fy = w->fy;
    double *w_fz = w->fz;

    const double cutoff2 = ctx->cur_cutoff2;
    const double inv_rc2 = ctx->cur_inv_rc2;
    const double four_inv_rc2 = ctx->cur_four_inv_rc2;
    const double eps2 = ctx->cur_eps2;

    const float64x2_t vx0 = vdupq_n_f64(xi0), vy0 = vdupq_n_f64(yi0), vz0 = vdupq_n_f64(zi0);
    const float64x2_t vx1 = vdupq_n_f64(xi1), vy1 = vdupq_n_f64(yi1), vz1 = vdupq_n_f64(zi1);
    const float64x2_t vkm0 = vdupq_n_f64(ps0.kmassi), vkc0 = vdupq_n_f64(ps0.kchargei);
    const float64x2_t vkm1 = vdupq_n_f64(ps1.kmassi), vkc1 = vdupq_n_f64(ps1.kchargei);
    const int64x2_t vkd0 = vdupq_n_s64(ps0.kindi), vkd1 = vdupq_n_s64(ps1.kindi);

    float64x2_t f0x = vdupq_n_f64(0.0), f0y = vdupq_n_f64(0.0), f0z = vdupq_n_f64(0.0);
    float64x2_t f1x = vdupq_n_f64(0.0), f1y = vdupq_n_f64(0.0), f1z = vdupq_n_f64(0.0);
    float64x2_t epot = vdupq_n_f64(0.0);

    const float64x2_t vone = vdupq_n_f64(1.0);
    const float64x2_t vzero = vdupq_n_f64(0.0);
    const float64x2_t vneg_half = vdupq_n_f64(-0.5);
    const float64x2_t vrc2 = vdupq_n_f64(cutoff2);
    const float64x2_t vinv_rc2 = vdupq_n_f64(inv_rc2);
    const float64x2_t vfour_inv_rc2 = vdupq_n_f64(four_inv_rc2);
    const float64x2_t veps2 = vdupq_n_f64(eps2);

    int32_t j = j_begin;
    for (; j + 1 < j_end; j += 2) {
        const float64x2_t vjx = vld1q_f64(px + j);
        const float64x2_t vjy = vld1q_f64(py + j);
        const float64x2_t vjz = vld1q_f64(pz + j);

        const float64x2_t dx0 = vsubq_f64(vx0, vjx);
        const float64x2_t dy0 = vsubq_f64(vy0, vjy);
        const float64x2_t dz0 = vsubq_f64(vz0, vjz);
        const float64x2_t dx1 = vsubq_f64(vx1, vjx);
        const float64x2_t dy1 = vsubq_f64(vy1, vjy);
        const float64x2_t dz1 = vsubq_f64(vz1, vjz);

        float64x2_t r20 = vmulq_f64(dx0, dx0);
        r20 = vfmaq_f64(r20, dy0, dy0);
        r20 = vfmaq_f64(r20, dz0, dz0);

        float64x2_t r21 = vmulq_f64(dx1, dx1);
        r21 = vfmaq_f64(r21, dy1, dy1);
        r21 = vfmaq_f64(r21, dz1, dz1);

        const uint64x2_t vmask0 = vcltq_f64(r20, vrc2);
        const uint64x2_t vmask1 = vcltq_f64(r21, vrc2);
        const uint64_t m0 = vget_lane_u64(vreinterpret_u64_u32(vmovn_u64(vmask0)), 0);
        const uint64_t m1 = vget_lane_u64(vreinterpret_u64_u32(vmovn_u64(vmask1)), 0);

        if ((m0 | m1) == 0ULL) {
            continue;
        }

        if (m0 != 0ULL && m1 != 0ULL) {
            /* Montgomery 双路合并除法 */
            const float64x2_t vd0 = vaddq_f64(r20, veps2);
            const float64x2_t vd1 = vaddq_f64(r21, veps2);
            const float64x2_t vinv_prod = vdivq_f64(vone, vmulq_f64(vd0, vd1));
            const float64x2_t inv0_raw = vmulq_f64(vinv_prod, vd1);
            const float64x2_t inv1_raw = vmulq_f64(vinv_prod, vd0);
            const float64x2_t inv0 = vbslq_f64(vmask0, inv0_raw, vzero);
            const float64x2_t inv1 = vbslq_f64(vmask1, inv1_raw, vzero);
            const float64x2_t invd4_0 = vmulq_f64(inv0, inv0);
            const float64x2_t invd4_1 = vmulq_f64(inv1, inv1);

            const float64x2_t vjm = vld1q_f64(pmass + j);
            const float64x2_t vjc = vld1q_f64(pcharge + j);
            const int64x2_t vjk = vld1q_s64(pkind + j);

            const float64x2_t cp0 =
                vbslq_f64(vceqq_s64(vkd0, vjk), vone, vneg_half);
            const float64x2_t cp1 =
                vbslq_f64(vceqq_s64(vkd1, vjk), vone, vneg_half);

            const float64x2_t A0 = vmulq_f64(vkm0, vjm);
            const float64x2_t B0 = vmulq_f64(vmulq_f64(vkc0, vjc), cp0);
            const float64x2_t A1 = vmulq_f64(vkm1, vjm);
            const float64x2_t B1 = vmulq_f64(vmulq_f64(vkc1, vjc), cp1);

            const float64x2_t A0d2 = vmulq_f64(A0, inv0);
            const float64x2_t AmB0 = vsubq_f64(A0d2, B0);
            const float64x2_t term1_0 = vmulq_f64(AmB0, inv0);
            const float64x2_t term2_0 = vmulq_f64(vaddq_f64(A0d2, AmB0), invd4_0);

            const float64x2_t A1d2 = vmulq_f64(A1, inv1);
            const float64x2_t AmB1 = vsubq_f64(A1d2, B1);
            const float64x2_t term1_1 = vmulq_f64(AmB1, inv1);
            const float64x2_t term2_1 = vmulq_f64(vaddq_f64(A1d2, AmB1), invd4_1);

            const float64x2_t s0 = vbslq_f64(vmask0, vsubq_f64(vone, vmulq_f64(r20, vinv_rc2)), vzero);
            const float64x2_t s2_0 = vmulq_f64(s0, s0);
            epot = vfmaq_f64(epot, s2_0, term1_0);
            float64x2_t fr0 = vmulq_f64(vmulq_f64(vfour_inv_rc2, s0), term1_0);
            fr0 = vfmaq_f64(fr0, vaddq_f64(s2_0, s2_0), term2_0);

            const float64x2_t s1 = vbslq_f64(vmask1, vsubq_f64(vone, vmulq_f64(r21, vinv_rc2)), vzero);
            const float64x2_t s2_1 = vmulq_f64(s1, s1);
            epot = vfmaq_f64(epot, s2_1, term1_1);
            float64x2_t fr1 = vmulq_f64(vmulq_f64(vfour_inv_rc2, s1), term1_1);
            fr1 = vfmaq_f64(fr1, vaddq_f64(s2_1, s2_1), term2_1);

            const float64x2_t df0x = vmulq_f64(fr0, dx0);
            const float64x2_t df0y = vmulq_f64(fr0, dy0);
            const float64x2_t df0z = vmulq_f64(fr0, dz0);
            const float64x2_t df1x = vmulq_f64(fr1, dx1);
            const float64x2_t df1y = vmulq_f64(fr1, dy1);
            const float64x2_t df1z = vmulq_f64(fr1, dz1);

            f0x = vaddq_f64(f0x, df0x);
            f0y = vaddq_f64(f0y, df0y);
            f0z = vaddq_f64(f0z, df0z);
            f1x = vaddq_f64(f1x, df1x);
            f1y = vaddq_f64(f1y, df1y);
            f1z = vaddq_f64(f1z, df1z);

            vst1q_f64(w_fx + j, vsubq_f64(vld1q_f64(w_fx + j), vaddq_f64(df0x, df1x)));
            vst1q_f64(w_fy + j, vsubq_f64(vld1q_f64(w_fy + j), vaddq_f64(df0y, df1y)));
            vst1q_f64(w_fz + j, vsubq_f64(vld1q_f64(w_fz + j), vaddq_f64(df0z, df1z)));
        } else if (m0 != 0ULL) {
            /* 仅 i0 有效 */
            const float64x2_t vinv_d2 = vdivq_f64(vone, vaddq_f64(r20, veps2));
            const float64x2_t vinv_d4 = vmulq_f64(vinv_d2, vinv_d2);
            const float64x2_t vs = vsubq_f64(vone, vmulq_f64(r20, vinv_rc2));
            const float64x2_t vs2 = vmulq_f64(vs, vs);
            const float64x2_t vjm = vld1q_f64(pmass + j);
            const float64x2_t vjc = vld1q_f64(pcharge + j);
            const int64x2_t vjk = vld1q_s64(pkind + j);
            const float64x2_t cp0 =
                vbslq_f64(vceqq_s64(vkd0, vjk), vone, vneg_half);
            const float64x2_t A0 = vmulq_f64(vkm0, vjm);
            const float64x2_t B0 = vmulq_f64(vmulq_f64(vkc0, vjc), cp0);
            const float64x2_t A0d2 = vmulq_f64(A0, vinv_d2);
            const float64x2_t AmB0 = vsubq_f64(A0d2, B0);
            const float64x2_t term1_0 = vmulq_f64(AmB0, vinv_d2);
            const float64x2_t term2_0 = vmulq_f64(vaddq_f64(A0d2, AmB0), vinv_d4);

            float64x2_t vphi = vbslq_f64(vmask0, vmulq_f64(vs2, term1_0), vzero);
            float64x2_t fr0 = vmulq_f64(vmulq_f64(vfour_inv_rc2, vs), term1_0);
            fr0 = vfmaq_f64(fr0, vaddq_f64(vs2, vs2), term2_0);
            fr0 = vbslq_f64(vmask0, fr0, vzero);
            epot = vaddq_f64(epot, vphi);

            const float64x2_t df0x = vmulq_f64(fr0, dx0);
            const float64x2_t df0y = vmulq_f64(fr0, dy0);
            const float64x2_t df0z = vmulq_f64(fr0, dz0);
            f0x = vaddq_f64(f0x, df0x);
            f0y = vaddq_f64(f0y, df0y);
            f0z = vaddq_f64(f0z, df0z);
            vst1q_f64(w_fx + j, vsubq_f64(vld1q_f64(w_fx + j), df0x));
            vst1q_f64(w_fy + j, vsubq_f64(vld1q_f64(w_fy + j), df0y));
            vst1q_f64(w_fz + j, vsubq_f64(vld1q_f64(w_fz + j), df0z));
        } else {
            /* 仅 i1 有效 */
            const float64x2_t vinv_d2 = vdivq_f64(vone, vaddq_f64(r21, veps2));
            const float64x2_t vinv_d4 = vmulq_f64(vinv_d2, vinv_d2);
            const float64x2_t vs = vsubq_f64(vone, vmulq_f64(r21, vinv_rc2));
            const float64x2_t vs2 = vmulq_f64(vs, vs);
            const float64x2_t vjm = vld1q_f64(pmass + j);
            const float64x2_t vjc = vld1q_f64(pcharge + j);
            const int64x2_t vjk = vld1q_s64(pkind + j);
            const float64x2_t cp1 =
                vbslq_f64(vceqq_s64(vkd1, vjk), vone, vneg_half);
            const float64x2_t A1 = vmulq_f64(vkm1, vjm);
            const float64x2_t B1 = vmulq_f64(vmulq_f64(vkc1, vjc), cp1);
            const float64x2_t A1d2 = vmulq_f64(A1, vinv_d2);
            const float64x2_t AmB1 = vsubq_f64(A1d2, B1);
            const float64x2_t term1_1 = vmulq_f64(AmB1, vinv_d2);
            const float64x2_t term2_1 = vmulq_f64(vaddq_f64(A1d2, AmB1), vinv_d4);

            float64x2_t vphi = vbslq_f64(vmask1, vmulq_f64(vs2, term1_1), vzero);
            float64x2_t fr1 = vmulq_f64(vmulq_f64(vfour_inv_rc2, vs), term1_1);
            fr1 = vfmaq_f64(fr1, vaddq_f64(vs2, vs2), term2_1);
            fr1 = vbslq_f64(vmask1, fr1, vzero);
            epot = vaddq_f64(epot, vphi);

            const float64x2_t df1x = vmulq_f64(fr1, dx1);
            const float64x2_t df1y = vmulq_f64(fr1, dy1);
            const float64x2_t df1z = vmulq_f64(fr1, dz1);
            f1x = vaddq_f64(f1x, df1x);
            f1y = vaddq_f64(f1y, df1y);
            f1z = vaddq_f64(f1z, df1z);
            vst1q_f64(w_fx + j, vsubq_f64(vld1q_f64(w_fx + j), df1x));
            vst1q_f64(w_fy + j, vsubq_f64(vld1q_f64(w_fy + j), df1y));
            vst1q_f64(w_fz + j, vsubq_f64(vld1q_f64(w_fz + j), df1z));
        }
    }

    double phi_acc = vaddvq_f64(epot);
    double r0x = vaddvq_f64(f0x), r0y = vaddvq_f64(f0y), r0z = vaddvq_f64(f0z);
    double r1x = vaddvq_f64(f1x), r1y = vaddvq_f64(f1y), r1z = vaddvq_f64(f1z);

    for (; j < j_end; ++j) {
        const double jx = px[j], jy = py[j], jz = pz[j];
        const double jm = pmass[j], jc = pcharge[j];
        const int64_t jk = pkind[j];

        {
            const double dx = xi0 - jx, dy = yi0 - jy, dz = zi0 - jz;
            const double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < cutoff2) {
                const double s = 1.0 - r2 * inv_rc2;
                const double s2 = s * s;
                const double inv = 1.0 / (r2 + eps2);
                const double inv4 = inv * inv;
                const double cp = (ps0.kindi == jk) ? 1.0 : -0.5;
                const double A = ps0.kmassi * jm;
                const double B = (ps0.kchargei * jc) * cp;
                const double Ad2 = A * inv;
                const double AmB = Ad2 - B;
                const double term1 = AmB * inv;
                const double term2 = (Ad2 + AmB) * inv4;
                phi_acc += s2 * term1;
                const double fr = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
                const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
                r0x += dfx; r0y += dfy; r0z += dfz;
                w_fx[j] -= dfx; w_fy[j] -= dfy; w_fz[j] -= dfz;
            }
        }
        {
            const double dx = xi1 - jx, dy = yi1 - jy, dz = zi1 - jz;
            const double r2 = dx * dx + dy * dy + dz * dz;
            if (r2 < cutoff2) {
                const double s = 1.0 - r2 * inv_rc2;
                const double s2 = s * s;
                const double inv = 1.0 / (r2 + eps2);
                const double inv4 = inv * inv;
                const double cp = (ps1.kindi == jk) ? 1.0 : -0.5;
                const double A = ps1.kmassi * jm;
                const double B = (ps1.kchargei * jc) * cp;
                const double Ad2 = A * inv;
                const double AmB = Ad2 - B;
                const double term1 = AmB * inv;
                const double term2 = (Ad2 + AmB) * inv4;
                phi_acc += s2 * term1;
                const double fr = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
                const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
                r1x += dfx; r1y += dfy; r1z += dfz;
                w_fx[j] -= dfx; w_fy[j] -= dfy; w_fz[j] -= dfz;
            }
        }
    }

    *af0x = r0x; *af0y = r0y; *af0z = r0z;
    *af1x = r1x; *af1y = r1y; *af1z = r1z;
    return phi_acc;
}

/* ---------- 标量单对交互助手（同 Tile 相邻粒子直接交互） ---------- */
static inline double scalar_pair(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    int32_t i, int32_t j,
    double *fix, double *fiy, double *fiz
) {
    const double xi = ctx->px[i], yi = ctx->py[i], zi = ctx->pz[i];
    double dx = xi - ctx->px[j];
    double dy = yi - ctx->py[j];
    double dz = zi - ctx->pz[j];
    const double r2 = dx * dx + dy * dy + dz * dz;
    if (r2 >= ctx->cur_cutoff2) return 0.0;

    const double s = 1.0 - r2 * ctx->cur_inv_rc2;
    const double s2 = s * s;
    const double inv = 1.0 / (r2 + ctx->cur_eps2);
    const double inv4 = inv * inv;
    const double c_pair = (ctx->pkind[i] == ctx->pkind[j]) ? 1.0 : -0.5;
    const double A = (ctx->cur_k_rep * ctx->pmass[i]) * ctx->pmass[j];
    const double B = (ctx->cur_k_att * ctx->pcharge[i]) * ctx->pcharge[j] * c_pair;
    const double Ad2 = A * inv;
    const double AmB = Ad2 - B;
    const double term1 = AmB * inv;
    const double term2 = (Ad2 + AmB) * inv4;
    const double fr = (ctx->cur_four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
    const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
    *fix += dfx; *fiy += dfy; *fiz += dfz;
    w->fx[j] -= dfx; w->fy[j] -= dfy; w->fz[j] -= dfz;
    return s2 * term1;
}

#else /* !__aarch64__ : 标量回退实现 */

static inline double inner_kernel_1x2(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    double xi_s, double yi_s, double zi_s,
    ParticleScalars ps,
    int32_t j_begin, int32_t j_end,
    double *acc_fx, double *acc_fy, double *acc_fz
) {
    const double *px = ctx->px, *py = ctx->py, *pz = ctx->pz;
    const double *pmass = ctx->pmass, *pcharge = ctx->pcharge;
    const int64_t *pkind = ctx->pkind;
    double *w_fx = w->fx, *w_fy = w->fy, *w_fz = w->fz;
    const double cutoff2 = ctx->cur_cutoff2;
    const double inv_rc2 = ctx->cur_inv_rc2;
    const double four_inv_rc2 = ctx->cur_four_inv_rc2;
    const double eps2 = ctx->cur_eps2;
    double phi_acc = 0.0, fix = 0.0, fiy = 0.0, fiz = 0.0;
    for (int32_t j = j_begin; j < j_end; ++j) {
        const double dx = xi_s - px[j], dy = yi_s - py[j], dz = zi_s - pz[j];
        const double r2 = dx * dx + dy * dy + dz * dz;
        if (r2 >= cutoff2) continue;
        const double s = 1.0 - r2 * inv_rc2;
        const double s2 = s * s;
        const double inv = 1.0 / (r2 + eps2);
        const double inv4 = inv * inv;
        const double cp = (ps.kindi == pkind[j]) ? 1.0 : -0.5;
        const double A = ps.kmassi * pmass[j];
        const double B = (ps.kchargei * pcharge[j]) * cp;
        const double Ad2 = A * inv;
        const double AmB = Ad2 - B;
        const double term1 = AmB * inv;
        const double term2 = (Ad2 + AmB) * inv4;
        phi_acc += s2 * term1;
        const double fr = (four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
        const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
        fix += dfx; fiy += dfy; fiz += dfz;
        w_fx[j] -= dfx; w_fy[j] -= dfy; w_fz[j] -= dfz;
    }
    *acc_fx = fix; *acc_fy = fiy; *acc_fz = fiz;
    return phi_acc;
}

static inline double inner_kernel_1x2_all_inside(
    const GlobalContext *ctx, ThreadWorkspace *w,
    double xi_s, double yi_s, double zi_s, ParticleScalars ps,
    int32_t j_begin, int32_t j_end,
    double *acc_fx, double *acc_fy, double *acc_fz
) {
    return inner_kernel_1x2(ctx, w, xi_s, yi_s, zi_s, ps, j_begin, j_end,
                            acc_fx, acc_fy, acc_fz);
}

static inline double inner_kernel_2x2(
    const GlobalContext *ctx, ThreadWorkspace *w,
    double xi0, double yi0, double zi0, ParticleScalars ps0,
    double xi1, double yi1, double zi1, ParticleScalars ps1,
    int32_t j_begin, int32_t j_end,
    double *af0x, double *af0y, double *af0z,
    double *af1x, double *af1y, double *af1z
) {
    double e = inner_kernel_1x2(ctx, w, xi0, yi0, zi0, ps0, j_begin, j_end, af0x, af0y, af0z);
    e += inner_kernel_1x2(ctx, w, xi1, yi1, zi1, ps1, j_begin, j_end, af1x, af1y, af1z);
    return e;
}

static inline double inner_kernel_2x2_all_inside(
    const GlobalContext *ctx, ThreadWorkspace *w,
    double xi0, double yi0, double zi0, ParticleScalars ps0,
    double xi1, double yi1, double zi1, ParticleScalars ps1,
    int32_t j_begin, int32_t j_end,
    double *af0x, double *af0y, double *af0z,
    double *af1x, double *af1y, double *af1z
) {
    return inner_kernel_2x2(ctx, w, xi0, yi0, zi0, ps0, xi1, yi1, zi1, ps1,
                            j_begin, j_end, af0x, af0y, af0z, af1x, af1y, af1z);
}

static inline double scalar_pair(
    const GlobalContext *ctx, ThreadWorkspace *w, int32_t i, int32_t j,
    double *fix, double *fiy, double *fiz
) {
    double dx = ctx->px[i] - ctx->px[j];
    double dy = ctx->py[i] - ctx->py[j];
    double dz = ctx->pz[i] - ctx->pz[j];
    const double r2 = dx * dx + dy * dy + dz * dz;
    if (r2 >= ctx->cur_cutoff2) return 0.0;
    const double s = 1.0 - r2 * ctx->cur_inv_rc2;
    const double s2 = s * s;
    const double inv = 1.0 / (r2 + ctx->cur_eps2);
    const double inv4 = inv * inv;
    const double cp = (ctx->pkind[i] == ctx->pkind[j]) ? 1.0 : -0.5;
    const double A = (ctx->cur_k_rep * ctx->pmass[i]) * ctx->pmass[j];
    const double B = (ctx->cur_k_att * ctx->pcharge[i]) * ctx->pcharge[j] * cp;
    const double Ad2 = A * inv;
    const double AmB = Ad2 - B;
    const double term1 = AmB * inv;
    const double term2 = (Ad2 + AmB) * inv4;
    const double fr = (ctx->cur_four_inv_rc2 * s) * term1 + (s2 + s2) * term2;
    const double dfx = fr * dx, dfy = fr * dy, dfz = fr * dz;
    *fix += dfx; *fiy += dfy; *fiz += dfz;
    w->fx[j] -= dfx; w->fy[j] -= dfy; w->fz[j] -= dfz;
    return s2 * term1;
}

#endif /* __aarch64__ */

/* ===================================================================== */
/* Phase 1：处理单个 WorkItem                                              */
/* ===================================================================== */

static double process_tile_slice(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    int32_t tile_id,
    int32_t i_begin,
    int32_t i_end
) {
    const Tile *tu = &ctx->tiles[tile_id];

    const double *px = ctx->px;
    const double *py = ctx->py;
    const double *pz = ctx->pz;
    double *w_fx = w->fx;
    double *w_fy = w->fy;
    double *w_fz = w->fz;
    const double cutoff2 = ctx->cur_cutoff2;
    double energy = 0.0;

    const NeighborTile *nb_pool = (const NeighborTile *)ctx->workers[tu->nb_owner_tid].nb_pool;
    const int32_t nb_start = tu->nb_start;
    const int32_t nb_end = tu->nb_end;

    /* ---- 第一部分：同 Tile 内部成对交互 ---- */
    if (i_begin + 1 < tu->end) {
        touch_range(w, i_begin, tu->end);
        const int32_t self_inside = tu->self_all_inside;
        int32_t i = i_begin;
        for (; i < i_end; ++i) {
            const int32_t j_begin = i + 1;
            if (j_begin >= tu->end) break;
            if (i + 1 < i_end && i + 2 < tu->end) {
                /* 标量处理 (i, i+1) */
                double fix0 = 0.0, fiy0 = 0.0, fiz0 = 0.0;
                energy += scalar_pair(ctx, w, i, i + 1, &fix0, &fiy0, &fiz0);
                w_fx[i] += fix0;
                w_fy[i] += fiy0;
                w_fz[i] += fiz0;

                /* 2x2 处理 (i, i+1) vs [i+2, tu->end) */
                const ParticleScalars ps0 = make_scalars(ctx, i);
                const ParticleScalars ps1 = make_scalars(ctx, i + 1);
                double f0x = 0.0, f0y = 0.0, f0z = 0.0;
                double f1x = 0.0, f1y = 0.0, f1z = 0.0;
                if (self_inside) {
                    energy += inner_kernel_2x2_all_inside(
                        ctx, w, px[i], py[i], pz[i], ps0,
                        px[i + 1], py[i + 1], pz[i + 1], ps1,
                        i + 2, tu->end, &f0x, &f0y, &f0z, &f1x, &f1y, &f1z);
                } else {
                    energy += inner_kernel_2x2(
                        ctx, w, px[i], py[i], pz[i], ps0,
                        px[i + 1], py[i + 1], pz[i + 1], ps1,
                        i + 2, tu->end, &f0x, &f0y, &f0z, &f1x, &f1y, &f1z);
                }
                w_fx[i] += f0x;
                w_fy[i] += f0y;
                w_fz[i] += f0z;
                w_fx[i + 1] += f1x;
                w_fy[i + 1] += f1y;
                w_fz[i + 1] += f1z;
                ++i;
            } else {
                const ParticleScalars ps = make_scalars(ctx, i);
                double fix = 0.0, fiy = 0.0, fiz = 0.0;
                if (self_inside) {
                    energy += inner_kernel_1x2_all_inside(
                        ctx, w, px[i], py[i], pz[i], ps,
                        j_begin, tu->end, &fix, &fiy, &fiz);
                } else {
                    energy += inner_kernel_1x2(
                        ctx, w, px[i], py[i], pz[i], ps,
                        j_begin, tu->end, &fix, &fiy, &fiz);
                }
                w_fx[i] += fix;
                w_fy[i] += fiy;
                w_fz[i] += fiz;
            }
        }
    }

    /* ---- 第二部分：跨 Tile 邻居成对交互 ---- */
    int32_t valid_i[32];
    for (int32_t nb_idx = nb_start; nb_idx < nb_end; ++nb_idx) {
        const NeighborTile *nb = &nb_pool[nb_idx];
        const int32_t j_start = nb->j_start;
        const int32_t j_end = nb->j_end;
        const double sx = nb->shift_x, sy = nb->shift_y, sz = nb->shift_z;

        if (nb->all_inside) {
            touch_range(w, j_start, j_end);
            touch_range(w, i_begin, i_end);
            int32_t i = i_begin;
            for (; i + 1 < i_end; i += 2) {
                const ParticleScalars ps0 = make_scalars(ctx, i);
                const ParticleScalars ps1 = make_scalars(ctx, i + 1);
                double f0x = 0.0, f0y = 0.0, f0z = 0.0;
                double f1x = 0.0, f1y = 0.0, f1z = 0.0;
                energy += inner_kernel_2x2_all_inside(
                    ctx, w, px[i] - sx, py[i] - sy, pz[i] - sz, ps0,
                    px[i + 1] - sx, py[i + 1] - sy, pz[i + 1] - sz, ps1,
                    j_start, j_end, &f0x, &f0y, &f0z, &f1x, &f1y, &f1z);
                w_fx[i] += f0x;
                w_fy[i] += f0y;
                w_fz[i] += f0z;
                w_fx[i + 1] += f1x;
                w_fy[i + 1] += f1y;
                w_fz[i + 1] += f1z;
            }
            for (; i < i_end; ++i) {
                const ParticleScalars ps = make_scalars(ctx, i);
                double fix = 0.0, fiy = 0.0, fiz = 0.0;
                energy += inner_kernel_1x2_all_inside(
                    ctx, w, px[i] - sx, py[i] - sy, pz[i] - sz, ps,
                    j_start, j_end, &fix, &fiy, &fiz);
                w_fx[i] += fix;
                w_fy[i] += fiy;
                w_fz[i] += fiz;
            }
            continue;
        }

        /* 筛选通过 AABB 检查的 i 索引，避免无交互脏块；
         * 按 32 个 i 一批处理（兼容聚合 workitem / 大叶 tile） */
        const double sminx = nb->s_min_x, smaxx = nb->s_max_x;
        const double sminy = nb->s_min_y, smaxy = nb->s_max_y;
        const double sminz = nb->s_min_z, smaxz = nb->s_max_z;

        for (int32_t ib = i_begin; ib < i_end; ib += 32) {
            int32_t ie = ib + 32;
            if (ie > i_end) ie = i_end;
            int32_t n_valid = 0;
            for (int32_t i = ib; i < ie; ++i) {
                const double xi = px[i], yi = py[i], zi = pz[i];
                double dxb = 0.0;
                if (xi < sminx) dxb = sminx - xi;
                else if (xi > smaxx) dxb = xi - smaxx;
                double dyb = 0.0;
                if (yi < sminy) dyb = sminy - yi;
                else if (yi > smaxy) dyb = yi - smaxy;
                double dzb = 0.0;
                if (zi < sminz) dzb = sminz - zi;
                else if (zi > smaxz) dzb = zi - smaxz;
                if (dxb * dxb + dyb * dyb + dzb * dzb < cutoff2) {
                    valid_i[n_valid++] = i;
                }
            }
            if (n_valid == 0) continue;

            touch_range(w, j_start, j_end);
            touch_range(w, ib, ie);
            int32_t k = 0;
            for (; k + 1 < n_valid; k += 2) {
                const int32_t i0 = valid_i[k];
                const int32_t i1 = valid_i[k + 1];
                const ParticleScalars ps0 = make_scalars(ctx, i0);
                const ParticleScalars ps1 = make_scalars(ctx, i1);
                double f0x = 0.0, f0y = 0.0, f0z = 0.0;
                double f1x = 0.0, f1y = 0.0, f1z = 0.0;
                energy += inner_kernel_2x2(
                    ctx, w, px[i0] - sx, py[i0] - sy, pz[i0] - sz, ps0,
                    px[i1] - sx, py[i1] - sy, pz[i1] - sz, ps1,
                    j_start, j_end, &f0x, &f0y, &f0z, &f1x, &f1y, &f1z);
                w_fx[i0] += f0x;
                w_fy[i0] += f0y;
                w_fz[i0] += f0z;
                w_fx[i1] += f1x;
                w_fy[i1] += f1y;
                w_fz[i1] += f1z;
            }
            for (; k < n_valid; ++k) {
                const int32_t i0 = valid_i[k];
                const ParticleScalars ps = make_scalars(ctx, i0);
                double fix = 0.0, fiy = 0.0, fiz = 0.0;
                energy += inner_kernel_1x2(
                    ctx, w, px[i0] - sx, py[i0] - sy, pz[i0] - sz, ps,
                    j_start, j_end, &fix, &fiy, &fiz);
                w_fx[i0] += fix;
                w_fy[i0] += fiy;
                w_fz[i0] += fiz;
            }
        }
    }

    return energy;
}

static void process_work_item(
    const GlobalContext *ctx,
    ThreadWorkspace *w,
    int32_t wi
) {
    const WorkItem *item = &ctx->work_items[wi];
    double energy = 0.0;
    if (item->tile_end <= item->tile_id + 1) {
        const Tile *T = &ctx->tiles[item->tile_id];
        if (item->i_begin == 0 && item->i_end == 0) {
            /* 聚合 workitem 退化为单 tile：按完整 tile 处理 */
            energy = process_tile_slice(ctx, w, item->tile_id, T->start, T->end);
        } else {
            energy = process_tile_slice(ctx, w, item->tile_id, item->i_begin, item->i_end);
        }
    } else {
        for (int32_t t = item->tile_id; t < item->tile_end; ++t) {
            const Tile *T = &ctx->tiles[t];
            if (T->start >= T->end) continue;
            energy += process_tile_slice(ctx, w, t, T->start, T->end);
        }
    }
    w->energy += energy;
}

/* ===================================================================== */
/* 代际原子屏障                                                           */
/* ===================================================================== */

static void phase_barrier_wait(int32_t active) {
    if (active <= 1) return;
    const uint32_t gen = atomic_load_explicit(&g_ctx.barrier_gen, memory_order_relaxed);
    const int32_t arrived =
        atomic_fetch_add_explicit(&g_ctx.barrier_count, 1, memory_order_acq_rel) + 1;
    if (arrived == active) {
        atomic_store_explicit(&g_ctx.barrier_count, 0, memory_order_release);
        atomic_store_explicit(&g_ctx.barrier_gen, gen + 1U, memory_order_release);
    } else {
        while (atomic_load_explicit(&g_ctx.barrier_gen, memory_order_acquire) == gen) {
            cpu_relax();
        }
    }
}

/* ===================================================================== */
/* Phase 2：NEON 流式归约 + 逆置换写回                                      */
/* ===================================================================== */

static void phase2_reduce(int32_t tid, int32_t active, int32_t num_blocks, Force3D *out_forces) {
    const int32_t b_begin = (int32_t)(((int64_t)tid * num_blocks) / active);
    const int32_t b_end = (int32_t)(((int64_t)(tid + 1) * num_blocks) / active);
    const int32_t n = g_ctx.cur_n;
    const int32_t *orig_idx = g_ctx.orig_idx;

    for (int32_t b = b_begin; b < b_end; ++b) {
        const int32_t m_start = b << BLOCK_SHIFT;
        if (m_start >= n) break;
        int32_t m_end = m_start + BLOCK_SIZE;
        if (m_end > n) m_end = n;
        const int32_t cnt = m_end - m_start;

        int32_t active_t[MAX_THREADS];
        int32_t k = 0;
        for (int32_t t = 0; t < active; ++t) {
            if (g_ctx.workers[t].dirty[b]) {
                active_t[k++] = t;
            }
        }

        if (k == 0) {
            for (int32_t m = m_start; m < m_end; ++m) {
                const int32_t orig = orig_idx[m];
                out_forces[orig].fx = 0.0;
                out_forces[orig].fy = 0.0;
                out_forces[orig].fz = 0.0;
            }
            continue;
        }

        if (k == 1) {
            const ThreadWorkspace *tw0 = &g_ctx.workers[active_t[0]];
            const double *fx = tw0->fx + m_start;
            const double *fy = tw0->fy + m_start;
            const double *fz = tw0->fz + m_start;
            for (int32_t m = 0; m < cnt; ++m) {
                const int32_t mm = m_start + m;
                const int32_t orig = orig_idx[mm];
                out_forces[orig].fx = fx[m];
                out_forces[orig].fy = fy[m];
                out_forces[orig].fz = fz[m];
            }
            continue;
        }

        _Alignas(16) double bfx[BLOCK_SIZE], bfy[BLOCK_SIZE], bfz[BLOCK_SIZE];
        {
            const ThreadWorkspace *tw0 = &g_ctx.workers[active_t[0]];
            const ThreadWorkspace *tw1 = &g_ctx.workers[active_t[1]];
            const double *f0x = tw0->fx + m_start, *f0y = tw0->fy + m_start, *f0z = tw0->fz + m_start;
            const double *f1x = tw1->fx + m_start, *f1y = tw1->fy + m_start, *f1z = tw1->fz + m_start;
            int32_t m = 0;
#if defined(__aarch64__)
            for (; m + 1 < cnt; m += 2) {
                vst1q_f64(bfx + m, vaddq_f64(vld1q_f64(f0x + m), vld1q_f64(f1x + m)));
                vst1q_f64(bfy + m, vaddq_f64(vld1q_f64(f0y + m), vld1q_f64(f1y + m)));
                vst1q_f64(bfz + m, vaddq_f64(vld1q_f64(f0z + m), vld1q_f64(f1z + m)));
            }
#endif
            for (; m < cnt; ++m) {
                bfx[m] = f0x[m] + f1x[m];
                bfy[m] = f0y[m] + f1y[m];
                bfz[m] = f0z[m] + f1z[m];
            }
        }
        for (int32_t a = 2; a < k; ++a) {
            const ThreadWorkspace *tw = &g_ctx.workers[active_t[a]];
            const double *fx = tw->fx + m_start;
            const double *fy = tw->fy + m_start;
            const double *fz = tw->fz + m_start;
            int32_t m = 0;
#if defined(__aarch64__)
            for (; m + 1 < cnt; m += 2) {
                vst1q_f64(bfx + m, vaddq_f64(vld1q_f64(bfx + m), vld1q_f64(fx + m)));
                vst1q_f64(bfy + m, vaddq_f64(vld1q_f64(bfy + m), vld1q_f64(fy + m)));
                vst1q_f64(bfz + m, vaddq_f64(vld1q_f64(bfz + m), vld1q_f64(fz + m)));
            }
#endif
            for (; m < cnt; ++m) {
                bfx[m] += fx[m];
                bfy[m] += fy[m];
                bfz[m] += fz[m];
            }
        }
        for (int32_t m = 0; m < cnt; ++m) {
            const int32_t orig = orig_idx[m_start + m];
            out_forces[orig].fx = bfx[m];
            out_forces[orig].fy = bfy[m];
            out_forces[orig].fz = bfz[m];
        }
    }
}

/* ===================================================================== */
/* 持久化内存 Grow-Only 扩容                                               */
/* ===================================================================== */

static void ensure_particle_buffers(int32_t n) {
    if (n > g_ctx.cap_n) {
        int32_t cap = g_ctx.cap_n ? g_ctx.cap_n : 1024;
        while (cap < n) cap <<= 1;
        g_ctx.px = (double *)xrealloc(g_ctx.px, (size_t)cap * sizeof(double));
        g_ctx.py = (double *)xrealloc(g_ctx.py, (size_t)cap * sizeof(double));
        g_ctx.pz = (double *)xrealloc(g_ctx.pz, (size_t)cap * sizeof(double));
        g_ctx.pmass = (double *)xrealloc(g_ctx.pmass, (size_t)cap * sizeof(double));
        g_ctx.pcharge = (double *)xrealloc(g_ctx.pcharge, (size_t)cap * sizeof(double));
        g_ctx.pkind = (int64_t *)xrealloc(g_ctx.pkind, (size_t)cap * sizeof(int64_t));
        g_ctx.orig_idx = (int32_t *)xrealloc(g_ctx.orig_idx, (size_t)cap * sizeof(int32_t));
        g_ctx.cap_n = cap;
    }
}

static void ensure_in_buffers(int32_t n) {
    if (n > g_ctx.cap_in) {
        int32_t cap = g_ctx.cap_in ? g_ctx.cap_in : 1024;
        while (cap < n) cap <<= 1;
        g_ctx.in_x = (double *)xrealloc(g_ctx.in_x, (size_t)cap * sizeof(double));
        g_ctx.in_y = (double *)xrealloc(g_ctx.in_y, (size_t)cap * sizeof(double));
        g_ctx.in_z = (double *)xrealloc(g_ctx.in_z, (size_t)cap * sizeof(double));
        g_ctx.in_cid = (int32_t *)xrealloc(g_ctx.in_cid, (size_t)cap * sizeof(int32_t));
        g_ctx.cap_in = cap;
    }
}

static void ensure_cell_buffers(int32_t num_cells) {
    if (num_cells > g_ctx.cap_cells) {
        g_ctx.cap_cells = num_cells;
        g_ctx.cell_count = (int32_t *)xrealloc(g_ctx.cell_count, (size_t)num_cells * sizeof(int32_t));
        g_ctx.cell_start = (int32_t *)xrealloc(g_ctx.cell_start, (size_t)num_cells * sizeof(int32_t));
        g_ctx.cell_tile_start = (int32_t *)xrealloc(g_ctx.cell_tile_start, (size_t)num_cells * sizeof(int32_t));
        g_ctx.cell_tile_end = (int32_t *)xrealloc(g_ctx.cell_tile_end, (size_t)num_cells * sizeof(int32_t));
        g_ctx.non_empty_cells = (int32_t *)xrealloc(g_ctx.non_empty_cells, (size_t)num_cells * sizeof(int32_t));
        g_ctx.cell_min_x = (double *)xrealloc(g_ctx.cell_min_x, (size_t)num_cells * sizeof(double));
        g_ctx.cell_max_x = (double *)xrealloc(g_ctx.cell_max_x, (size_t)num_cells * sizeof(double));
        g_ctx.cell_min_y = (double *)xrealloc(g_ctx.cell_min_y, (size_t)num_cells * sizeof(double));
        g_ctx.cell_max_y = (double *)xrealloc(g_ctx.cell_max_y, (size_t)num_cells * sizeof(double));
        g_ctx.cell_min_z = (double *)xrealloc(g_ctx.cell_min_z, (size_t)num_cells * sizeof(double));
        g_ctx.cell_max_z = (double *)xrealloc(g_ctx.cell_max_z, (size_t)num_cells * sizeof(double));
    }
    if (g_ctx.local_counts == NULL) {
        g_ctx.local_counts = (int32_t *)xrealloc(NULL, (size_t)MAX_THREADS * MAX_CELLS * sizeof(int32_t));
        g_ctx.local_offsets = (int32_t *)xrealloc(NULL, (size_t)MAX_THREADS * MAX_CELLS * sizeof(int32_t));
    }
}

static void ensure_tiles(int32_t n) {
    if (n > g_ctx.cap_tiles) {
        int32_t cap = g_ctx.cap_tiles ? g_ctx.cap_tiles : 1024;
        while (cap < n) cap <<= 1;
        g_ctx.tiles = (Tile *)xrealloc(g_ctx.tiles, (size_t)cap * sizeof(Tile));
        g_ctx.cap_tiles = cap;
    }
}

static void ensure_work(int32_t n) {
    if (n > g_ctx.cap_work) {
        int32_t cap = g_ctx.cap_work ? g_ctx.cap_work : 1024;
        while (cap < n) cap <<= 1;
        g_ctx.work_items = (WorkItem *)xrealloc(g_ctx.work_items, (size_t)cap * sizeof(WorkItem));
        g_ctx.cap_work = cap;
    }
}

static void ensure_force_buffers(int32_t padded_n) {
    if (padded_n > g_ctx.cap_padded_n) {
        int32_t cap = g_ctx.cap_padded_n ? g_ctx.cap_padded_n : 2048;
        while (cap < padded_n) cap <<= 1;
        const size_t blocks = (size_t)cap >> BLOCK_SHIFT;
        for (int32_t t = 0; t < g_ctx.num_threads; ++t) {
            ThreadWorkspace *w = &g_ctx.workers[t];
            free(w->fx);
            free(w->fy);
            free(w->fz);
            free(w->dirty);
            w->fx = (double *)malloc((size_t)cap * sizeof(double));
            w->fy = (double *)malloc((size_t)cap * sizeof(double));
            w->fz = (double *)malloc((size_t)cap * sizeof(double));
            w->dirty = (uint8_t *)malloc(blocks * sizeof(uint8_t));
            if (!w->fx || !w->fy || !w->fz || !w->dirty) {
                fprintf(stderr, "out of memory\n");
                abort();
            }
            w->cap_padded_n = cap;
        }
        g_ctx.cap_padded_n = cap;
    }
}

static inline void ensure_ws_nb(ThreadWorkspace *w, int32_t need) {
    if (need > w->cap_nb) {
        int32_t cap = w->cap_nb ? w->cap_nb : 4096;
        while (cap < need) cap += (cap >> 1) + 1;
        w->nb_pool = (NeighborTile *)xrealloc(w->nb_pool, (size_t)cap * sizeof(NeighborTile));
        w->cap_nb = cap;
    }
}

static inline void ensure_ws_work(ThreadWorkspace *w, int32_t need) {
    if (need > w->cap_work) {
        int32_t cap = w->cap_work ? w->cap_work : 512;
        while (cap < need) cap += (cap >> 1) + 1;
        w->local_work = (WorkItem *)xrealloc(w->local_work, (size_t)cap * sizeof(WorkItem));
        w->cap_work = cap;
    }
}

/* ===================================================================== */
/* 几何助手                                                               */
/* ===================================================================== */

static inline double aabb_min_sqdist(
    double ax0, double ax1, double ay0, double ay1, double az0, double az1,
    double bx0, double bx1, double by0, double by1, double bz0, double bz1
) {
    const double dx = fmax(0.0, fmax(ax0 - bx1, bx0 - ax1));
    const double dy = fmax(0.0, fmax(ay0 - by1, by0 - ay1));
    const double dz = fmax(0.0, fmax(az0 - bz1, bz0 - az1));
    return dx * dx + dy * dy + dz * dz;
}

static inline double aabb_max_sqdist(
    double ax0, double ax1, double ay0, double ay1, double az0, double az1,
    double bx0, double bx1, double by0, double by1, double bz0, double bz1
) {
    double dx = fmax(ax1 - bx0, bx1 - ax0);
    double dy = fmax(ay1 - by0, by1 - ay0);
    double dz = fmax(az1 - bz0, bz1 - az0);
    return dx * dx + dy * dy + dz * dz;
}

static inline void swap_particles(GlobalContext *ctx, int32_t a, int32_t b) {
    double td;
    int64_t tk;
    int32_t ti;
    td = ctx->px[a]; ctx->px[a] = ctx->px[b]; ctx->px[b] = td;
    td = ctx->py[a]; ctx->py[a] = ctx->py[b]; ctx->py[b] = td;
    td = ctx->pz[a]; ctx->pz[a] = ctx->pz[b]; ctx->pz[b] = td;
    td = ctx->pmass[a]; ctx->pmass[a] = ctx->pmass[b]; ctx->pmass[b] = td;
    td = ctx->pcharge[a]; ctx->pcharge[a] = ctx->pcharge[b]; ctx->pcharge[b] = td;
    tk = ctx->pkind[a]; ctx->pkind[a] = ctx->pkind[b]; ctx->pkind[b] = tk;
    ti = ctx->orig_idx[a]; ctx->orig_idx[a] = ctx->orig_idx[b]; ctx->orig_idx[b] = ti;
}

/* 原地最长轴中点二分 Tiling：将 cell 的 k 个叶 Tile 写到 tiles[s .. s+k-1] */
typedef struct {
    int32_t s, e, depth;
} SplitFrame;

static int32_t tile_cell_inplace(GlobalContext *ctx, int32_t c, Tile *out_tiles, double cutoff) {
    const int32_t s = ctx->cell_start[c];
    const int32_t cnt = ctx->cell_count[c];
    const int32_t e = s + cnt;
    const double cutoff2 = cutoff * cutoff;
    const double inside_lim = cutoff2 * (1.0 - 1e-9);
    const double merge_span = LEAF_MERGE_FRAC * cutoff;
    const double *px = ctx->px, *py = ctx->py, *pz = ctx->pz;

    int32_t out = 0;

    SplitFrame stack[MAX_TREE_DEPTH * 2 + 2];
    int32_t sp = 0;
    stack[sp].s = s;
    stack[sp].e = e;
    stack[sp].depth = 0;
    ++sp;

    while (sp > 0) {
        --sp;
        const int32_t ls = stack[sp].s;
        const int32_t le = stack[sp].e;
        const int32_t depth = stack[sp].depth;
        const int32_t lcnt = le - ls;

        double minx = px[ls], maxx = px[ls];
        double miny = py[ls], maxy = py[ls];
        double minz = pz[ls], maxz = pz[ls];
        for (int32_t m = ls + 1; m < le; ++m) {
            const double x = px[m], y = py[m], z = pz[m];
            if (x < minx) minx = x; else if (x > maxx) maxx = x;
            if (y < miny) miny = y; else if (y > maxy) maxy = y;
            if (z < minz) minz = z; else if (z > maxz) maxz = z;
        }

        const double spanx = maxx - minx;
        const double spany = maxy - miny;
        const double spanz = maxz - minz;
        const double maxspan = fmax(spanx, fmax(spany, spanz));

        const int stopping =
            (lcnt <= LEAF_MAX_PARTICLES) ||
            (depth >= MAX_TREE_DEPTH) ||
            (maxspan <= merge_span);

        if (!stopping) {
            double mid;
            int axis;
            if (spanx >= spany && spanx >= spanz) { axis = 0; mid = 0.5 * (minx + maxx); }
            else if (spany >= spanz) { axis = 1; mid = 0.5 * (miny + maxy); }
            else { axis = 2; mid = 0.5 * (minz + maxz); }

            int32_t a = ls, b = le - 1;
            for (;;) {
                while (a <= b) {
                    const double va = (axis == 0) ? px[a] : (axis == 1) ? py[a] : pz[a];
                    if (va < mid) ++a; else break;
                }
                while (a <= b) {
                    const double vb = (axis == 0) ? px[b] : (axis == 1) ? py[b] : pz[b];
                    if (vb > mid) --b; else break;
                }
                if (a > b) break;
                swap_particles(ctx, a, b);
                ++a;
                --b;
            }
            if (a > ls && a < le) {
                stack[sp].s = a;
                stack[sp].e = le;
                stack[sp].depth = depth + 1;
                ++sp;
                stack[sp].s = ls;
                stack[sp].e = a;
                stack[sp].depth = depth + 1;
                ++sp;
                continue;
            }
        }

        const double diag2 = spanx * spanx + spany * spany + spanz * spanz;
        Tile *t = &out_tiles[out++];
        t->start = ls;
        t->end = le;
        t->self_all_inside = (diag2 < inside_lim) ? 1 : 0;
        t->nb_owner_tid = 0;
        t->nb_start = 0;
        t->nb_end = 0;
        t->min_x = minx; t->max_x = maxx;
        t->min_y = miny; t->max_y = maxy;
        t->min_z = minz; t->max_z = maxz;
    }

    ctx->cell_tile_start[c] = s;
    ctx->cell_tile_end[c] = s + out;
    return out;
}

/* ===================================================================== */
/* 统一并行流水线（Stage A-E + Phase 1 + Phase 2）                          */
/* ===================================================================== */

static void stage_a_normalize(int32_t tid, int32_t active, int32_t n, const Particle *particles) {
    const int32_t G = g_ctx.cur_G;
    const int32_t num_cells = g_ctx.cur_num_cells;
    const double L = g_ctx.cur_L;
    const double inv_L = 1.0 / L;
    const double inv_cell_w = (double)G * inv_L;

    const int32_t stride_cells = g_ctx.cur_num_cells;
    int32_t *lc = g_ctx.local_counts + (size_t)tid * (size_t)stride_cells;
    memset(lc, 0, (size_t)num_cells * sizeof(int32_t));

    const int32_t p_begin = (int32_t)(((int64_t)tid * n) / active);
    const int32_t p_end = (int32_t)(((int64_t)(tid + 1) * n) / active);

    double *in_x = g_ctx.in_x, *in_y = g_ctx.in_y, *in_z = g_ctx.in_z;
    int32_t *in_cid = g_ctx.in_cid;

    for (int32_t idx = p_begin; idx < p_end; ++idx) {
        double x = particles[idx].x;
        double y = particles[idx].y;
        double z = particles[idx].z;
        if (__builtin_expect(x < 0.0 || x >= L, 0)) {
            x -= L * floor(x * inv_L);
            if (x >= L || x < 0.0) x = 0.0;
        }
        if (__builtin_expect(y < 0.0 || y >= L, 0)) {
            y -= L * floor(y * inv_L);
            if (y >= L || y < 0.0) y = 0.0;
        }
        if (__builtin_expect(z < 0.0 || z >= L, 0)) {
            z -= L * floor(z * inv_L);
            if (z >= L || z < 0.0) z = 0.0;
        }
        int32_t cx = (int32_t)(x * inv_cell_w);
        if (cx < 0) cx = 0; else if (cx >= G) cx = G - 1;
        int32_t cy = (int32_t)(y * inv_cell_w);
        if (cy < 0) cy = 0; else if (cy >= G) cy = G - 1;
        int32_t cz = (int32_t)(z * inv_cell_w);
        if (cz < 0) cz = 0; else if (cz >= G) cz = G - 1;
        const int32_t cid = (cz * G + cy) * G + cx;

        in_x[idx] = x;
        in_y[idx] = y;
        in_z[idx] = z;
        in_cid[idx] = cid;
        lc[cid]++;
    }
}

static void stage_b_prefix(int32_t tid, int32_t active) {
    const int32_t num_cells = g_ctx.cur_num_cells;
    const int32_t stride_cells = num_cells;

    const int32_t c_begin = (int32_t)(((int64_t)tid * num_cells) / active);
    const int32_t c_end = (int32_t)(((int64_t)(tid + 1) * num_cells) / active);

    int32_t seg_total = 0;
    int32_t seg_nonempty = 0;
    {
        /* 流式累加：按 t 外层、c 内层（连续区间），减少跨线程步长 miss */
        int32_t *cc = g_ctx.cell_count + c_begin;
        const int32_t len = c_end - c_begin;
        memset(cc, 0, (size_t)len * sizeof(int32_t));
        for (int32_t t = 0; t < active; ++t) {
            const int32_t *srcp = g_ctx.local_counts + (size_t)t * stride_cells + c_begin;
            for (int32_t k = 0; k < len; ++k) cc[k] += srcp[k];
        }
        for (int32_t k = 0; k < len; ++k) {
            const int32_t sum = cc[k];
            if (sum > 0) { seg_total += sum; seg_nonempty++; }
        }
    }
    g_ctx.seg_count[tid] = seg_total;
    g_ctx.seg_nonempty[tid] = seg_nonempty;
    phase_barrier_wait(active);

    /* 所有线程各自读 seg_count 求自己的前缀（active<=16，代价极小），
     * 省去一次屏障与单线程串行汇总 */
    if (tid == 0) {
        int32_t tot = 0;
        for (int32_t t = 0; t < active; ++t) tot += g_ctx.seg_nonempty[t];
        g_ctx.num_non_empty = tot;
    }
    int32_t cell_running = 0, ne_running = 0;
    for (int32_t t = 0; t < tid; ++t) {
        cell_running += g_ctx.seg_count[t];
        ne_running += g_ctx.seg_nonempty[t];
    }
    int32_t *cell_start = g_ctx.cell_start;
    int32_t *cell_tile_start = g_ctx.cell_tile_start;
    int32_t *cell_tile_end = g_ctx.cell_tile_end;
    int32_t *non_empty = g_ctx.non_empty_cells;
    int32_t *lo = g_ctx.local_offsets;

    for (int32_t c = c_begin; c < c_end; ++c) {
        const int32_t cnt = g_ctx.cell_count[c];
        cell_start[c] = cell_running;
        cell_running += cnt;
        if (cnt == 0) {
            cell_tile_start[c] = 0;
            cell_tile_end[c] = 0;
        } else {
            non_empty[ne_running++] = c;
        }
        int32_t run = cell_start[c];
        for (int32_t t = 0; t < active; ++t) {
            const size_t idx = (size_t)t * stride_cells + c;
            lo[idx] = run;
            run += g_ctx.local_counts[idx];
        }
    }
}

static void stage_c_scatter(int32_t tid, int32_t active, int32_t n, const Particle *particles) {
    const int32_t stride_cells = g_ctx.cur_num_cells;
    int32_t *lo = g_ctx.local_offsets + (size_t)tid * stride_cells;
    const int32_t p_begin = (int32_t)(((int64_t)tid * n) / active);
    const int32_t p_end = (int32_t)(((int64_t)(tid + 1) * n) / active);

    const double *in_x = g_ctx.in_x, *in_y = g_ctx.in_y, *in_z = g_ctx.in_z;
    const int32_t *in_cid = g_ctx.in_cid;
    double *px = g_ctx.px, *py = g_ctx.py, *pz = g_ctx.pz;
    double *pmass = g_ctx.pmass, *pcharge = g_ctx.pcharge;
    int64_t *pkind = g_ctx.pkind;
    int32_t *orig_idx = g_ctx.orig_idx;

    for (int32_t idx = p_begin; idx < p_end; ++idx) {
        const int32_t cid = in_cid[idx];
        const int32_t m = lo[cid]++;
        px[m] = in_x[idx];
        py[m] = in_y[idx];
        pz[m] = in_z[idx];
        pmass[m] = particles[idx].mass;
        pcharge[m] = particles[idx].charge;
        pkind[m] = (int64_t)particles[idx].kind;
        orig_idx[m] = idx;
    }
}

static void stage_d_tiling(int32_t tid, int32_t active) {
    (void)tid;
    const int32_t num_ne = g_ctx.num_non_empty;
    const double cutoff = g_ctx.cur_cutoff;
    Tile *tiles = g_ctx.tiles;

    int32_t local_tiles = 0;
    if (active <= 1) {
        for (int32_t k = 0; k < num_ne; ++k) {
            const int32_t c = g_ctx.non_empty_cells[k];
            const int32_t s = g_ctx.cell_start[c];
            const int32_t nt = tile_cell_inplace(&g_ctx, c, tiles + s, cutoff);
            local_tiles += nt;
            double mnx=tiles[s].min_x, mxx=tiles[s].max_x;
            double mny=tiles[s].min_y, mxy=tiles[s].max_y;
            double mnz=tiles[s].min_z, mxz=tiles[s].max_z;
            for (int32_t q=1;q<nt;++q){ const Tile*T=&tiles[s+q];
                if(T->min_x<mnx)mnx=T->min_x; if(T->max_x>mxx)mxx=T->max_x;
                if(T->min_y<mny)mny=T->min_y; if(T->max_y>mxy)mxy=T->max_y;
                if(T->min_z<mnz)mnz=T->min_z; if(T->max_z>mxz)mxz=T->max_z; }
            g_ctx.cell_min_x[c]=mnx; g_ctx.cell_max_x[c]=mxx;
            g_ctx.cell_min_y[c]=mny; g_ctx.cell_max_y[c]=mxy;
            g_ctx.cell_min_z[c]=mnz; g_ctx.cell_max_z[c]=mxz;
        }
    } else {
        for (;;) {
            const int32_t base = atomic_fetch_add_explicit(&g_ctx.next_cell_idx, 32, memory_order_relaxed);
            if (base >= num_ne) break;
            int32_t lim = base + 32;
            if (lim > num_ne) lim = num_ne;
            for (int32_t k = base; k < lim; ++k) {
                const int32_t c = g_ctx.non_empty_cells[k];
                const int32_t s = g_ctx.cell_start[c];
                const int32_t nt = tile_cell_inplace(&g_ctx, c, tiles + s, cutoff);
                local_tiles += nt;
                double mnx=tiles[s].min_x, mxx=tiles[s].max_x;
                double mny=tiles[s].min_y, mxy=tiles[s].max_y;
                double mnz=tiles[s].min_z, mxz=tiles[s].max_z;
                for (int32_t q=1;q<nt;++q){ const Tile*T=&tiles[s+q];
                    if(T->min_x<mnx)mnx=T->min_x; if(T->max_x>mxx)mxx=T->max_x;
                    if(T->min_y<mny)mny=T->min_y; if(T->max_y>mxy)mxy=T->max_y;
                    if(T->min_z<mnz)mnz=T->min_z; if(T->max_z>mxz)mxz=T->max_z; }
                g_ctx.cell_min_x[c]=mnx; g_ctx.cell_max_x[c]=mxx;
                g_ctx.cell_min_y[c]=mny; g_ctx.cell_max_y[c]=mxy;
                g_ctx.cell_min_z[c]=mnz; g_ctx.cell_max_z[c]=mxz;
            }
        }
    }
    /* 线程局部累加，避免共享原子争用 */
    g_ctx.workers[tid].num_tiles_local = local_tiles;
}

static void stage_e_neighbors(int32_t tid, int32_t active) {
    ThreadWorkspace *w = &g_ctx.workers[tid];
    w->num_nb = 0;
    w->num_local_work = 0;

    const int32_t G = g_ctx.cur_G;
    const double L = g_ctx.cur_L;
    const double cutoff2 = g_ctx.cur_cutoff2;
    const double inside_lim = cutoff2 * (1.0 - 1e-9);
    const int32_t num_ne = g_ctx.num_non_empty;

    int32_t single_pos = 0;
    int32_t agg_tile_base = -1, agg_tile_end = 0, agg_particles = 0;
    for (;;) {
        int32_t base, lim;
        if (active <= 1) {
            if (single_pos >= num_ne) break;
            base = single_pos;
            lim = single_pos + 1;
            single_pos = lim;
        } else {
            base = atomic_fetch_add_explicit(&g_ctx.next_nb_cell_idx, 32, memory_order_relaxed);
            if (base >= num_ne) break;
            lim = base + 32;
            if (lim > num_ne) lim = num_ne;
        }

        for (int32_t ci = base; ci < lim; ++ci) {
            const int32_t c1 = g_ctx.non_empty_cells[ci];
            const int32_t cx = c1 % G;
            const int32_t cy = (c1 / G) % G;
            const int32_t cz = c1 / (G * G);
            const int32_t t1s = g_ctx.cell_tile_start[c1];
            const int32_t t1e = g_ctx.cell_tile_end[c1];

            for (int32_t u = t1s; u < t1e; ++u) {
                Tile *tu = &g_ctx.tiles[u];
                const int32_t nb_begin = w->num_nb;
                const int32_t nb_u = tu->end - tu->start;
                const double ux0 = tu->min_x, ux1 = tu->max_x;
                const double uy0 = tu->min_y, uy1 = tu->max_y;
                const double uz0 = tu->min_z, uz1 = tu->max_z;

                /* 同 cell 后续兄弟 Tile */
                for (int32_t v = u + 1; v < t1e; ++v) {
                    const Tile *tv = &g_ctx.tiles[v];
                    const double bx0 = tv->min_x, bx1 = tv->max_x;
                    const double by0 = tv->min_y, by1 = tv->max_y;
                    const double bz0 = tv->min_z, bz1 = tv->max_z;
                    if (aabb_min_sqdist(ux0, ux1, uy0, uy1, uz0, uz1,
                                        bx0, bx1, by0, by1, bz0, bz1) >= cutoff2) continue;
                    ensure_ws_nb(w, w->num_nb + 1);
                    NeighborTile *nb = &w->nb_pool[w->num_nb++];
                    nb->j_start = tv->start;
                    nb->j_end = tv->end;
                    nb->all_inside = (aabb_max_sqdist(ux0, ux1, uy0, uy1, uz0, uz1,
                                                      bx0, bx1, by0, by1, bz0, bz1) < inside_lim) ? 1 : 0;
                    nb->shift_x = 0.0; nb->shift_y = 0.0; nb->shift_z = 0.0;
                    nb->s_min_x = bx0; nb->s_max_x = bx1;
                    nb->s_min_y = by0; nb->s_max_y = by1;
                    nb->s_min_z = bz0; nb->s_max_z = bz1;
                }

                /* 13 个半壳邻居 cell */
                const double cmnx = g_ctx.cell_min_x[c1], cmxx = g_ctx.cell_max_x[c1];
                const double cmny = g_ctx.cell_min_y[c1], cmxy = g_ctx.cell_max_y[c1];
                const double cmnz = g_ctx.cell_min_z[c1], cmxz = g_ctx.cell_max_z[c1];
                for (int32_t d = 0; d < 13; ++d) {
                    int32_t nx = cx + HALF_SHELL[d][0];
                    double shift_x = 0.0;
                    if (nx < 0) { nx += G; shift_x = -L; }
                    else if (nx >= G) { nx -= G; shift_x = L; }
                    int32_t ny = cy + HALF_SHELL[d][1];
                    double shift_y = 0.0;
                    if (ny < 0) { ny += G; shift_y = -L; }
                    else if (ny >= G) { ny -= G; shift_y = L; }
                    int32_t nz = cz + HALF_SHELL[d][2];
                    double shift_z = 0.0;
                    if (nz < 0) { nz += G; shift_z = -L; }
                    else if (nz >= G) { nz -= G; shift_z = L; }
                    const int32_t c2 = (nz * G + ny) * G + nx;
                    const int32_t t2s = g_ctx.cell_tile_start[c2];
                    const int32_t t2e = g_ctx.cell_tile_end[c2];
                    if (t2s == t2e) continue;
                    /* cell 级粗筛：多 tile cell 才有收益（单 tile 直接查 tile） */
                    if ((t2e - t2s) > 1 &&
                        aabb_min_sqdist(cmnx, cmxx, cmny, cmxy, cmnz, cmxz,
                                        g_ctx.cell_min_x[c2] + shift_x, g_ctx.cell_max_x[c2] + shift_x,
                                        g_ctx.cell_min_y[c2] + shift_y, g_ctx.cell_max_y[c2] + shift_y,
                                        g_ctx.cell_min_z[c2] + shift_z, g_ctx.cell_max_z[c2] + shift_z) >= cutoff2) continue;
                    for (int32_t v = t2s; v < t2e; ++v) {
                        const Tile *tv = &g_ctx.tiles[v];
                        const double bx0 = tv->min_x + shift_x, bx1 = tv->max_x + shift_x;
                        const double by0 = tv->min_y + shift_y, by1 = tv->max_y + shift_y;
                        const double bz0 = tv->min_z + shift_z, bz1 = tv->max_z + shift_z;
                        if (aabb_min_sqdist(ux0, ux1, uy0, uy1, uz0, uz1,
                                            bx0, bx1, by0, by1, bz0, bz1) >= cutoff2) continue;
                        ensure_ws_nb(w, w->num_nb + 1);
                        NeighborTile *nb = &w->nb_pool[w->num_nb++];
                        nb->j_start = tv->start;
                        nb->j_end = tv->end;
                        nb->all_inside = (aabb_max_sqdist(ux0, ux1, uy0, uy1, uz0, uz1,
                                                          bx0, bx1, by0, by1, bz0, bz1) < inside_lim) ? 1 : 0;
                        nb->shift_x = shift_x; nb->shift_y = shift_y; nb->shift_z = shift_z;
                        nb->s_min_x = bx0; nb->s_max_x = bx1;
                        nb->s_min_y = by0; nb->s_max_y = by1;
                        nb->s_min_z = bz0; nb->s_max_z = bz1;
                    }
                }

                const int32_t nb_finish = w->num_nb;
                tu->nb_owner_tid = tid;
                tu->nb_start = nb_begin;
                tu->nb_end = nb_finish;

                /* 成本感知 WorkItem 切分 + 小 tile 聚合 */
                int32_t J = nb_u >> 1;
                for (int32_t p = nb_begin; p < nb_finish; ++p) {
                    J += w->nb_pool[p].j_end - w->nb_pool[p].j_start;
                }
                int32_t chunk = (J > 0) ? (int32_t)(WORK_LOAD_TARGET / J) : nb_u;
                if (chunk < 4) chunk = 4;
                if (chunk > 32) chunk = 32;

                if (nb_u <= chunk && (agg_tile_base < 0 || (u == agg_tile_end && (u - agg_tile_base) < 16))) {
                    /* 可聚合：延展当前聚合 workitem */
                    if (agg_tile_base < 0) agg_tile_base = u;
                    agg_tile_end = u + 1;
                    agg_particles += nb_u;
                    if (agg_particles >= 32) {
                        ensure_ws_work(w, w->num_local_work + 1);
                        WorkItem *it = &w->local_work[w->num_local_work++];
                        it->tile_id = agg_tile_base;
                        it->tile_end = agg_tile_end;
                        it->i_begin = 0;
                        it->i_end = 0;
                        agg_tile_base = -1; agg_particles = 0; agg_tile_end = 0;
                    }
                } else {
                    if (agg_tile_base >= 0) {
                        ensure_ws_work(w, w->num_local_work + 1);
                        WorkItem *it = &w->local_work[w->num_local_work++];
                        it->tile_id = agg_tile_base;
                        it->tile_end = agg_tile_end;
                        it->i_begin = 0;
                        it->i_end = 0;
                        agg_tile_base = -1; agg_particles = 0; agg_tile_end = 0;
                    }
                    ensure_ws_work(w, w->num_local_work + (nb_u + chunk - 1) / chunk + 1);
                    for (int32_t s = tu->start; s < tu->end; s += chunk) {
                        int32_t e = s + chunk;
                        if (e > tu->end) e = tu->end;
                        WorkItem *it = &w->local_work[w->num_local_work++];
                        it->tile_id = u;
                        it->tile_end = u + 1;
                        it->i_begin = s;
                        it->i_end = e;
                    }
                }
            }
        }
    }
    if (agg_tile_base >= 0) {
        ensure_ws_work(w, w->num_local_work + 1);
        WorkItem *it = &w->local_work[w->num_local_work++];
        it->tile_id = agg_tile_base;
        it->tile_end = agg_tile_end;
        it->i_begin = 0;
        it->i_end = 0;
    }
}

static void merge_work_items(int32_t active) {
    int32_t total = 0;
    {
        int32_t nt = 0;
        for (int32_t t = 0; t < active; ++t) nt += g_ctx.workers[t].num_tiles_local;
        g_ctx.num_tiles = nt;
    }
    int32_t offs[MAX_THREADS];
    for (int32_t t = 0; t < active; ++t) {
        offs[t] = total;
        total += g_ctx.workers[t].num_local_work;
    }
    ensure_work(total);
    for (int32_t t = 0; t < active; ++t) {
        const int32_t cnt = g_ctx.workers[t].num_local_work;
        if (cnt > 0) {
            memcpy(g_ctx.work_items + offs[t], g_ctx.workers[t].local_work,
                   (size_t)cnt * sizeof(WorkItem));
        }
    }
    g_ctx.cur_num_work = total;
    atomic_store_explicit(&g_ctx.next_work_idx, 0, memory_order_relaxed);
}

/* 统一并行入口：主线程 (tid=0) 与工作线程 (tid=1..active-1) 执行同一套流水线 */
static void execute_pipeline(int32_t tid, int32_t active) {
    const int32_t n = g_ctx.cur_n;
    const Particle *particles = (const Particle *)g_ctx.cur_particles;
    const int32_t num_blocks = (n + BLOCK_SIZE - 1) >> BLOCK_SHIFT;

    stage_a_normalize(tid, active, n, particles);
    phase_barrier_wait(active);

    stage_b_prefix(tid, active);
    phase_barrier_wait(active);

    stage_c_scatter(tid, active, n, particles);
    phase_barrier_wait(active);

    stage_d_tiling(tid, active);
    phase_barrier_wait(active);

    stage_e_neighbors(tid, active);
    phase_barrier_wait(active);

    if (tid == 0) {
        merge_work_items(active);
    }
    phase_barrier_wait(active);

    /* ---- Phase 1 ---- */
    ThreadWorkspace *w = &g_ctx.workers[tid];
    memset(w->dirty, 0, (size_t)num_blocks);
    w->energy = 0.0;

    const int32_t num_work = g_ctx.cur_num_work;
    for (;;) {
        const int32_t wi = atomic_fetch_add_explicit(&g_ctx.next_work_idx, 8, memory_order_relaxed);
        if (wi >= num_work) break;
        int32_t lim = wi + 8;
        if (lim > num_work) lim = num_work;
        for (int32_t q = wi; q < lim; ++q) {
            process_work_item(&g_ctx, w, q);
        }
    }
    (void)0;

    phase_barrier_wait(active);
    /* ---- Phase 2 ---- */
    phase2_reduce(tid, active, num_blocks, g_ctx.cur_out_forces);
}

/* ===================================================================== */
/* 线程池                                                                 */
/* ===================================================================== */

static void *worker_main(void *arg) {
    const int32_t tid = *(const int32_t *)arg;
    uint32_t seen_gen = 0;

    for (;;) {
        /* 用户态自旋，无锁检测任务发布 */
        int32_t spins = 0;
        while (atomic_load_explicit(&g_ctx.active_gen, memory_order_acquire) == seen_gen) {
            if (spins < SPIN_LIMIT) {
                ++spins;
                cpu_relax();
            } else {
                pthread_mutex_lock(&g_ctx.pool_mtx);
                if (atomic_load_explicit(&g_ctx.active_gen, memory_order_acquire) == seen_gen) {
                    g_ctx.sleeping_count++;
                    while (atomic_load_explicit(&g_ctx.active_gen, memory_order_acquire) == seen_gen) {
                        pthread_cond_wait(&g_ctx.cond_start, &g_ctx.pool_mtx);
                    }
                    g_ctx.sleeping_count--;
                }
                pthread_mutex_unlock(&g_ctx.pool_mtx);
                spins = 0;
            }
        }
        seen_gen = atomic_load_explicit(&g_ctx.active_gen, memory_order_acquire);
        const int32_t active = g_ctx.active_threads;

        execute_pipeline(tid, active);

        atomic_fetch_add_explicit(&g_ctx.finished_workers, 1, memory_order_acq_rel);
    }
    return NULL;
}

/* ===================================================================== */
/* 全局上下文初始化                                                        */
/* ===================================================================== */

static void ctx_init(void) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > MAX_THREADS) ncpu = MAX_THREADS;
    g_ctx.num_threads = (int32_t)ncpu;

    pthread_mutex_init(&g_ctx.pool_mtx, NULL);
    pthread_cond_init(&g_ctx.cond_start, NULL);
    atomic_store(&g_ctx.active_gen, 0);
    atomic_store(&g_ctx.finished_workers, 0);
    atomic_store(&g_ctx.next_work_idx, 0);
    atomic_store(&g_ctx.next_cell_idx, 0);
    atomic_store(&g_ctx.next_nb_cell_idx, 0);
    atomic_store(&g_ctx.barrier_count, 0);
    atomic_store(&g_ctx.barrier_gen, 0);
    g_ctx.sleeping_count = 0;

    const int32_t target = g_ctx.num_threads;
    g_ctx.workers[0].tid = 0;
    for (int32_t t = 1; t < target; ++t) {
        g_ctx.worker_tid[t] = t;
        g_ctx.workers[t].tid = t;
    }
    g_ctx.num_threads = 1;
    int32_t spawned = 0;
    for (int32_t t = 1; t < target; ++t) {
        if (pthread_create(&g_ctx.threads[t], NULL, worker_main, &g_ctx.worker_tid[t]) != 0) {
            break;
        }
        spawned = t;
    }
    g_ctx.num_threads = spawned + 1;
}

/* ===================================================================== */
/* API 入口                                                               */
/* ===================================================================== */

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
    int32_t G = (int32_t)(L / (cutoff * (1.0 + 1e-12)));
    if (G > MAX_GRID_DIM) G = MAX_GRID_DIM;

    /* 阶段 0：小规模 / 超大截断半径快速路径 */
    if (n <= 96 || G < 2) {
        return direct_all_pairs(n, particles, params, out_forces);
    }

    pthread_mutex_lock(&g_api_mtx);
    pthread_once(&g_init_once, ctx_init);

    const int32_t num_blocks = (n + BLOCK_SIZE - 1) >> BLOCK_SHIFT;
    ensure_force_buffers(num_blocks << BLOCK_SHIFT);
    ensure_particle_buffers(n);
    ensure_in_buffers(n);
    ensure_cell_buffers(G * G * G);
    ensure_tiles(n);

    /* 快照参数 */
    g_ctx.cur_n = n;
    g_ctx.cur_G = G;
    g_ctx.cur_num_cells = G * G * G;
    g_ctx.cur_L = L;
    g_ctx.cur_cutoff = cutoff;
    g_ctx.cur_cutoff2 = cutoff * cutoff;
    g_ctx.cur_inv_rc2 = 1.0 / g_ctx.cur_cutoff2;
    g_ctx.cur_four_inv_rc2 = 4.0 * g_ctx.cur_inv_rc2;
    g_ctx.cur_eps2 = params->eps2;
    g_ctx.cur_k_rep = params->k_rep;
    g_ctx.cur_k_att = params->k_att;
    g_ctx.cur_out_forces = out_forces;
    g_ctx.cur_particles = particles;

    atomic_store_explicit(&g_ctx.next_cell_idx, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ctx.next_nb_cell_idx, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ctx.next_work_idx, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ctx.barrier_count, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ctx.finished_workers, 0, memory_order_relaxed);

    const int32_t active = (n > 512) ? g_ctx.num_threads : 1;

    double total_energy = 0.0;

    if (active == 1) {
        execute_pipeline(0, 1);
        total_energy = g_ctx.workers[0].energy;
        pthread_mutex_unlock(&g_api_mtx);
        return total_energy;
    }

    g_ctx.active_threads = active;
    pthread_mutex_lock(&g_ctx.pool_mtx);
    atomic_fetch_add_explicit(&g_ctx.active_gen, 1U, memory_order_release);
    if (g_ctx.sleeping_count > 0) {
        pthread_cond_broadcast(&g_ctx.cond_start);
    }
    pthread_mutex_unlock(&g_ctx.pool_mtx);

    execute_pipeline(0, active);

    /* 主线程自旋等待所有工作线程完成最后阶段 */
    while (atomic_load_explicit(&g_ctx.finished_workers, memory_order_acquire)
           < active - 1) {
        cpu_relax();
    }

    for (int32_t t = 0; t < active; ++t) total_energy += g_ctx.workers[t].energy;
    pthread_mutex_unlock(&g_api_mtx);
    return total_energy;
}
