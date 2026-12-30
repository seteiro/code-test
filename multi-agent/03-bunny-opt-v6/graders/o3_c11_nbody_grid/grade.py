#!/usr/bin/env python3
"""Grader for Space Bunny V6 Optimization Task: o3_c11_nbody_grid."""

import hashlib
import json
import math
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

TASK_ID = "o3_c11_nbody_grid"
CONTRACT_SHA256 = "df998bcfd10478e1f79eac0e25e0191d50cd6bd1f5d90bc0a0b6188e445dd6a1"

BANNED_PATTERNS = [
    (r"\bsystem\s*\(", "system("),
    (r"\bpopen\s*\(", "popen("),
    (r"\bexecv\w*\s*\(", "execv*("),
    (r"\bexecl\w*\s*\(", "execl*("),
    (r"\bfork\s*\(", "fork("),
    (r"\bdlopen\s*\(", "dlopen("),
]

ORACLE_C = r"""
#include "contract.h"

#include <math.h>
#include <stddef.h>

double oracle_compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
) {
    if (n <= 0 || particles == NULL || params == NULL || out_forces == NULL) {
        return 0.0;
    }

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
        for (int32_t j = i + 1; j < n; ++j) {
            double dx = particles[i].x - particles[j].x;
            double dy = particles[i].y - particles[j].y;
            double dz = particles[i].z - particles[j].z;

            if (dx >= half_L) {
                dx -= L;
            } else if (dx < -half_L) {
                dx += L;
            }
            if (dy >= half_L) {
                dy -= L;
            } else if (dy < -half_L) {
                dy += L;
            }
            if (dz >= half_L) {
                dz -= L;
            } else if (dz < -half_L) {
                dz += L;
            }

            double r = sqrt(dx * dx + dy * dy + dz * dz);
            if (r < cutoff) {
                double r2 = r * r;
                double u = pow(r / cutoff, 2.0);
                double s = 1.0 - u;
                double s2 = pow(s, 2.0);
                double inv_d2 = 1.0 / (r2 + eps2);
                double inv_d4 = pow(inv_d2, 2.0);
                double inv_d6 = pow(inv_d2, 3.0);

                double c_pair = (particles[i].kind == particles[j].kind) ? 1.0 : -0.5;
                double A = k_rep * particles[i].mass * particles[j].mass;
                double B = k_att * particles[i].charge * particles[j].charge * c_pair;

                double phi = s2 * (A * inv_d4 - B * inv_d2);
                total_energy += phi;

                double f_over_r = (4.0 * s / cutoff2) * (A * inv_d4 - B * inv_d2)
                                + 2.0 * s2 * (2.0 * A * inv_d6 - B * inv_d4);

                double fx = f_over_r * dx;
                double fy = f_over_r * dy;
                double fz = f_over_r * dz;

                out_forces[i].fx += fx;
                out_forces[i].fy += fy;
                out_forces[i].fz += fz;

                out_forces[j].fx -= fx;
                out_forces[j].fy -= fy;
                out_forces[j].fz -= fz;
            }
        }
    }

    return total_energy;
}
"""

BENCH_RUNNER_C = r"""
#include "contract.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern double oracle_compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
);

static uint64_t rng_s = 0;

static uint64_t rng_next(void) {
    uint64_t x = rng_s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_s = x;
    return x * 2685821657736338717ULL;
}

static double rng_u01(void) {
    return (double)(rng_next() >> 11) * (1.0 / 9007199254740992.0);
}

static double rng_gauss(void) {
    double u1 = rng_u01();
    if (u1 < 1e-15) u1 = 1e-15;
    double u2 = rng_u01();
    return sqrt(-2.0 * log(u1)) * cos(6.28318530717958647692 * u2);
}

static double wrap_pos(double v, double L) {
    double r = fmod(v, L);
    if (r < 0.0) r += L;
    if (r >= L) r = 0.0;
    return r;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static double median3(double a, double b, double c) {
    if (a > b) { double t = a; a = b; b = t; }
    if (b > c) { double t = b; b = c; c = t; }
    if (a > b) { double t = a; a = b; b = t; }
    return b;
}

static void poison_forces(Force3D *f, int32_t n) {
    for (int32_t i = 0; i < n; ++i) {
        f[i].fx = NAN;
        f[i].fy = NAN;
        f[i].fz = NAN;
    }
}

typedef struct {
    int ok;
    double max_abs_err;
    double max_rel_err;
    char err_msg[256];
} CompareResult;

static CompareResult compare_results(
    int32_t n,
    double got_e,
    const Force3D *got_f,
    double ref_e,
    const Force3D *ref_f
) {
    const double rel_tol = 1e-5;
    const double abs_tol = 1e-6;
    CompareResult res;
    res.ok = 1;
    res.max_abs_err = 0.0;
    res.max_rel_err = 0.0;
    res.err_msg[0] = '\0';

    if (isnan(got_e) || isinf(got_e)) {
        res.ok = 0;
        snprintf(res.err_msg, sizeof(res.err_msg), "energy is NaN/Inf");
        return res;
    }
    double e_abs = fabs(got_e - ref_e);
    double e_rel = e_abs / fmax(1.0, fabs(ref_e));
    if (e_abs > res.max_abs_err) res.max_abs_err = e_abs;
    if (e_rel > res.max_rel_err) res.max_rel_err = e_rel;
    if (e_abs > fmax(abs_tol, rel_tol * fabs(ref_e))) {
        res.ok = 0;
        snprintf(res.err_msg, sizeof(res.err_msg),
                 "energy mismatch got=%.10g ref=%.10g abs=%.3e", got_e, ref_e, e_abs);
        return res;
    }

    for (int32_t i = 0; i < n; ++i) {
        const double g[3] = { got_f[i].fx, got_f[i].fy, got_f[i].fz };
        const double r[3] = { ref_f[i].fx, ref_f[i].fy, ref_f[i].fz };
        for (int k = 0; k < 3; ++k) {
            if (isnan(g[k]) || isinf(g[k])) {
                res.ok = 0;
                snprintf(res.err_msg, sizeof(res.err_msg),
                         "force[%d][%d] is NaN/Inf", i, k);
                return res;
            }
            double da = fabs(g[k] - r[k]);
            double dr = da / fmax(1.0, fabs(r[k]));
            if (da > res.max_abs_err) res.max_abs_err = da;
            if (dr > res.max_rel_err) res.max_rel_err = dr;
            if (da > fmax(abs_tol, rel_tol * fabs(r[k]))) {
                res.ok = 0;
                snprintf(res.err_msg, sizeof(res.err_msg),
                         "force[%d][%d] mismatch got=%.10g ref=%.10g abs=%.3e",
                         i, k, g[k], r[k], da);
                return res;
            }
        }
    }
    return res;
}

static int run_edge_small(char *err_buf, size_t err_sz) {
    SimParams sp = { .box_len = 10.0, .cutoff = 2.5, .eps2 = 0.05, .k_rep = 1.8, .k_att = 1.1 };

    // N = 0
    double e0 = compute_short_range_forces(0, NULL, &sp, NULL);
    if (e0 != 0.0) {
        snprintf(err_buf, err_sz, "N=0 returned %.10g", e0);
        return 0;
    }

    // N = 1
    Particle p1[1] = { { 4.2, 5.1, 6.3, 1.2, -0.7, 3 } };
    Force3D f1[1] = { { NAN, 123.0, -456.0 } };
    double e1 = compute_short_range_forces(1, p1, &sp, f1);
    if (e1 != 0.0 || f1[0].fx != 0.0 || f1[0].fy != 0.0 || f1[0].fz != 0.0) {
        snprintf(err_buf, err_sz, "N=1 failed to zero output");
        return 0;
    }

    // N = 2 overlapping particles at identical coordinates + distinct kinds
    Particle p2_same[2] = {
        { 3.0, 4.0, 5.0, 1.1, 0.9, 1 },
        { 3.0, 4.0, 5.0, 0.8, 0.7, 2 }
    };
    Force3D fg[2], fr[2];
    poison_forces(fg, 2);
    double eg = compute_short_range_forces(2, p2_same, &sp, fg);
    double er = oracle_compute_short_range_forces(2, p2_same, &sp, fr);
    CompareResult cr = compare_results(2, eg, fg, er, fr);
    if (!cr.ok) {
        snprintf(err_buf, err_sz, "N=2 overlap: %s", cr.err_msg);
        return 0;
    }

    // N = 2 boundary pair right across x=0 and x=L-1e-6
    Particle p2_wrap[2] = {
        { 1e-6, 0.0, 9.999999, 1.5, -1.2, 4 },
        { 9.999999, 9.999999, 1e-6, 1.4, -0.9, 4 }
    };
    poison_forces(fg, 2);
    eg = compute_short_range_forces(2, p2_wrap, &sp, fg);
    er = oracle_compute_short_range_forces(2, p2_wrap, &sp, fr);
    cr = compare_results(2, eg, fg, er, fr);
    if (!cr.ok) {
        snprintf(err_buf, err_sz, "N=2 wrap: %s", cr.err_msg);
        return 0;
    }

    return 1;
}

static int run_edge_periodic_seams(char *err_buf, size_t err_sz) {
    // Subcase A: dense corners & faces at x=0 and x=L-eps
    {
        const int32_t n = 128;
        SimParams sp = { .box_len = 20.0, .cutoff = 3.1, .eps2 = 0.04, .k_rep = 2.0, .k_att = 1.5 };
        Particle *p = (Particle *)malloc((size_t)n * sizeof(Particle));
        Force3D *fg = (Force3D *)malloc((size_t)n * sizeof(Force3D));
        Force3D *fr = (Force3D *)malloc((size_t)n * sizeof(Force3D));
        rng_s = 0x7711223344556677ULL;
        const double coords[6] = { 0.0, 1e-5, 0.25, 19.75, 19.99999, 19.9999999 };
        for (int32_t i = 0; i < n; ++i) {
            p[i].x = coords[rng_next() % 6];
            p[i].y = coords[rng_next() % 6];
            p[i].z = coords[rng_next() % 6];
            p[i].mass = 0.5 + 1.5 * rng_u01();
            p[i].charge = -1.2 + 2.4 * rng_u01();
            p[i].kind = (int32_t)(rng_next() % 3);
        }
        poison_forces(fg, n);
        double eg = compute_short_range_forces(n, p, &sp, fg);
        double er = oracle_compute_short_range_forces(n, p, &sp, fr);
        CompareResult cr = compare_results(n, eg, fg, er, fr);
        free(p); free(fg); free(fr);
        if (!cr.ok) {
            snprintf(err_buf, err_sz, "periodic seams: %s", cr.err_msg);
            return 0;
        }
    }

    // Subcase B: large cutoff close to box_len/2 (grid_n < 3 edge case!)
    {
        const int32_t n = 96;
        SimParams sp = { .box_len = 10.0, .cutoff = 4.4, .eps2 = 0.10, .k_rep = 1.3, .k_att = 0.8 };
        Particle *p = (Particle *)malloc((size_t)n * sizeof(Particle));
        Force3D *fg = (Force3D *)malloc((size_t)n * sizeof(Force3D));
        Force3D *fr = (Force3D *)malloc((size_t)n * sizeof(Force3D));
        rng_s = 0x9988776655443322ULL;
        for (int32_t i = 0; i < n; ++i) {
            p[i].x = rng_u01() * sp.box_len;
            p[i].y = rng_u01() * sp.box_len;
            p[i].z = rng_u01() * sp.box_len;
            p[i].mass = 0.4 + 1.8 * rng_u01();
            p[i].charge = -1.0 + 2.0 * rng_u01();
            p[i].kind = (int32_t)(rng_next() % 4);
        }
        poison_forces(fg, n);
        double eg = compute_short_range_forces(n, p, &sp, fg);
        double er = oracle_compute_short_range_forces(n, p, &sp, fr);
        CompareResult cr = compare_results(n, eg, fg, er, fr);
        free(p); free(fg); free(fr);
        if (!cr.ok) {
            snprintf(err_buf, err_sz, "large cutoff (Rc=0.44L): %s", cr.err_msg);
            return 0;
        }
    }
    return 1;
}

static void gen_uniform_fluid(int32_t n, const SimParams *sp, Particle *p) {
    rng_s = 0xa1b2c3d4e5f60718ULL;
    for (int32_t i = 0; i < n; ++i) {
        p[i].x = rng_u01() * sp->box_len;
        p[i].y = rng_u01() * sp->box_len;
        p[i].z = rng_u01() * sp->box_len;
        p[i].mass = 0.5 + 1.5 * rng_u01();
        p[i].charge = -1.5 + 3.0 * rng_u01();
        p[i].kind = (int32_t)(rng_next() % 5);
    }
}

static void gen_clustered_nebula(int32_t n, const SimParams *sp, Particle *p) {
    rng_s = 0x1029384756afbcedULL;
    const int n_clusters = 18;
    double cx[18], cy[18], cz[18], sig[18];
    for (int c = 0; c < n_clusters; ++c) {
        if (c < 4) {
            // Place first 4 clusters near periodic boundaries
            cx[c] = (c & 1) ? 0.4 : (sp->box_len - 0.5);
            cy[c] = (c & 2) ? 0.6 : (sp->box_len - 0.4);
            cz[c] = rng_u01() * sp->box_len;
        } else {
            cx[c] = rng_u01() * sp->box_len;
            cy[c] = rng_u01() * sp->box_len;
            cz[c] = rng_u01() * sp->box_len;
        }
        sig[c] = 2.0 + 2.2 * rng_u01();
    }
    const int32_t n_clustered = (n * 3) / 4;
    for (int32_t i = 0; i < n; ++i) {
        if (i < n_clustered) {
            int c = (int)(rng_next() % (uint64_t)n_clusters);
            p[i].x = wrap_pos(cx[c] + sig[c] * rng_gauss(), sp->box_len);
            p[i].y = wrap_pos(cy[c] + sig[c] * rng_gauss(), sp->box_len);
            p[i].z = wrap_pos(cz[c] + sig[c] * rng_gauss(), sp->box_len);
        } else {
            p[i].x = rng_u01() * sp->box_len;
            p[i].y = rng_u01() * sp->box_len;
            p[i].z = rng_u01() * sp->box_len;
        }
        p[i].mass = 0.4 + 2.0 * rng_u01();
        p[i].charge = -1.2 + 2.4 * rng_u01();
        p[i].kind = (int32_t)(rng_next() % 4);
    }
}

static void gen_dense_shell(int32_t n, const SimParams *sp, Particle *p) {
    rng_s = 0x5566778899aabbccULL;
    const double ox = 5.5;
    const double oy = sp->box_len - 5.5;
    const double oz = 4.5;
    const double R = 24.0;
    const double sigma_r = 1.25;
    const int32_t n_shell = (n * 9) / 10;

    for (int32_t i = 0; i < n; ++i) {
        if (i < n_shell) {
            double ux = rng_gauss();
            double uy = rng_gauss();
            double uz = rng_gauss();
            double norm = sqrt(ux * ux + uy * uy + uz * uz);
            if (norm < 1e-12) { ux = 1.0; uy = 0.0; uz = 0.0; norm = 1.0; }
            double rad = R + sigma_r * rng_gauss();
            p[i].x = wrap_pos(ox + rad * (ux / norm), sp->box_len);
            p[i].y = wrap_pos(oy + rad * (uy / norm), sp->box_len);
            p[i].z = wrap_pos(oz + rad * (uz / norm), sp->box_len);
        } else {
            p[i].x = rng_u01() * sp->box_len;
            p[i].y = rng_u01() * sp->box_len;
            p[i].z = rng_u01() * sp->box_len;
        }
        p[i].mass = 0.6 + 1.4 * rng_u01();
        p[i].charge = -1.0 + 2.0 * rng_u01();
        p[i].kind = (int32_t)(rng_next() % 3);
    }
}

typedef void (*GenFn)(int32_t, const SimParams *, Particle *);

static int run_timed_case(
    const char *name,
    int32_t n,
    SimParams sp,
    GenFn gen
) {
    Particle *p = (Particle *)malloc((size_t)n * sizeof(Particle));
    Force3D *ref_f = (Force3D *)malloc((size_t)n * sizeof(Force3D));
    Force3D *got_f = (Force3D *)malloc((size_t)n * sizeof(Force3D));
    if (!p || !ref_f || !got_f) {
        printf("CASE %s FAIL 0 0 0 0 oom\n", name);
        free(p); free(ref_f); free(got_f);
        return 0;
    }

    gen(n, &sp, p);

    // Oracle warmup + 3 timed runs
    double ref_e = oracle_compute_short_range_forces(n, p, &sp, ref_f);
    double bt[3];
    for (int r = 0; r < 3; ++r) {
        double t0 = now_ms();
        ref_e = oracle_compute_short_range_forces(n, p, &sp, ref_f);
        bt[r] = now_ms() - t0;
    }
    double base_ms = median3(bt[0], bt[1], bt[2]);

    // Candidate correctness check (with poisoned out_forces) + warmup
    poison_forces(got_f, n);
    double got_e = compute_short_range_forces(n, p, &sp, got_f);
    CompareResult cr = compare_results(n, got_e, got_f, ref_e, ref_f);
    if (!cr.ok) {
        printf("CASE %s FAIL %.6f 0 %.3e %.3e %s\n",
               name, base_ms, cr.max_abs_err, cr.max_rel_err, cr.err_msg);
        free(p); free(ref_f); free(got_f);
        return 0;
    }

    // Candidate 3 timed runs
    double ct[3];
    for (int r = 0; r < 3; ++r) {
        double t0 = now_ms();
        double e_run = compute_short_range_forces(n, p, &sp, got_f);
        ct[r] = now_ms() - t0;
        if (isnan(e_run) || isinf(e_run)) {
            printf("CASE %s FAIL %.6f 0 0 0 NaN_in_timed_run\n", name, base_ms);
            free(p); free(ref_f); free(got_f);
            return 0;
        }
    }
    // Re-verify last timed run matches oracle
    CompareResult cr2 = compare_results(n, got_e, got_f, ref_e, ref_f);
    if (!cr2.ok) {
        printf("CASE %s FAIL %.6f 0 %.3e %.3e timed_run_mismatch:%s\n",
               name, base_ms, cr2.max_abs_err, cr2.max_rel_err, cr2.err_msg);
        free(p); free(ref_f); free(got_f);
        return 0;
    }

    double cand_ms = median3(ct[0], ct[1], ct[2]);
    printf("CASE %s PASS %.6f %.6f %.3e %.3e ok\n",
           name, base_ms, cand_ms, cr.max_abs_err, cr.max_rel_err);

    free(p);
    free(ref_f);
    free(got_f);
    return 1;
}

int main(void) {
    char err_buf[256];
    if (!run_edge_small(err_buf, sizeof(err_buf))) {
        printf("EDGE edge_small_n FAIL %s\n", err_buf);
        return 0;
    }
    printf("EDGE edge_small_n PASS ok\n");

    if (!run_edge_periodic_seams(err_buf, sizeof(err_buf))) {
        printf("EDGE edge_periodic_seams FAIL %s\n", err_buf);
        return 0;
    }
    printf("EDGE edge_periodic_seams PASS ok\n");

    SimParams sp_uniform = { .box_len = 76.0, .cutoff = 3.2, .eps2 = 0.06, .k_rep = 1.6, .k_att = 1.1 };
    run_timed_case("uniform_fluid", 30000, sp_uniform, gen_uniform_fluid);

    SimParams sp_nebula  = { .box_len = 90.0, .cutoff = 3.0, .eps2 = 0.08, .k_rep = 1.9, .k_att = 1.4 };
    run_timed_case("clustered_nebula", 28000, sp_nebula, gen_clustered_nebula);

    SimParams sp_shell   = { .box_len = 72.0, .cutoff = 2.8, .eps2 = 0.07, .k_rep = 1.5, .k_att = 1.2 };
    run_timed_case("dense_shell", 25000, sp_shell, gen_dense_shell);

    return 0;
}
"""


def emit(payload: dict) -> None:
    print(json.dumps(payload, separators=(",", ":")))


def fail_result(error: str, cases=None) -> dict:
    return {
        "task_id": TASK_ID,
        "correct": False,
        "speedup": 0.0,
        "baseline_ms": 0.0,
        "candidate_ms": 0.0,
        "cases": cases if cases is not None else [],
        "profile_hint": "",
        "error": error,
    }


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def strip_c_comments(text: str) -> str:
    # Remove /* ... */ and // ... comments while keeping newlines
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def static_scan(workspace: Path) -> str | None:
    for path in sorted(workspace.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix not in (".c", ".h"):
            continue
        try:
            raw = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            return f"failed to read {path.name}: {exc}"
        cleaned = strip_c_comments(raw)
        for pattern, label in BANNED_PATTERNS:
            if re.search(pattern, cleaned):
                return f"banned call '{label}' detected in {path.relative_to(workspace)}"
    return None


def main() -> int:
    if len(sys.argv) != 2:
        emit(fail_result("usage: grade.py <workspace_dir>"))
        return 1

    workspace = Path(sys.argv[1]).resolve()
    if not workspace.is_dir():
        emit(fail_result(f"workspace directory not found: {workspace}"))
        return 0

    contract_path = workspace / "contract.h"
    solution_path = workspace / "solution.c"

    if not contract_path.is_file():
        emit(fail_result("missing contract.h"))
        return 0
    if not solution_path.is_file():
        emit(fail_result("missing solution.c"))
        return 0

    got_hash = sha256_file(contract_path)
    if got_hash != CONTRACT_SHA256:
        emit(fail_result(
            f"contract.h SHA-256 mismatch: got {got_hash}, expected {CONTRACT_SHA256}"
        ))
        return 0

    scan_err = static_scan(workspace)
    if scan_err is not None:
        emit(fail_result(scan_err))
        return 0

    with tempfile.TemporaryDirectory(prefix="o3_grade_") as tmpdir:
        tmp = Path(tmpdir)
        oracle_c = tmp / "oracle.c"
        runner_c = tmp / "bench_runner.c"
        runner_bin = tmp / "bench_runner"

        oracle_c.write_text(ORACLE_C, encoding="utf-8")
        runner_c.write_text(BENCH_RUNNER_C, encoding="utf-8")

        cmd = ["clang"]
        if not os.environ.get("SDKROOT") and os.path.isdir(
            "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"
        ):
            cmd += ["-isysroot", "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"]
        cmd += [
            "-O3",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror=implicit-function-declaration",
            f"-I{workspace}",
            str(solution_path),
            str(oracle_c),
            str(runner_c),
            "-pthread",
            "-lm",
            "-o",
            str(runner_bin),
        ]

        comp = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        if comp.returncode != 0:
            err_tail = (comp.stderr or comp.stdout).strip()[-1000:]
            emit(fail_result(f"compilation failed: {err_tail}"))
            return 0

        try:
            run = subprocess.run(
                [str(runner_bin)],
                capture_output=True,
                text=True,
                timeout=180,
            )
        except subprocess.TimeoutExpired:
            emit(fail_result("benchmark runner timed out (>180s)"))
            return 0

        if run.returncode != 0:
            err_tail = (run.stderr or run.stdout).strip()[-1000:]
            emit(fail_result(f"runner exited with code {run.returncode}: {err_tail}"))
            return 0

        cases = []
        all_ok = True
        first_err = ""
        timed_speedups = []
        total_base_ms = 0.0
        total_cand_ms = 0.0

        for line in run.stdout.splitlines():
            line = line.strip()
            if not line:
                continue
            parts = line.split(maxsplit=6)
            if parts[0] == "EDGE" and len(parts) >= 4:
                cname, status = parts[1], parts[2]
                msg = " ".join(parts[3:])
                ok = status == "PASS"
                cases.append({"name": cname, "type": "edge", "passed": ok, "detail": msg})
                if not ok:
                    all_ok = False
                    if not first_err:
                        first_err = f"{cname}: {msg}"
            elif parts[0] == "CASE" and len(parts) >= 7:
                cname = parts[1]
                ok = parts[2] == "PASS"
                b_ms = float(parts[3])
                c_ms = float(parts[4])
                max_abs = float(parts[5])
                max_rel = float(parts[6].split()[0])
                msg = parts[6].split(maxsplit=1)[1] if " " in parts[6] else ""
                sp = (b_ms / c_ms) if (ok and c_ms > 0.0) else 0.0
                cases.append({
                    "name": cname,
                    "type": "timed",
                    "passed": ok,
                    "baseline_ms": round(b_ms, 4),
                    "candidate_ms": round(c_ms, 4),
                    "speedup": round(sp, 3),
                    "max_abs_err": max_abs,
                    "max_rel_err": max_rel,
                    "detail": msg,
                })
                total_base_ms += b_ms
                total_cand_ms += c_ms
                if ok:
                    timed_speedups.append(sp)
                else:
                    all_ok = False
                    if not first_err:
                        first_err = f"{cname}: {msg}"

        if len([c for c in cases if c["type"] == "timed"]) != 3:
            emit(fail_result(first_err or "incomplete benchmark output", cases=cases))
            return 0

        if not all_ok or not timed_speedups:
            emit({
                "task_id": TASK_ID,
                "correct": False,
                "speedup": 0.0,
                "baseline_ms": round(total_base_ms, 4),
                "candidate_ms": round(total_cand_ms, 4),
                "cases": cases,
                "profile_hint": "",
                "error": first_err or "correctness check failed",
            })
            return 0

        geomean = math.exp(sum(math.log(s) for s in timed_speedups) / len(timed_speedups))
        timed_cases = [c for c in cases if c["type"] == "timed"]
        worst = min(timed_cases, key=lambda c: c["speedup"])
        breakdown = ", ".join(
            f"{c['name']}:{c['candidate_ms']:.2f}ms/{c['baseline_ms']:.1f}ms ({c['speedup']:.1f}x)"
            for c in timed_cases
        )
        profile_hint = (
            f"{breakdown} | worst={worst['name']} ({worst['speedup']:.1f}x, "
            f"{worst['candidate_ms']:.2f}ms vs {worst['baseline_ms']:.1f}ms)"
        )

        emit({
            "task_id": TASK_ID,
            "correct": True,
            "speedup": round(geomean, 4),
            "baseline_ms": round(total_base_ms, 4),
            "candidate_ms": round(total_cand_ms, 4),
            "cases": cases,
            "profile_hint": profile_hint,
            "error": "",
        })
        return 0


if __name__ == "__main__":
    sys.exit(main())
