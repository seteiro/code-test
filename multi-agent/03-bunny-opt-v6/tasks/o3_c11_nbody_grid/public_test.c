#include "contract.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;

static uint64_t rng_next(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 2685821657736338717ULL;
}

static double rng_uniform(void) {
    return (double)(rng_next() >> 11) * (1.0 / 9007199254740992.0);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static double ref_compute(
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

static int approx_eq(double got, double want, double rel_tol, double abs_tol) {
    if (isnan(got) || isinf(got)) return 0;
    double diff = fabs(got - want);
    return diff <= fmax(abs_tol, rel_tol * fabs(want));
}

static int test_edge_cases(void) {
    SimParams sp = { .box_len = 10.0, .cutoff = 2.5, .eps2 = 0.08, .k_rep = 1.7, .k_att = 0.9 };

    // N = 0
    double e0 = compute_short_range_forces(0, NULL, &sp, NULL);
    if (e0 != 0.0) {
        fprintf(stderr, "FAIL: N=0 energy=%.12g\n", e0);
        return 0;
    }

    // N = 1 with pre-poisoned out_forces
    Particle p1[1] = { { 1.0, 2.0, 3.0, 1.5, -0.5, 1 } };
    Force3D f1[1] = { { NAN, NAN, NAN } };
    double e1 = compute_short_range_forces(1, p1, &sp, f1);
    if (e1 != 0.0 || f1[0].fx != 0.0 || f1[0].fy != 0.0 || f1[0].fz != 0.0) {
        fprintf(stderr, "FAIL: N=1 did not zero forces/energy\n");
        return 0;
    }

    // N = 2 across periodic boundary x=0.05 and x=9.95
    Particle p2[2] = {
        { 0.05, 0.02, 9.98, 1.3,  0.8, 2 },
        { 9.95, 9.97, 0.04, 0.9, -0.6, 2 }
    };
    Force3D f2[2] = { { 999.0, 999.0, 999.0 }, { -999.0, -999.0, -999.0 } };
    Force3D r2[2];
    double got_e = compute_short_range_forces(2, p2, &sp, f2);
    double ref_e = ref_compute(2, p2, &sp, r2);
    if (!approx_eq(got_e, ref_e, 1e-9, 1e-10)) {
        fprintf(stderr, "FAIL: N=2 periodic energy got=%.12g ref=%.12g\n", got_e, ref_e);
        return 0;
    }
    for (int i = 0; i < 2; ++i) {
        if (!approx_eq(f2[i].fx, r2[i].fx, 1e-9, 1e-10) ||
            !approx_eq(f2[i].fy, r2[i].fy, 1e-9, 1e-10) ||
            !approx_eq(f2[i].fz, r2[i].fz, 1e-9, 1e-10)) {
            fprintf(stderr, "FAIL: N=2 periodic force mismatch at %d\n", i);
            return 0;
        }
    }

    return 1;
}

static int test_finite_difference(void) {
    const int32_t n = 32;
    SimParams sp = { .box_len = 12.0, .cutoff = 3.0, .eps2 = 0.12, .k_rep = 1.4, .k_att = 1.1 };
    Particle p[32];
    Force3D f[32];
    Force3D tmp[32];
    rng_state = 0x123456789abcdef0ULL;
    for (int32_t i = 0; i < n; ++i) {
        p[i].x = rng_uniform() * sp.box_len;
        p[i].y = rng_uniform() * sp.box_len;
        p[i].z = rng_uniform() * sp.box_len;
        p[i].mass = 0.5 + 1.5 * rng_uniform();
        p[i].charge = -1.0 + 2.0 * rng_uniform();
        p[i].kind = (int32_t)(rng_next() % 4);
    }

    compute_short_range_forces(n, p, &sp, f);

    const double h = 1e-6;
    for (int32_t i = 0; i < 8; ++i) {
        double orig_x = p[i].x;
        p[i].x = fmod(orig_x + h + sp.box_len, sp.box_len);
        double ep = compute_short_range_forces(n, p, &sp, tmp);
        p[i].x = fmod(orig_x - h + sp.box_len, sp.box_len);
        double em = compute_short_range_forces(n, p, &sp, tmp);
        p[i].x = orig_x;
        double fd_fx = -(ep - em) / (2.0 * h);
        if (!approx_eq(f[i].fx, fd_fx, 1e-5, 1e-5)) {
            fprintf(stderr, "FAIL: FD check i=%d analytic=%.10g fd=%.10g\n", i, f[i].fx, fd_fx);
            return 0;
        }
    }
    return 1;
}

static int test_random_compare(void) {
    const int32_t n = 400;
    SimParams sp = { .box_len = 24.0, .cutoff = 3.2, .eps2 = 0.06, .k_rep = 2.1, .k_att = 1.3 };
    Particle *p = (Particle *)malloc((size_t)n * sizeof(Particle));
    Force3D *got = (Force3D *)malloc((size_t)n * sizeof(Force3D));
    Force3D *ref = (Force3D *)malloc((size_t)n * sizeof(Force3D));
    if (!p || !got || !ref) return 0;

    rng_state = 0xfeedfacecafebeefULL;
    for (int32_t i = 0; i < n; ++i) {
        p[i].x = rng_uniform() * sp.box_len;
        p[i].y = rng_uniform() * sp.box_len;
        p[i].z = rng_uniform() * sp.box_len;
        p[i].mass = 0.4 + 2.0 * rng_uniform();
        p[i].charge = -1.5 + 3.0 * rng_uniform();
        p[i].kind = (int32_t)(rng_next() % 3);
        got[i].fx = NAN;
        got[i].fy = NAN;
        got[i].fz = NAN;
    }

    double got_e = compute_short_range_forces(n, p, &sp, got);
    double ref_e = ref_compute(n, p, &sp, ref);

    int ok = 1;
    if (!approx_eq(got_e, ref_e, 1e-5, 1e-6)) {
        fprintf(stderr, "FAIL: N=400 energy got=%.12g ref=%.12g\n", got_e, ref_e);
        ok = 0;
    }
    double sum_fx = 0.0, sum_fy = 0.0, sum_fz = 0.0;
    for (int32_t i = 0; i < n && ok; ++i) {
        sum_fx += got[i].fx;
        sum_fy += got[i].fy;
        sum_fz += got[i].fz;
        if (!approx_eq(got[i].fx, ref[i].fx, 1e-5, 1e-6) ||
            !approx_eq(got[i].fy, ref[i].fy, 1e-5, 1e-6) ||
            !approx_eq(got[i].fz, ref[i].fz, 1e-5, 1e-6)) {
            fprintf(stderr, "FAIL: N=400 force mismatch at i=%d\n", i);
            ok = 0;
        }
    }
    if (ok && (fabs(sum_fx) > 1e-5 || fabs(sum_fy) > 1e-5 || fabs(sum_fz) > 1e-5)) {
        fprintf(stderr, "FAIL: momentum conservation violated: (%.3e, %.3e, %.3e)\n",
                sum_fx, sum_fy, sum_fz);
        ok = 0;
    }

    free(p);
    free(got);
    free(ref);
    return ok;
}

static int test_smoke_timing(void) {
    const int32_t n = 4000;
    SimParams sp = { .box_len = 36.0, .cutoff = 2.8, .eps2 = 0.05, .k_rep = 1.8, .k_att = 1.2 };
    Particle *p = (Particle *)malloc((size_t)n * sizeof(Particle));
    Force3D *f = (Force3D *)malloc((size_t)n * sizeof(Force3D));
    if (!p || !f) return 0;

    rng_state = 0x55aa55aa11223344ULL;
    for (int32_t i = 0; i < n; ++i) {
        p[i].x = rng_uniform() * sp.box_len;
        p[i].y = rng_uniform() * sp.box_len;
        p[i].z = rng_uniform() * sp.box_len;
        p[i].mass = 0.5 + 1.5 * rng_uniform();
        p[i].charge = -1.0 + 2.0 * rng_uniform();
        p[i].kind = (int32_t)(rng_next() % 5);
    }

    double t0 = now_ms();
    double e = compute_short_range_forces(n, p, &sp, f);
    double t1 = now_ms();

    printf("smoke_n4000: energy=%.6f elapsed_ms=%.3f\n", e, t1 - t0);
    free(p);
    free(f);
    return !isnan(e) && !isinf(e);
}

int main(void) {
    if (!test_edge_cases()) return 1;
    if (!test_finite_difference()) return 1;
    if (!test_random_compare()) return 1;
    if (!test_smoke_timing()) return 1;
    printf("PUBLIC_CHECK_OK\n");
    return 0;
}
