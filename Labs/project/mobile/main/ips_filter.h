/*
 * Per-anchor range filter (engineering prompt, section 6.1):
 * median over the last IPS_MEDIAN_LEN samples, then an exponential moving
 * average (EMA). The median throws out single wild FTM readings
 * (reflections); the EMA smooths what is left.
 *
 * Pure C, no ESP-IDF dependencies. Mirrored by tools/ips_ref.py.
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

#define IPS_MEDIAN_LEN 5

typedef struct {
    double win[IPS_MEDIAN_LEN]; /* ring buffer of raw samples */
    int count;                  /* samples in the ring (<= IPS_MEDIAN_LEN) */
    int head;                   /* next slot to write */
    double ema;                 /* filtered value */
    bool has_value;
    int64_t last_ms;            /* time of the last accepted sample */
} ips_filter_t;

void ips_filter_reset(ips_filter_t *f);

/*
 * Adds one sample taken at t_ms and returns the new filtered value.
 * alpha is the EMA weight of the new median (0 < alpha <= 1).
 * If the previous sample is older than reset_after_ms, the filter starts
 * over, so an anchor that comes back after an outage isn't blended with
 * stale data.
 */
double ips_filter_add(ips_filter_t *f, double sample, int64_t t_ms,
                      double alpha, int64_t reset_after_ms);

/* True if the filter has a value no older than max_age_ms at now_ms. */
bool ips_filter_fresh(const ips_filter_t *f, int64_t now_ms, int64_t max_age_ms);

#ifdef __cplusplus
}
#endif

#endif /* IPS_FILTER_H */
