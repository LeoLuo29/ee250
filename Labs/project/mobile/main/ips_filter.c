/*
 * Per-anchor median + EMA filter: see ips_filter.h.
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include "ips_filter.h"

#include <string.h>

void ips_filter_reset(ips_filter_t *f)
{
    memset(f, 0, sizeof(*f));
}

/* Median of the ring's contents (insertion sort on a copy: at most 5 items). */
static double median(const ips_filter_t *f)
{
    double v[IPS_MEDIAN_LEN];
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

double ips_filter_add(ips_filter_t *f, double sample, int64_t t_ms,
                      double alpha, int64_t reset_after_ms)
{
    if (f->has_value && t_ms - f->last_ms > reset_after_ms) {
        ips_filter_reset(f);
    }
    f->win[f->head] = sample;
    f->head = (f->head + 1) % IPS_MEDIAN_LEN;
    if (f->count < IPS_MEDIAN_LEN) f->count++;

    const double med = median(f);
    f->ema = f->has_value ? alpha * med + (1.0 - alpha) * f->ema : med;
    f->has_value = true;
    f->last_ms = t_ms;
    return f->ema;
}

bool ips_filter_fresh(const ips_filter_t *f, int64_t now_ms, int64_t max_age_ms)
{
    return f->has_value && now_ms - f->last_ms <= max_age_ms;
}
