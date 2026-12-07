/*
 * The mobile's position pipeline, from ranges to printed positions:
 *
 *   range -> per-anchor median + EMA -> calibration -> solve (with blocked-
 *   anchor rejection) -> alpha-beta tracker -> position
 *
 * plus the "delta" method (the yellow trace), which never solves for the
 * position itself: it turns the CHANGE of each anchor's smoothed distance
 * into a change of position and adds that up, starting from a known start
 * point. A constant range offset per anchor (the uncalibrated part of FTM)
 * cancels in the differences. Errors add up too, so it drifts; reset it
 * (ips_pipeline_delta_reset) with the mobile at the start point. Its output
 * is smoothed by its own alpha-beta tracker (cfg.delta_smooth_ms); the sum
 * itself stays unsmoothed.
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

#define IPS_NUM_METHODS 4   /* ftm3d, fixedz, rssi, delta */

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
    bool method_delta;
    double delta_start[3];    /* where the delta method starts, and resets to */
    double delta_smooth_ms;   /* tracker time constant on its output (0 = none) */
} ips_pipeline_cfg_t;

typedef struct {
    const char *method;       /* "ftm3d", "fixedz" or "rssi" */
    ips_fix_t fix;            /* p = tracked position; s, residual, n, flags from the solve */
} ips_pos_t;

/* State of the delta method. Each step solves, by Gauss-Newton,
 *     |ref_p + D - a_i| - |ref_p - a_i| = s_i - ref_d_i     for D,
 * where s_i is anchor i's smoothed (calibration-scaled) distance now and
 * ref_d_i its value at the reference point ref_p; position = ref_p + D.
 * Once every anchor in use has a newer sample than its reference, the
 * reference moves to the current position ("rebase"), so the motion is
 * added up piece by piece. */
typedef struct {
    bool started;
    double p[3];                        /* current (integrated) position */
    double ref_p[3];                    /* position at the last rebase */
    double ref_d[IPS_MAX_ANCHORS];      /* smoothed distance at the last rebase */
    int64_t ref_ms[IPS_MAX_ANCHORS];    /* time of that sample */
    bool ref_ok[IPS_MAX_ANCHORS];       /* anchor has a reference (fresh since) */
} ips_delta_t;

typedef struct {
    ips_pipeline_cfg_t cfg;
    const ips_anchor_cfg_t *anchors;
    int n_anchors;
    ips_filter_t dist[IPS_MAX_ANCHORS];   /* meters */
    ips_filter_t rssi[IPS_MAX_ANCHORS];   /* dBm */
    ips_tracker_t track[IPS_NUM_METHODS];
    ips_pos_t last[IPS_NUM_METHODS];      /* outputs of the last solve */
    int last_method[IPS_NUM_METHODS];     /* which tracker each one used */
    int n_last;                           /* 0 until the first solve */
    ips_delta_t delta;
} ips_pipeline_t;

/* anchors[] must outlive the pipeline. n_anchors <= IPS_MAX_ANCHORS. */
void ips_pipeline_init(ips_pipeline_t *p, const ips_pipeline_cfg_t *cfg,
                       const ips_anchor_cfg_t *anchors, int n_anchors);

/* One successful FTM range to anchors[idx]. */
void ips_pipeline_add_range(ips_pipeline_t *p, int idx, int64_t t_ms,
                            double dist_m, bool has_rssi, double rssi_dbm);

/* Solves every enabled method at t_ms; returns how many entries of out[]
 * were filled (ftm3d first, always present; then fixedz, rssi, delta if
 * enabled). The delta method takes one integration step per call. */
int ips_pipeline_solve(ips_pipeline_t *p, int64_t t_ms, ips_pos_t out[IPS_NUM_METHODS]);

/* The last solve's outputs, with x, y (and z) moved to where the tracker
 * expects the mobile at t_ms (ips_tracker_predict, at most max_ahead_ms past
 * the last solve). Without the tracker, the last solve as is. Changes no
 * state. Returns how many entries of out[] were filled (0 before the first
 * solve). */
int ips_pipeline_predict(const ips_pipeline_t *p, int64_t t_ms, int64_t max_ahead_ms,
                         ips_pos_t out[IPS_NUM_METHODS]);

/* Puts the delta method back at cfg.delta_start; it re-references every
 * anchor at the next solve. */
void ips_pipeline_delta_reset(ips_pipeline_t *p);

#ifdef __cplusplus
}
#endif

#endif /* IPS_PIPELINE_H */
