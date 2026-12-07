/*
 * Position solver for the indoor positioning system (engineering prompt,
 * section 6.3 and 6.4).
 *
 * Pure C99 with no ESP-IDF dependencies, so the same file builds on the
 * ESP32-S3 and on a PC (mobile/test/solver_host.c), where it is checked
 * against the NumPy reference in tools/ips_ref.py. If you change the math
 * here, change ips_ref.py the same way: the two must agree within 1 mm.
 *
 * Units: meters. Coordinates: origin at a floor corner, z up.
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#ifndef IPS_SOLVER_H
#define IPS_SOLVER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IPS_MAX_ANCHORS 8

/* Gauss-Newton stops when the position moves less than this per step. */
#define IPS_GN_STEP_TOL_M 1e-4
/* Below this, a pivot or distance counts as zero (avoids dividing by ~0). */
#define IPS_EPS 1e-9

/* Problems found while solving, printed as the POS line's flags column. */
enum {
    IPS_FLAG_BAD_GEOMETRY = 1u << 0, /* anchors (nearly) coplanar: z unknown */
    IPS_FLAG_Z_CLAMPED    = 1u << 1, /* solution wanted z outside the room */
    IPS_FLAG_XY_CLAMPED   = 1u << 2, /* solution wanted x or y outside the room */
    IPS_FLAG_FEW_ANCHORS  = 1u << 3, /* not enough fresh anchors to solve */
    IPS_FLAG_NLOS_DROPPED = 1u << 4, /* an anchor that disagreed was left out */
    IPS_FLAG_PREDICTED    = 1u << 5, /* predicted mode: no new range since the last
                                        output, position moved along the velocity */
};

/* Return codes. */
typedef enum {
    IPS_OK = 0,
    IPS_ERR_FEW_ANCHORS,   /* fewer anchors than unknowns + 1 */
    IPS_ERR_SINGULAR,      /* geometry gives no unique answer */
    IPS_ERR_ARG,           /* bad argument (NULL, n too large, ...) */
} ips_status_t;

typedef struct {
    double room[3];   /* room size L, W, H: the solution is clamped to 0..room */
    int max_iter;     /* Gauss-Newton iterations (5 to 10 is plenty) */
    double cond_max;  /* largest allowed condition number of the linear
                         system's A^T A before the geometry counts as bad */
} ips_solver_cfg_t;

typedef struct {
    double p[3];        /* position; p[2] is NaN when z is unknown */
    double s[3];        /* DOP-predicted 1-sigma error per axis; NaN if unknown */
    double residual_m;  /* RMS range residual at the solution */
    int n;              /* anchors used */
    uint32_t flags;     /* IPS_FLAG_* */
} ips_fix_t;

/*
 * "ftm3d": full 3D position from n >= 4 ranges d[i] to anchors a[i].
 * Linear initial guess, then Gauss-Newton with clamping to the room.
 * sigma_r is the typical range error, used for the DOP prediction.
 *
 * If the anchors are (nearly) coplanar, z cannot be solved. Then the result
 * falls back to the "fixedz" answer at height z_fallback for x and y, z is
 * NaN, and IPS_FLAG_BAD_GEOMETRY is set (the return value is still IPS_OK).
 */
ips_status_t ips_solve_3d(const ips_solver_cfg_t *cfg, int n,
                          const double a[][3], const double d[],
                          double sigma_r, double z_fallback, ips_fix_t *out);

/*
 * "fixedz": assume the mobile is at height z_assumed, turn each range into
 * its horizontal part, and solve x, y from n >= 3 anchors.
 * out->p[2] = z_assumed, out->s[2] = NaN.
 */
ips_status_t ips_solve_fixedz(const ips_solver_cfg_t *cfg, int n,
                              const double a[][3], const double d[],
                              double sigma_r, double z_assumed, ips_fix_t *out);

/*
 * Same as ips_solve_3d (three_d true) or ips_solve_fixedz, but rejects
 * blocked anchors (NLOS, non-line-of-sight). A blocked path reads too long,
 * so it shows up as a large residual. While the RMS residual is above
 * resid_max_m, there are spare anchors, and fewer than max_drop anchors were
 * dropped: re-solve once without each anchor in turn, keep the fit with the
 * smallest residual if it is better, and set IPS_FLAG_NLOS_DROPPED.
 * out->n is the number of anchors actually used. max_drop = 0 disables this.
 */
ips_status_t ips_solve_robust(const ips_solver_cfg_t *cfg, int three_d, int n,
                              const double a[][3], const double d[],
                              double sigma_r, double z, int max_drop,
                              double resid_max_m, ips_fix_t *out);

/* Log-distance path loss: d = 1 m * 10^((p0 - rssi) / (10 n)). */
double ips_rssi_to_dist(double rssi_dbm, double p0_dbm, double n_exp);

/* Solves the 3x3 system A x = b (Gaussian elimination, partial pivoting).
 * Returns -1 if A is singular. */
int ips_linsolve3(const double A[3][3], const double b[3], double x[3]);

/* Writes flags as "BAD_GEOMETRY|Z_CLAMPED" ("" when none). */
void ips_flags_str(uint32_t flags, char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* IPS_SOLVER_H */
