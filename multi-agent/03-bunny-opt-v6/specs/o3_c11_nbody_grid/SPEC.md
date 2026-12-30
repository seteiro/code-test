# Space Bunny V6 Optimization Task: `o3_c11_nbody_grid`

## Objective
Optimize `compute_short_range_forces` in `solution.c` for a 3D periodic short-range particle physics kernel on **Apple M5 (10-core arm64, macOS)** while preserving exact physical accuracy and the locked C11 ABI in `contract.h`.

## Locked ABI (`contract.h` — DO NOT MODIFY)
```c
typedef struct { double x, y, z; double mass; double charge; int32_t kind; } Particle;
typedef struct { double fx, fy, fz; } Force3D;
typedef struct { double box_len, cutoff, eps2, k_rep, k_att; } SimParams;

double compute_short_range_forces(
    int32_t n, const Particle *particles, const SimParams *params, Force3D *out_forces);
```
- `particles[0..n-1]` lie in the periodic cubic box `[0, box_len)^3`, with `0 < cutoff < box_len / 2` and `eps2 > 0`.
- `compute_short_range_forces` must overwrite (initialize) `out_forces[0..n-1]` on every call (caller may pass uninitialized data) and handle `n <= 0` safely by returning `0.0`.
- Return value is total potential energy summed once over every unordered pair `0 <= i < j < n`.

## Exact Pairwise Physics
For each unordered pair `(i < j)`, compute the minimum-image displacement `(dx, dy, dz)` of `particles[i] - particles[j]` wrapped into `[-box_len/2, box_len/2)` and squared distance `r2 = dx*dx + dy*dy + dz*dz`.

Only pairs with `r2 < cutoff2` (`cutoff2 = cutoff * cutoff`) interact:
- `u = r2 / cutoff2`, `s = 1.0 - u`, `s2 = s * s` (C1-smooth taper at cutoff)
- `inv_d2 = 1.0 / (r2 + eps2)`
- `c_pair = (particles[i].kind == particles[j].kind) ? 1.0 : -0.5`
- `A = k_rep * mass_i * mass_j`, `B = k_att * charge_i * charge_j * c_pair`
- Energy contribution: `phi = s2 * (A * inv_d2^2 - B * inv_d2)`
- Force factor (`-2 * d(phi)/d(r2)`):
  `f_over_r = (4.0 * s / cutoff2) * (A * inv_d2^2 - B * inv_d2) + 2.0 * s2 * (2.0 * A * inv_d2^3 - B * inv_d2^2)`
- Forces: `F[i] += f_over_r * (dx, dy, dz)`, `F[j] -= f_over_r * (dx, dy, dz)`.

## Build, Environment & Rules
- Compiler: `clang -O3 -std=c11 -Wall -Wextra -Werror=implicit-function-declaration -pthread -lm`
- Target hardware: Apple M5 (`arm64`, 4 P-cores + 6 E-cores, 128-bit NEON).
- Allowed headers: standard C11 libc/libm, `<pthread.h>`, `<stdatomic.h>`, `<arm_neon.h>`, `<unistd.h>`.
- Forbidden: modifying `contract.h`, spawning processes or loading dynamic libraries (`system`, `popen`, `exec*`, `fork`, `dlopen`), or hardcoding benchmark inputs.

## Evaluation & Hidden Workloads
- Correctness tolerance vs. immutable float64 oracle: `rel_tol = 1e-5`, `abs_tol = 1e-6` on every `(fx, fy, fz)` component and total energy `E`, across edge cases (`N=0, 1, 2`, periodic boundary seams) and 3 hidden timed workloads:
  1. `uniform_fluid`: ~30,000 uniformly distributed particles in a periodic box.
  2. `clustered_nebula`: ~28,000 particles in dense Gaussian clusters (including periodic boundary clusters) plus sparse voids.
  3. `dense_shell`: ~25,000 particles concentrated on a dense spherical shell wrapping across all three periodic boundaries.
- Score: geometric mean speedup across the 3 timed hidden workloads (median of 3 timed runs after 1 warmup).
- Local smoke verification: `./public_check.sh` must print `PUBLIC_CHECK_OK`.
