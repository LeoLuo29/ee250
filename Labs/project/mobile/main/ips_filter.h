/*
 * Filters (engineering prompt, section 6.1), pure C, no ESP-IDF
 * dependencies. Mirrored by tools/ips_ref.py.
 *
 * 1. Per-anchor range filter: median over the last `len` samples, then an
 *    exponential moving average (EMA). The median throws out single wild FTM
 *    readings (reflections); the EMA smooths what is left.
 * 2. Position tracker: an alpha-beta filter on each axis of the solved
 *    position. It keeps a position AND a velocity estimate, so it smooths
 *    jitter without trailing behind a moving mobile the way a plain average
 *    does (think: an EMA with a velocity term).
 *
 * Both are set by a time constant in ms, not a weight per sample: each
 * update's weight comes from the time since the last one. So the smoothing
 * lasts the same number of seconds whether positions come at 4 Hz or 14 Hz.
 * (With a fixed weight per sample, 3.5x more updates per second meant 3.5x
 * less smoothing, which is why 14 Hz looked jumpier than 4 Hz.)
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#ifndef IPS_FILTER_H
#define IPS_FILTER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IPS_MEDIAN_MAX 7   /* largest supported median window */

typedef struct {
    double win[IPS_MEDIAN_MAX]; /* ring buffer of raw samples */
    int count;                  /* samples in the ring (<= len) */
    int head;                   /* next slot to write */
    double ema;                 /* filtered value */
    bool has_value;
    int64_t last_ms;            /* time of the last accepted sample */
} ips_filter_t;

void ips_filter_reset(ips_filter_t *f);

/*
 * Weight of a new sample in an EMA with time constant tau_ms, dt_ms after the
 * previous one: 1 - exp(-dt / tau). tau_ms <= 0 means no smoothing (1).
 */
double ips_ema_weight(int64_t dt_ms, double tau_ms);

/*
 * Adds one sample taken at t_ms and returns the new filtered value.
 * len is the median window (1..IPS_MEDIAN_MAX; 1 = no median), tau_ms the
 * EMA time constant (0 = no EMA). If the previous sample is older than
 * reset_after_ms, the filter starts over, so an anchor that comes back after
 * an outage isn't blended with stale data.
 */
double ips_filter_add(ips_filter_t *f, double sample, int64_t t_ms, int len,
                      double tau_ms, int64_t reset_after_ms);

/* True if the filter has a value no older than max_age_ms at now_ms. */
bool ips_filter_fresh(const ips_filter_t *f, int64_t now_ms, int64_t max_age_ms);


typedef struct {
    double tau_ms;          /* time constant: higher = smoother, but slower to follow */
    double max_speed_mps;   /* the velocity estimate is limited to +-this */
    int64_t reset_after_ms; /* a longer gap than this: start over from the next fix */
} ips_tracker_cfg_t;

typedef struct {
    bool has_value;
    int64_t last_ms;
    double x[3];            /* smoothed position */
    double v[3];            /* velocity estimate, m/s */
} ips_tracker_t;

void ips_tracker_reset(ips_tracker_t *t);

/*
 * Gains of a critically damped alpha-beta filter with time constant tau_ms,
 * for an update dt_ms after the last: theta = exp(-dt / tau),
 * alpha = 1 - theta^2, beta = (1 - theta)^2. tau_ms <= 0: alpha = beta = 1.
 */
void ips_tracker_gains(int64_t dt_ms, double tau_ms, double *alpha, double *beta);

/*
 * Feeds one solved position meas[0..m-1] (m = 2 for x, y or 3 for x, y, z)
 * taken at t_ms and writes the smoothed position to out[0..m-1]. Per axis:
 * predict x + v*dt, then correct by the error r = meas - prediction:
 *     x = x_pred + alpha * r,   v = v + (beta / dt) * r
 * with alpha, beta from ips_tracker_gains(dt). The result is clamped to
 * 0..room[k]. A fix with the same timestamp as the last one changes nothing.
 */
void ips_tracker_update(ips_tracker_t *t, const ips_tracker_cfg_t *cfg,
                        const double meas[], int m, int64_t t_ms,
                        const double room[3], double out[]);

/*
 * Where the tracker expects the mobile at t_ms, without changing it:
 * x + v * dt per axis, dt = t_ms - (time of the last fix), limited to
 * 0..max_ahead_ms so a lost mobile doesn't drift off; clamped to the room.
 * Returns false (out untouched) if the tracker has no fix yet.
 */
bool ips_tracker_predict(const ips_tracker_t *t, int m, int64_t t_ms,
                         int64_t max_ahead_ms, const double room[3], double out[]);

#ifdef __cplusplus
}
#endif

#endif /* IPS_FILTER_H */
