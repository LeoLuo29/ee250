/*
 * Position pipeline: see ips_pipeline.h. Mirrored by tools/ips_ref.Pipeline
 * (keep them in sync; tests/test_ips_ref.py compares the two).
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include "ips_pipeline.h"

#include <math.h>
#include <string.h>

enum { M_FTM3D = 0, M_FIXEDZ = 1, M_RSSI = 2 };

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

/* Smooths a solved position in place with this method's tracker. */
static void track(ips_pipeline_t *p, int method, int three_d, int64_t t_ms, ips_fix_t *fix)
{
    if (!p->cfg.track || isnan(fix->p[0]) || isnan(fix->p[1])) return;
    const int m = (three_d && !isnan(fix->p[2])) ? 3 : 2;
    double out[3];
    ips_tracker_update(&p->track[method], &p->cfg.tracker, fix->p, m, t_ms,
                       p->cfg.solver.room, out);
    for (int k = 0; k < m; k++) fix->p[k] = out[k];
}

int ips_pipeline_solve(ips_pipeline_t *p, int64_t t_ms, ips_pos_t out[IPS_NUM_METHODS])
{
    const ips_pipeline_cfg_t *c = &p->cfg;
    double pos[IPS_MAX_ANCHORS][3], d[IPS_MAX_ANCHORS];
    int k = 0;

    int n = collect(p, false, t_ms, pos, d);
    out[k].method = "ftm3d";
    ips_solve_robust(&c->solver, 1, n, (const double (*)[3])pos, d, c->sigma_r_m,
                     c->z_assumed_m, c->nlos_max_drop, c->nlos_resid_m, &out[k].fix);
    track(p, M_FTM3D, 1, t_ms, &out[k].fix);
    k++;

    if (c->method_fixedz) {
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
        out[k].method = "rssi";
        ips_solve_3d(&c->solver, n, (const double (*)[3])pos, d, c->rssi_sigma_m,
                     c->z_assumed_m, &out[k].fix);
        track(p, M_RSSI, 1, t_ms, &out[k].fix);
        k++;
    }
    return k;
}
