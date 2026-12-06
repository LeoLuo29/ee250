/*
 * The mobile's position pipeline, from ranges to printed positions:
 *
 *   range -> per-anchor median + EMA -> calibration -> solve (with blocked-
 *   anchor rejection) -> alpha-beta tracker -> position
 *
 * Pure C with no ESP-IDF dependencies, so the exact same code runs in the
 * firmware's position task and on a PC (mobile/test/pipeline_host.c), where
 * tests/test_ips_ref.py checks it against tools/ips_ref.Pipeline.
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#ifndef IPS_PIPELINE_H
#define IPS_PIPELINE_H

#include <stdbool.h>
#include <stdint.h>

#include "ips_anchor_cfg.h"
#include "ips_filter.h"
#include "ips_solver.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPS_NUM_METHODS 3   /* ftm3d, fixedz, rssi */

typedef struct {
    ips_solver_cfg_t solver;
    int median_len;           /* per-anchor median window */
    double ema_tau_ms;        /* per-anchor EMA time constant (0 = none) */
    int64_t stale_ms;         /* anchors with older ranges are left out */
    double sigma_r_m;         /* FTM range error, for DOP */
    double rssi_sigma_m;      /* RSSI range error, for DOP */
    double z_assumed_m;       /* fixedz height (and ftm3d fallback) */
    int nlos_max_drop;        /* blocked anchors to drop per solve (0 = off) */
    double nlos_resid_m;      /* ... when the RMS residual is above this */
    bool track;               /* run the alpha-beta tracker on the output */
    ips_tracker_cfg_t tracker;
    bool method_fixedz;
    bool method_rssi;
} ips_pipeline_cfg_t;

typedef struct {
    const char *method;       /* "ftm3d", "fixedz" or "rssi" */
    ips_fix_t fix;            /* p = tracked position; s, residual, n, flags from the solve */
} ips_pos_t;

typedef struct {
    ips_pipeline_cfg_t cfg;
    const ips_anchor_cfg_t *anchors;
    int n_anchors;
    ips_filter_t dist[IPS_MAX_ANCHORS];   /* meters */
    ips_filter_t rssi[IPS_MAX_ANCHORS];   /* dBm */
    ips_tracker_t track[IPS_NUM_METHODS];
} ips_pipeline_t;

/* anchors[] must outlive the pipeline. n_anchors <= IPS_MAX_ANCHORS. */
void ips_pipeline_init(ips_pipeline_t *p, const ips_pipeline_cfg_t *cfg,
                       const ips_anchor_cfg_t *anchors, int n_anchors);

/* One successful FTM range to anchors[idx]. */
void ips_pipeline_add_range(ips_pipeline_t *p, int idx, int64_t t_ms,
                            double dist_m, bool has_rssi, double rssi_dbm);

/* Solves every enabled method at t_ms; returns how many entries of out[]
 * were filled (ftm3d first, always present). */
int ips_pipeline_solve(ips_pipeline_t *p, int64_t t_ms, ips_pos_t out[IPS_NUM_METHODS]);

#ifdef __cplusplus
}
#endif

#endif /* IPS_PIPELINE_H */
