/*
 * Position pipeline: see ips_pipeline.h. Mirrored by tools/ips_ref.Pipeline
 * (keep them in sync; tests/test_ips_ref.py compares the two).
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include "ips_pipeline.h"

#include <math.h>
#include <string.h>

enum { M_FTM3D = 0, M_FIXEDZ = 1, M_RSSI = 2, M_DELTA = 3 };

#define DELTA_GN_ITERS 3      /* Gauss-Newton iterations per delta step */
#define DELTA_RIDGE 0.02      /* damping (m^2 per m): keeps badly observed
                                 directions (often z) from running away */

void ips_pipeline_init(ips_pipeline_t *p, const ips_pipeline_cfg_t *cfg,
                       const ips_anchor_cfg_t *anchors, int n_anchors)
{
    memset(p, 0, sizeof(*p));
    p->cfg = *cfg;
    p->anchors = anchors;
    p->n_anchors = n_anchors < IPS_MAX_ANCHORS ? n_anchors : IPS_MAX_ANCHORS;
}

void ips_pipeline_add_range(ips_pipeline_t *p, int idx, int64_t t_ms,
                            double dist_m, bool has_rssi, double rssi_dbm)
{
    if (idx < 0 || idx >= p->n_anchors) return;
    const ips_pipeline_cfg_t *c = &p->cfg;
    ips_filter_add(&p->dist[idx], dist_m, t_ms, c->median_len, c->ema_tau_ms, c->stale_ms);
    if (has_rssi) {
        ips_filter_add(&p->rssi[idx], rssi_dbm, t_ms, c->median_len, c->ema_tau_ms, c->stale_ms);
    }
}

/* Anchors with a fresh filtered value, converted to a distance (calibrated
 * FTM, or the RSSI path-loss model), in anchor order. */
static int collect(const ips_pipeline_t *p, bool use_rssi, int64_t t_ms,
                   double pos[][3], double d[])
{
    int n = 0;
    for (int i = 0; i < p->n_anchors; i++) {
        const ips_filter_t *f = use_rssi ? &p->rssi[i] : &p->dist[i];
        if (!ips_filter_fresh(f, t_ms, p->cfg.stale_ms)) continue;
        const ips_anchor_cfg_t *a = &p->anchors[i];
        const double di = use_rssi ? ips_rssi_to_dist(f->ema, a->rssi_p0_dbm, a->rssi_n)
                                   : a->cal_a * f->ema + a->cal_b_m;
        if (!(di >= 0.0)) continue;   /* also rejects NaN */
        pos[n][0] = a->x;
        pos[n][1] = a->y;
        pos[n][2] = a->z;
        d[n] = di;
        n++;
    }
    return n;
}

/* ------------------------------------------------------------------------ */
/* Delta method (yellow trace)                                               */
/* ------------------------------------------------------------------------ */

void ips_pipeline_delta_reset(ips_pipeline_t *p)
{
    memset(&p->delta, 0, sizeof(p->delta));
    ips_tracker_reset(&p->track[M_DELTA]);   /* jump back, don't glide */
}

static void delta_rebase(ips_pipeline_t *p, int64_t t_ms)
{
    ips_delta_t *d = &p->delta;
    for (int k = 0; k < 3; k++) d->ref_p[k] = d->p[k];
    for (int i = 0; i < p->n_anchors; i++) {
        const ips_filter_t *f = &p->dist[i];
        if (!ips_filter_fresh(f, t_ms, p->cfg.stale_ms)) continue;
        d->ref_d[i] = p->anchors[i].cal_a * f->ema;
        d->ref_ms[i] = f->last_ms;
        d->ref_ok[i] = true;
    }
}

static double dist3(const double a[3], const double b[3])
{
    const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return sqrt(dx * dx + dy * dy + dz * dz);
}

static void delta_step(ips_pipeline_t *p, int64_t t_ms, ips_fix_t *out)
{
    ips_delta_t *d = &p->delta;
    const ips_pipeline_cfg_t *c = &p->cfg;
    if (!d->started) {
        for (int k = 0; k < 3; k++) d->p[k] = d->ref_p[k] = c->delta_start[k];
        d->started = true;
    }

    /* Anchors with a reference and a fresh value: their change since the reference. */
    double pts[IPS_MAX_ANCHORS][3], change[IPS_MAX_ANCHORS], ref_r[IPS_MAX_ANCHORS];
    int n = 0;
    bool all_newer = true;
    for (int i = 0; i < p->n_anchors; i++) {
        const ips_filter_t *f = &p->dist[i];
        if (!ips_filter_fresh(f, t_ms, c->stale_ms)) { d->ref_ok[i] = false; continue; }
        if (!d->ref_ok[i]) continue;   /* joins at the next rebase */
        const ips_anchor_cfg_t *a = &p->anchors[i];
        pts[n][0] = a->x; pts[n][1] = a->y; pts[n][2] = a->z;
        change[n] = a->cal_a * f->ema - d->ref_d[i];
        ref_r[n] = dist3(d->ref_p, pts[n]);
        if (f->last_ms <= d->ref_ms[i]) all_newer = false;
        n++;
    }

    out->s[0] = out->s[1] = out->s[2] = NAN;
    out->residual_m = NAN;
    out->n = n;
    out->flags = 0;
    if (n >= 3) {
        double D[3] = {0.0, 0.0, 0.0};
        for (int it = 0; it < DELTA_GN_ITERS; it++) {
            double q[3], A[3][3] = {{0}}, g[3];
            for (int k = 0; k < 3; k++) {
                q[k] = d->ref_p[k] + D[k];
                A[k][k] = DELTA_RIDGE;
                g[k] = DELTA_RIDGE * D[k];
            }
            for (int j = 0; j < n; j++) {
                const double dist = dist3(q, pts[j]);
                if (dist < IPS_EPS) continue;
                double u[3];
                for (int k = 0; k < 3; k++) u[k] = (q[k] - pts[j][k]) / dist;
                const double r = dist - ref_r[j] - change[j];
                for (int k = 0; k < 3; k++) {
                    g[k] += u[k] * r;
                    for (int l = 0; l < 3; l++) A[k][l] += u[k] * u[l];
                }
            }
            double step[3], neg_g[3] = {-g[0], -g[1], -g[2]};
            if (ips_linsolve3((const double (*)[3])A, neg_g, step) != 0) break;
            for (int k = 0; k < 3; k++) D[k] += step[k];
        }
        double q[3], ss = 0.0;
        for (int k = 0; k < 3; k++) q[k] = d->ref_p[k] + D[k];
        for (int j = 0; j < n; j++) {
            const double r = dist3(q, pts[j]) - ref_r[j] - change[j];
            ss += r * r;
        }
        out->residual_m = sqrt(ss / n);
        for (int k = 0; k < 3; k++) {
            double v = q[k];
            if (v < 0.0 || v > c->solver.room[k]) {
                v = v < 0.0 ? 0.0 : c->solver.room[k];
                out->flags |= (k == 2) ? IPS_FLAG_Z_CLAMPED : IPS_FLAG_XY_CLAMPED;
            }
            d->p[k] = v;
        }
    } else {
        out->flags |= IPS_FLAG_FEW_ANCHORS;   /* hold the position */
    }
    for (int k = 0; k < 3; k++) out->p[k] = d->p[k];

    /* Move the reference once every anchor in use has moved past its own
     * (or when there is too little to work with, so new anchors can join). */
    if (all_newer || n < 3) delta_rebase(p, t_ms);
}

/* Smooths a solved position in place with this method's tracker. */
/* Whether this method's output goes through a tracker: the delta method has
 * its own time constant, the others share cfg.tracker. */
static bool tracked(const ips_pipeline_t *p, int method)
{
    return method == M_DELTA ? p->cfg.delta_smooth_ms > 0.0 : p->cfg.track;
}

static void track(ips_pipeline_t *p, int method, int three_d, int64_t t_ms, ips_fix_t *fix)
{
    if (!tracked(p, method) || isnan(fix->p[0]) || isnan(fix->p[1])) return;
    ips_tracker_cfg_t tc = p->cfg.tracker;
    if (method == M_DELTA) tc.tau_ms = p->cfg.delta_smooth_ms;
    const int m = (three_d && !isnan(fix->p[2])) ? 3 : 2;
    double out[3];
    ips_tracker_update(&p->track[method], &tc, fix->p, m, t_ms, p->cfg.solver.room, out);
    for (int k = 0; k < m; k++) fix->p[k] = out[k];
}

int ips_pipeline_solve(ips_pipeline_t *p, int64_t t_ms, ips_pos_t out[IPS_NUM_METHODS])
{
    const ips_pipeline_cfg_t *c = &p->cfg;
    double pos[IPS_MAX_ANCHORS][3], d[IPS_MAX_ANCHORS];
    int k = 0;

    int n = collect(p, false, t_ms, pos, d);
    p->last_method[k] = M_FTM3D;
    out[k].method = "ftm3d";
    ips_solve_robust(&c->solver, 1, n, (const double (*)[3])pos, d, c->sigma_r_m,
                     c->z_assumed_m, c->nlos_max_drop, c->nlos_resid_m, &out[k].fix);
    track(p, M_FTM3D, 1, t_ms, &out[k].fix);
    k++;

    if (c->method_fixedz) {
        p->last_method[k] = M_FIXEDZ;
        out[k].method = "fixedz";
        ips_solve_robust(&c->solver, 0, n, (const double (*)[3])pos, d, c->sigma_r_m,
                         c->z_assumed_m, c->nlos_max_drop, c->nlos_resid_m, &out[k].fix);
        track(p, M_FIXEDZ, 0, t_ms, &out[k].fix);
        k++;
    }

    if (c->method_rssi) {
        /* RSSI ranges are too noisy for the residual test to mean much: no
         * blocked-anchor rejection, just the plain 3D solve. */
        n = collect(p, true, t_ms, pos, d);
        p->last_method[k] = M_RSSI;
        out[k].method = "rssi";
        ips_solve_3d(&c->solver, n, (const double (*)[3])pos, d, c->rssi_sigma_m,
                     c->z_assumed_m, &out[k].fix);
        track(p, M_RSSI, 1, t_ms, &out[k].fix);
        k++;
    }
    if (c->method_delta) {
        p->last_method[k] = M_DELTA;
        out[k].method = "delta";
        delta_step(p, t_ms, &out[k].fix);
        track(p, M_DELTA, 1, t_ms, &out[k].fix);   /* smooths the output only */
        k++;
    }
    for (int i = 0; i < k; i++) p->last[i] = out[i];
    p->n_last = k;
    return k;
}

int ips_pipeline_predict(const ips_pipeline_t *p, int64_t t_ms, int64_t max_ahead_ms,
                         ips_pos_t out[IPS_NUM_METHODS])
{
    for (int i = 0; i < p->n_last; i++) {
        out[i] = p->last[i];
        ips_fix_t *fix = &out[i].fix;
        if (!tracked(p, p->last_method[i]) || isnan(fix->p[0]) || isnan(fix->p[1])) continue;
        /* Same axes as track(): z too for the 3D methods when it is known. */
        const int three_d = p->last_method[i] != M_FIXEDZ;
        const int m = (three_d && !isnan(fix->p[2])) ? 3 : 2;
        double pred[3];
        if (ips_tracker_predict(&p->track[p->last_method[i]], m, t_ms, max_ahead_ms,
                                p->cfg.solver.room, pred)) {
            for (int a = 0; a < m; a++) fix->p[a] = pred[a];
        }
    }
    return p->n_last;
}
