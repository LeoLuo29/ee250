/*
 * Per-anchor median + EMA filter and alpha-beta position tracker: see
 * ips_filter.h. Mirrored by tools/ips_ref.py (keep them in sync).
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include "ips_filter.h"

#include <math.h>
#include <string.h>

void ips_filter_reset(ips_filter_t *f)
{
    memset(f, 0, sizeof(*f));
}

/* Median of the ring's contents (insertion sort on a copy: at most 7 items). */
static double median(const ips_filter_t *f)
{
    double v[IPS_MEDIAN_MAX];
    memcpy(v, f->win, sizeof(double) * (size_t)f->count);
    for (int i = 1; i < f->count; i++) {
        const double x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
        v[j + 1] = x;
    }
    const int mid = f->count / 2;
    return (f->count % 2) ? v[mid] : 0.5 * (v[mid - 1] + v[mid]);
}

double ips_ema_weight(int64_t dt_ms, double tau_ms)
{
    if (tau_ms <= 0.0) return 1.0;
    const double dt = dt_ms > 0 ? (double)dt_ms : 0.0;
    return 1.0 - exp(-dt / tau_ms);
}

double ips_filter_add(ips_filter_t *f, double sample, int64_t t_ms, int len,
                      double tau_ms, int64_t reset_after_ms)
{
    if (len < 1) len = 1;
    if (len > IPS_MEDIAN_MAX) len = IPS_MEDIAN_MAX;
    if (f->has_value && t_ms - f->last_ms > reset_after_ms) {
        ips_filter_reset(f);
    }
    f->win[f->head] = sample;
    f->head = (f->head + 1) % len;
    if (f->count < len) f->count++;

    const double med = median(f);
    if (f->has_value) {
        const double w = ips_ema_weight(t_ms - f->last_ms, tau_ms);
        f->ema = w * med + (1.0 - w) * f->ema;
    } else {
        f->ema = med;
    }
    f->has_value = true;
    f->last_ms = t_ms;
    return f->ema;
}

bool ips_filter_fresh(const ips_filter_t *f, int64_t now_ms, int64_t max_age_ms)
{
    return f->has_value && now_ms - f->last_ms <= max_age_ms;
}

/* ------------------------------------------------------------------------ */
/* Alpha-beta position tracker                                               */
/* ------------------------------------------------------------------------ */

void ips_tracker_reset(ips_tracker_t *t)
{
    memset(t, 0, sizeof(*t));
}

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

void ips_tracker_gains(int64_t dt_ms, double tau_ms, double *alpha, double *beta)
{
    const double theta = tau_ms > 0.0 ? exp(-(double)dt_ms / tau_ms) : 0.0;
    *alpha = 1.0 - theta * theta;
    *beta = (1.0 - theta) * (1.0 - theta);
}

void ips_tracker_update(ips_tracker_t *t, const ips_tracker_cfg_t *cfg,
                        const double meas[], int m, int64_t t_ms,
                        const double room[3], double out[])
{
    const int64_t dt_ms = t_ms - t->last_ms;
    if (!t->has_value || dt_ms > cfg->reset_after_ms || dt_ms < 0) {
        /* First fix, or after a long gap: start from the measurement. */
        for (int k = 0; k < 3; k++) t->v[k] = 0.0;
        for (int k = 0; k < m; k++) {
            t->x[k] = clampd(meas[k], 0.0, room[k]);
            out[k] = t->x[k];
        }
        t->has_value = true;
        t->last_ms = t_ms;
        return;
    }
    if (dt_ms > 0) {   /* same timestamp twice: no time has passed, keep the estimate */
        const double dt = (double)dt_ms / 1000.0;
        double alpha, beta;
        ips_tracker_gains(dt_ms, cfg->tau_ms, &alpha, &beta);
        for (int k = 0; k < m; k++) {
            const double pred = t->x[k] + t->v[k] * dt;
            const double r = meas[k] - pred;
            t->x[k] = clampd(pred + alpha * r, 0.0, room[k]);
            t->v[k] = clampd(t->v[k] + (beta / dt) * r,
                             -cfg->max_speed_mps, cfg->max_speed_mps);
        }
    }
    for (int k = 0; k < m; k++) out[k] = t->x[k];
    t->last_ms = t_ms;
}

bool ips_tracker_predict(const ips_tracker_t *t, int m, int64_t t_ms,
                         int64_t max_ahead_ms, const double room[3], double out[])
{
    if (!t->has_value) return false;
    int64_t ahead_ms = t_ms - t->last_ms;
    if (ahead_ms < 0) ahead_ms = 0;
    if (ahead_ms > max_ahead_ms) ahead_ms = max_ahead_ms;
    const double dt = (double)ahead_ms / 1000.0;
    for (int k = 0; k < m; k++) out[k] = clampd(t->x[k] + t->v[k] * dt, 0.0, room[k]);
    return true;
}
