#include "contract.h"

#include <math.h>
#include <stddef.h>

double compute_short_range_forces(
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
