/*
 * Runs the mobile's C position pipeline (ips_pipeline.c: filters, solver
 * with blocked-anchor rejection, tracker) on a PC, for tests/test_ips_ref.py,
 * which feeds it the same ranges as tools/ips_ref.Pipeline and compares.
 *
 * Build:  cc -O2 -std=c99 -I../main pipeline_host.c ../main/ips_pipeline.c \
 *            ../main/ips_solver.c ../main/ips_filter.c -lm
 *
 * stdin:
 *   CFG <median_len> <ema_tau_ms> <stale_ms> <sigma_r> <rssi_sigma> <z_assumed>
 *       <max_iter> <cond_max> <nlos_max_drop> <nlos_resid> <track 0|1>
 *       <track_tau_ms> <track_max_speed> <track_reset_ms>
 *       <fixedz 0|1> <rssi 0|1> <room_x> <room_y> <room_z>
 *       <delta 0|1> <delta_start_x> <delta_start_y> <delta_start_z> <delta_smooth_ms>
 *   then any number of the lines below, plus "D" (ips_pipeline_delta_reset)
 *   A <n>, then n lines: <id> <x> <y> <z> <cal_a> <cal_b_m> <rssi_p0> <rssi_n>
 *   then any number of:
 *     R <t_ms> <anchor_index> <dist_m> <has_rssi 0|1> <rssi>
 *     S <t_ms>
 *     U <t_ms>                      (solve, print nothing: predicted mode)
 *     P <t_ms> <max_ahead_ms>       (ips_pipeline_predict)
 * stdout, for each S or P, one line per method:
 *   <method> <x> <y> <z> <sx> <sy> <sz> <residual> <n> <flags or ->
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ips_pipeline.h"

int main(void)
{
    ips_pipeline_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    long long stale, reset;
    int track, fixedz, rssi, delta;
    if (scanf(" CFG %d %lf %lld %lf %lf %lf %d %lf %d %lf %d %lf %lf %lld %d %d %lf %lf %lf",
              &cfg.median_len, &cfg.ema_tau_ms, &stale, &cfg.sigma_r_m, &cfg.rssi_sigma_m,
              &cfg.z_assumed_m, &cfg.solver.max_iter, &cfg.solver.cond_max,
              &cfg.nlos_max_drop, &cfg.nlos_resid_m, &track, &cfg.tracker.tau_ms,
              &cfg.tracker.max_speed_mps, &reset, &fixedz, &rssi,
              &cfg.solver.room[0], &cfg.solver.room[1], &cfg.solver.room[2]) != 19) {
        return 2;
    }
    if (scanf("%d %lf %lf %lf %lf", &delta, &cfg.delta_start[0], &cfg.delta_start[1],
              &cfg.delta_start[2], &cfg.delta_smooth_ms) != 5) {
        return 2;
    }
    cfg.method_delta = delta != 0;
    cfg.stale_ms = stale;
    cfg.tracker.reset_after_ms = reset;
    cfg.track = track != 0;
    cfg.method_fixedz = fixedz != 0;
    cfg.method_rssi = rssi != 0;

    static ips_anchor_cfg_t anchors[IPS_MAX_ANCHORS];
    int n;
    if (scanf(" A %d", &n) != 1 || n < 1 || n > IPS_MAX_ANCHORS) return 2;
    for (int i = 0; i < n; i++) {
        anchors[i].bssid = "";
        if (scanf("%d %lf %lf %lf %lf %lf %lf %lf", &anchors[i].id, &anchors[i].x,
                  &anchors[i].y, &anchors[i].z, &anchors[i].cal_a, &anchors[i].cal_b_m,
                  &anchors[i].rssi_p0_dbm, &anchors[i].rssi_n) != 8) {
            return 2;
        }
    }

    static ips_pipeline_t pipe;
    ips_pipeline_init(&pipe, &cfg, anchors, n);

    char kind[4];
    while (scanf(" %3s", kind) == 1) {
        long long t;
        if (strcmp(kind, "R") == 0) {
            int idx, has_rssi;
            double dist, r;
            if (scanf("%lld %d %lf %d %lf", &t, &idx, &dist, &has_rssi, &r) != 5) return 2;
            ips_pipeline_add_range(&pipe, idx, t, dist, has_rssi != 0, r);
        } else if (strcmp(kind, "D") == 0) {
            ips_pipeline_delta_reset(&pipe);
        } else if (strcmp(kind, "U") == 0) {
            if (scanf("%lld", &t) != 1) return 2;
            ips_pos_t out[IPS_NUM_METHODS];
            ips_pipeline_solve(&pipe, t, out);
        } else if (strcmp(kind, "S") == 0 || strcmp(kind, "P") == 0) {
            if (scanf("%lld", &t) != 1) return 2;
            ips_pos_t out[IPS_NUM_METHODS];
            int k;
            if (kind[0] == 'S') {
                k = ips_pipeline_solve(&pipe, t, out);
            } else {
                long long ahead;
                if (scanf("%lld", &ahead) != 1) return 2;
                k = ips_pipeline_predict(&pipe, t, ahead, out);
            }
            for (int i = 0; i < k; i++) {
                const ips_fix_t *f = &out[i].fix;
                char flags[96];
                ips_flags_str(f->flags, flags, sizeof(flags));
                printf("%s %.12g %.12g %.12g %.12g %.12g %.12g %.12g %d %s\n", out[i].method,
                       f->p[0], f->p[1], f->p[2], f->s[0], f->s[1], f->s[2], f->residual_m,
                       f->n, flags[0] ? flags : "-");
            }
        } else {
            return 2;
        }
    }
    return 0;
}
