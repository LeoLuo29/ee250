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
 * Adds one sample taken at t_ms and returns the new filtered value.
 * len is the median window (1..IPS_MEDIAN_MAX; 1 = no median), alpha the
 * EMA weight of the new median (0 < alpha <= 1). If the previous sample is
 * older than reset_after_ms, the filter starts over, so an anchor that comes
 * back after an outage isn't blended with stale data.
 */
double ips_filter_add(ips_filter_t *f, double sample, int64_t t_ms, int len,
                      double alpha, int64_t reset_after_ms);

/* True if the filter has a value no older than max_age_ms at now_ms. */
bool ips_filter_fresh(const ips_filter_t *f, int64_t now_ms, int64_t max_age_ms);


typedef struct {
    double alpha;           /* position gain (0..1]: higher = follows faster, jitters more */
    double beta;            /* velocity gain (0..1): higher = reacts faster to speed changes */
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
 * Feeds one solved position meas[0..m-1] (m = 2 for x, y or 3 for x, y, z)
 * taken at t_ms and writes the smoothed position to out[0..m-1]. Per axis:
 * predict x + v*dt, then correct by the error r = meas - prediction:
 *     x = x_pred + alpha * r,   v = v + (beta / dt) * r
 * The result is clamped to 0..room[k].
 */
void ips_tracker_update(ips_tracker_t *t, const ips_tracker_cfg_t *cfg,
                        const double meas[], int m, int64_t t_ms,
                        const double room[3], double out[]);

#ifdef __cplusplus
}
#endif

#endif /* IPS_FILTER_H */
