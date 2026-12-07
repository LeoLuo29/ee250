/*
 * Position solver: see ips_solver.h. Mirrored step for step by
 * tools/ips_ref.py (keep them in sync).
 *
 * Everything works for m = 2 (x, y) or m = 3 (x, y, z) unknowns, so the 3D
 * solver and the fixed-height 2D solver share one implementation.
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include "ips_solver.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef double mat3_t[3][3];

/* ------------------------------------------------------------------------ */
/* Small dense linear algebra (m <= 3)                                       */
/* ------------------------------------------------------------------------ */

/* Solves A x = b by Gaussian elimination with partial pivoting.
 * Returns -1 if A is singular (a pivot is ~0 relative to A's largest entry). */
static int gauss_solve(int m, const mat3_t A, const double b[3], double x[3])
{
    double M[3][4];
    double scale = 0.0;
    for (int r = 0; r < m; r++) {
        for (int c = 0; c < m; c++) {
            M[r][c] = A[r][c];
            if (fabs(A[r][c]) > scale) scale = fabs(A[r][c]);
        }
        M[r][m] = b[r];
    }
    if (scale <= 0.0) return -1;

    for (int col = 0; col < m; col++) {
        int piv = col;
        for (int r = col + 1; r < m; r++) {
            if (fabs(M[r][col]) > fabs(M[piv][col])) piv = r;
        }
        if (fabs(M[piv][col]) <= IPS_EPS * scale) return -1;
        if (piv != col) {
            for (int c = 0; c <= m; c++) {
                const double t = M[col][c]; M[col][c] = M[piv][c]; M[piv][c] = t;
            }
        }
        for (int r = col + 1; r < m; r++) {
            const double f = M[r][col] / M[col][col];
            for (int c = col; c <= m; c++) M[r][c] -= f * M[col][c];
        }
    }
    for (int r = m - 1; r >= 0; r--) {
        double sum = M[r][m];
        for (int c = r + 1; c < m; c++) sum -= M[r][c] * x[c];
        x[r] = sum / M[r][r];
    }
    return 0;
}

int ips_linsolve3(const double A[3][3], const double b[3], double x[3])
{
    return gauss_solve(3, A, b, x);
}

/* Inverse of a symmetric matrix, one column at a time. */
static int mat_inverse(int m, const mat3_t A, mat3_t inv)
{
    for (int c = 0; c < m; c++) {
        double e[3] = {0.0, 0.0, 0.0};
        double col[3];
        e[c] = 1.0;
        if (gauss_solve(m, A, e, col) != 0) return -1;
        for (int r = 0; r < m; r++) inv[r][c] = col[r];
    }
    return 0;
}

/* Eigenvalues of a symmetric matrix by cyclic Jacobi rotations. */
static void sym_eigenvalues(int m, const mat3_t A, double ev[3])
{
    mat3_t S;
    memcpy(S, A, sizeof(S));
    for (int sweep = 0; sweep < 50; sweep++) {
        double off = 0.0;
        for (int p = 0; p < m; p++)
            for (int q = p + 1; q < m; q++) off += S[p][q] * S[p][q];
        if (off < 1e-30) break;
        for (int p = 0; p < m; p++) {
            for (int q = p + 1; q < m; q++) {
                if (fabs(S[p][q]) < 1e-300) continue;
                const double theta = (S[q][q] - S[p][p]) / (2.0 * S[p][q]);
                const double t = (theta >= 0 ? 1.0 : -1.0) /
                                 (fabs(theta) + sqrt(theta * theta + 1.0));
                const double c = 1.0 / sqrt(t * t + 1.0);
                const double s = t * c;
                for (int k = 0; k < m; k++) {        /* rotate columns p, q */
                    const double skp = S[k][p], skq = S[k][q];
                    S[k][p] = c * skp - s * skq;
                    S[k][q] = s * skp + c * skq;
                }
                for (int k = 0; k < m; k++) {        /* rotate rows p, q */
                    const double spk = S[p][k], sqk = S[q][k];
                    S[p][k] = c * spk - s * sqk;
                    S[q][k] = s * spk + c * sqk;
                }
            }
        }
    }
    for (int k = 0; k < m; k++) ev[k] = S[k][k];
}

/* Condition number of a symmetric positive semi-definite matrix
 * (largest / smallest eigenvalue); INFINITY if it is singular. */
static double sym_cond(int m, const mat3_t A)
{
    double ev[3];
    sym_eigenvalues(m, A, ev);
    double lo = fabs(ev[0]), hi = fabs(ev[0]);
    for (int k = 1; k < m; k++) {
        if (fabs(ev[k]) < lo) lo = fabs(ev[k]);
        if (fabs(ev[k]) > hi) hi = fabs(ev[k]);
    }
    if (hi <= 0.0 || lo <= IPS_EPS * hi) return INFINITY;
    return hi / lo;
}

/* ------------------------------------------------------------------------ */
/* Solver steps (pts[i] has m coordinates, r[i] is the range to it)          */
/* ------------------------------------------------------------------------ */

/*
 * Linear initial guess: subtracting the first sphere equation from the
 * others removes the |p|^2 term. Row i:
 *     2 (a_i - a_0) . p = r_0^2 - r_i^2 + |a_i|^2 - |a_0|^2
 * Solved in the least-squares sense via the normal equations.
 */
static ips_status_t linear_guess(int m, int n, const double pts[][3],
                                 const double r[], double cond_max, double p[3])
{
    mat3_t AtA = {{0}};
    double Atb[3] = {0.0, 0.0, 0.0};
    double n0 = 0.0;
    for (int k = 0; k < m; k++) n0 += pts[0][k] * pts[0][k];

    for (int i = 1; i < n; i++) {
        double row[3];
        double ni = 0.0;
        for (int k = 0; k < m; k++) {
            row[k] = 2.0 * (pts[i][k] - pts[0][k]);
            ni += pts[i][k] * pts[i][k];
        }
        const double b = r[0] * r[0] - r[i] * r[i] + ni - n0;
        for (int j = 0; j < m; j++) {
            Atb[j] += row[j] * b;
            for (int k = 0; k < m; k++) AtA[j][k] += row[j] * row[k];
        }
    }
    if (!(sym_cond(m, AtA) <= cond_max)) return IPS_ERR_SINGULAR;
    if (gauss_solve(m, AtA, Atb, p) != 0) return IPS_ERR_SINGULAR;
    return IPS_OK;
}

/* Clamps p to the room box; returns a bit mask of the axes that moved. */
static unsigned clamp_to_room(int m, const double room[3], double p[3])
{
    unsigned mask = 0;
    for (int k = 0; k < m; k++) {
        if (p[k] < 0.0)          { p[k] = 0.0;     mask |= 1u << k; }
        else if (p[k] > room[k]) { p[k] = room[k]; mask |= 1u << k; }
    }
    return mask;
}

/* Normal matrix J^T J and gradient J^T res of the range residuals
 * res_i = |p - a_i| - r_i, with J's rows the unit vectors (p - a_i)/|p - a_i|.
 * Anchors at (almost) exactly p are skipped: their direction is undefined. */
static void normal_equations(int m, int n, const double pts[][3], const double r[],
                             const double p[3], mat3_t JtJ, double Jtr[3])
{
    memset(JtJ, 0, sizeof(mat3_t));
    for (int k = 0; k < 3; k++) Jtr[k] = 0.0;
    for (int i = 0; i < n; i++) {
        double u[3];
        double dist2 = 0.0;
        for (int k = 0; k < m; k++) {
            u[k] = p[k] - pts[i][k];
            dist2 += u[k] * u[k];
        }
        const double dist = sqrt(dist2);
        if (dist < IPS_EPS) continue;
        for (int k = 0; k < m; k++) u[k] /= dist;
        const double res = dist - r[i];
        for (int j = 0; j < m; j++) {
            Jtr[j] += u[j] * res;
            for (int k = 0; k < m; k++) JtJ[j][k] += u[j] * u[k];
        }
    }
}

/* Gauss-Newton refinement with clamping after every step. Returns the clamp
 * mask of the last step (which axes the solution wanted to leave the room). */
static unsigned gauss_newton(int m, int n, const double pts[][3], const double r[],
                             const double room[3], int max_iter, double p[3])
{
    unsigned last_clamp = clamp_to_room(m, room, p);
    for (int it = 0; it < max_iter; it++) {
        mat3_t JtJ;
        double Jtr[3], neg[3], step[3];
        normal_equations(m, n, pts, r, p, JtJ, Jtr);
        for (int k = 0; k < m; k++) neg[k] = -Jtr[k];
        if (gauss_solve(m, JtJ, neg, step) != 0) break;

        double prev[3], move2 = 0.0;
        for (int k = 0; k < m; k++) { prev[k] = p[k]; p[k] += step[k]; }
        last_clamp = clamp_to_room(m, room, p);
        for (int k = 0; k < m; k++) move2 += (p[k] - prev[k]) * (p[k] - prev[k]);
        if (sqrt(move2) < IPS_GN_STEP_TOL_M) break;
    }
    return last_clamp;
}

/* DOP: s_k = sigma_r * sqrt(Q_kk), Q = (J^T J)^-1 at the solution. */
static void dop_sigma(int m, int n, const double pts[][3], const double r[],
                      const double p[3], double sigma_r, double s[3])
{
    mat3_t JtJ, Q;
    double Jtr[3];
    normal_equations(m, n, pts, r, p, JtJ, Jtr);
    if (mat_inverse(m, JtJ, Q) != 0) {
        for (int k = 0; k < m; k++) s[k] = NAN;
        return;
    }
    for (int k = 0; k < m; k++) s[k] = Q[k][k] >= 0.0 ? sigma_r * sqrt(Q[k][k]) : NAN;
}

static double rms_residual(int m, int n, const double pts[][3], const double r[],
                           const double p[3])
{
    double sum = 0.0;
    for (int i = 0; i < n; i++) {
        double d2 = 0.0;
        for (int k = 0; k < m; k++) d2 += (p[k] - pts[i][k]) * (p[k] - pts[i][k]);
        const double res = sqrt(d2) - r[i];
        sum += res * res;
    }
    return n > 0 ? sqrt(sum / n) : NAN;
}

static void fix_reset(ips_fix_t *out, int n)
{
    for (int k = 0; k < 3; k++) { out->p[k] = NAN; out->s[k] = NAN; }
    out->residual_m = NAN;
    out->n = n;
    out->flags = 0;
}

/* ------------------------------------------------------------------------ */
/* Public API                                                                */
/* ------------------------------------------------------------------------ */

ips_status_t ips_solve_fixedz(const ips_solver_cfg_t *cfg, int n,
                              const double a[][3], const double d[],
                              double sigma_r, double z_assumed, ips_fix_t *out)
{
    if (!cfg || !a || !d || !out || n < 0 || n > IPS_MAX_ANCHORS) return IPS_ERR_ARG;
    fix_reset(out, n);
    if (n < 3) {
        out->flags |= IPS_FLAG_FEW_ANCHORS;
        return IPS_ERR_FEW_ANCHORS;
    }

    /* Horizontal part of each range at the assumed height. */
    double h[IPS_MAX_ANCHORS];
    for (int i = 0; i < n; i++) {
        const double dz = z_assumed - a[i][2];
        const double h2 = d[i] * d[i] - dz * dz;
        h[i] = h2 > 0.0 ? sqrt(h2) : 0.0;
    }

    double p[3] = {0.0, 0.0, z_assumed};
    if (linear_guess(2, n, a, h, cfg->cond_max, p) != IPS_OK) {
        out->flags |= IPS_FLAG_BAD_GEOMETRY;
        return IPS_ERR_SINGULAR;
    }
    const unsigned clamp = gauss_newton(2, n, a, h, cfg->room, cfg->max_iter, p);
    if (clamp) out->flags |= IPS_FLAG_XY_CLAMPED;

    out->p[0] = p[0];
    out->p[1] = p[1];
    out->p[2] = z_assumed;
    dop_sigma(2, n, a, h, p, sigma_r, out->s);
    out->s[2] = NAN;
    out->residual_m = rms_residual(2, n, a, h, p);
    return IPS_OK;
}

ips_status_t ips_solve_3d(const ips_solver_cfg_t *cfg, int n,
                          const double a[][3], const double d[],
                          double sigma_r, double z_fallback, ips_fix_t *out)
{
    if (!cfg || !a || !d || !out || n < 0 || n > IPS_MAX_ANCHORS) return IPS_ERR_ARG;
    fix_reset(out, n);
    if (n < 4) {
        out->flags |= IPS_FLAG_FEW_ANCHORS;
        return IPS_ERR_FEW_ANCHORS;
    }

    double p[3];
    if (linear_guess(3, n, a, d, cfg->cond_max, p) != IPS_OK) {
        /* Anchors (nearly) in one plane: z is unobservable. Report x, y from
         * the fixed-height solver instead, with no z. */
        const ips_status_t st = ips_solve_fixedz(cfg, n, a, d, sigma_r, z_fallback, out);
        out->p[2] = NAN;
        out->flags |= IPS_FLAG_BAD_GEOMETRY;
        return st;
    }

    const unsigned clamp = gauss_newton(3, n, a, d, cfg->room, cfg->max_iter, p);
    if (clamp & 0x3u) out->flags |= IPS_FLAG_XY_CLAMPED;
    if (clamp & 0x4u) out->flags |= IPS_FLAG_Z_CLAMPED;

    for (int k = 0; k < 3; k++) out->p[k] = p[k];
    dop_sigma(3, n, a, d, p, sigma_r, out->s);
    out->residual_m = rms_residual(3, n, a, d, p);
    return IPS_OK;
}

static ips_status_t solve_one(const ips_solver_cfg_t *cfg, int three_d, int n,
                              const double a[][3], const double d[],
                              double sigma_r, double z, ips_fix_t *out)
{
    return three_d ? ips_solve_3d(cfg, n, a, d, sigma_r, z, out)
                   : ips_solve_fixedz(cfg, n, a, d, sigma_r, z, out);
}

ips_status_t ips_solve_robust(const ips_solver_cfg_t *cfg, int three_d, int n,
                              const double a[][3], const double d[],
                              double sigma_r, double z, int max_drop,
                              double resid_max_m, ips_fix_t *out)
{
    if (!cfg || !a || !d || !out || n < 0 || n > IPS_MAX_ANCHORS) return IPS_ERR_ARG;
    ips_status_t st = solve_one(cfg, three_d, n, a, d, sigma_r, z, out);
    const int min_n = three_d ? 4 : 3;

    /* Working copy of the anchors still in use. */
    double wa[IPS_MAX_ANCHORS][3], wd[IPS_MAX_ANCHORS];
    int wn = n;
    for (int i = 0; i < n; i++) {
        memcpy(wa[i], a[i], sizeof(wa[i]));
        wd[i] = d[i];
    }

    for (int drops = 0; drops < max_drop; drops++) {
        if (st != IPS_OK || !(out->residual_m > resid_max_m) || wn - 1 < min_n) break;

        /* Leave each anchor out in turn; keep the best (lowest residual) fit. */
        ips_fix_t best;
        int best_i = -1;
        for (int skip = 0; skip < wn; skip++) {
            double ta[IPS_MAX_ANCHORS][3], td[IPS_MAX_ANCHORS];
            int tn = 0;
            for (int i = 0; i < wn; i++) {
                if (i == skip) continue;
                memcpy(ta[tn], wa[i], sizeof(ta[tn]));
                td[tn] = wd[i];
                tn++;
            }
            ips_fix_t trial;
            if (solve_one(cfg, three_d, tn, (const double (*)[3])ta, td, sigma_r, z,
                          &trial) != IPS_OK || isnan(trial.residual_m)) {
                continue;
            }
            if (best_i < 0 || trial.residual_m < best.residual_m) {
                best = trial;
                best_i = skip;
            }
        }
        if (best_i < 0 || !(best.residual_m < out->residual_m)) break;

        *out = best;
        out->flags |= IPS_FLAG_NLOS_DROPPED;
        for (int i = best_i; i < wn - 1; i++) {   /* remove it for the next pass */
            memcpy(wa[i], wa[i + 1], sizeof(wa[i]));
            wd[i] = wd[i + 1];
        }
        wn--;
    }
    return st;
}

double ips_rssi_to_dist(double rssi_dbm, double p0_dbm, double n_exp)
{
    if (n_exp <= 0.0) return NAN;
    return pow(10.0, (p0_dbm - rssi_dbm) / (10.0 * n_exp));
}

void ips_flags_str(uint32_t flags, char *buf, size_t len)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        {IPS_FLAG_BAD_GEOMETRY, "BAD_GEOMETRY"},
        {IPS_FLAG_Z_CLAMPED, "Z_CLAMPED"},
        {IPS_FLAG_XY_CLAMPED, "XY_CLAMPED"},
        {IPS_FLAG_FEW_ANCHORS, "FEW_ANCHORS"},
        {IPS_FLAG_NLOS_DROPPED, "NLOS_DROPPED"},
        {IPS_FLAG_PREDICTED, "PREDICTED"},
    };
    if (!buf || len == 0) return;
    buf[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!(flags & names[i].bit)) continue;
        const int w = snprintf(buf + used, len - used, "%s%s",
                               used ? "|" : "", names[i].name);
        if (w < 0 || (size_t)w >= len - used) break;
        used += (size_t)w;
    }
}
