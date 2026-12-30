#ifndef O3_C11_NBODY_GRID_CONTRACT_H
#define O3_C11_NBODY_GRID_CONTRACT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double x, y, z;
    double mass;
    double charge;
    int32_t kind;
} Particle;

typedef struct {
    double fx, fy, fz;
} Force3D;

typedef struct {
    double box_len;    // periodic cubic box [0, box_len)^3
    double cutoff;     // interaction cutoff Rc (0 < cutoff < box_len / 2)
    double eps2;       // softening epsilon^2 > 0
    double k_rep;      // repulsive coefficient
    double k_att;      // attractive/charge coefficient
} SimParams;

// Compute pairwise short-range forces into out_forces[0..n-1] and return total potential energy.
double compute_short_range_forces(
    int32_t n,
    const Particle *particles,
    const SimParams *params,
    Force3D *out_forces
);

#ifdef __cplusplus
}
#endif

#endif /* O3_C11_NBODY_GRID_CONTRACT_H */
