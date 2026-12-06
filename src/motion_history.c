/*
 * motion_history.c — per-millisecond motion buckets for km.catch_xy.
 */
#include "motion_history.h"

#include <string.h>
#include <time.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

#define MASK (MOTION_HISTORY_SLOTS - 1u)

void motion_history_init(motion_history_t *h) {
    memset(h, 0, sizeof(*h));
}

void motion_history_add(motion_history_t *h, uint32_t now_ms,
                        int32_t dx, int32_t dy, bool software) {
    uint32_t i = now_ms & MASK;
    if (!h->used[i] || h->stamp[i] != now_ms) {
        h->used[i]  = true;
        h->stamp[i] = now_ms;
        h->hw_x[i] = h->hw_y[i] = h->sw_x[i] = h->sw_y[i] = 0;
    }
    if (software) { h->sw_x[i] += dx; h->sw_y[i] += dy; }
    else          { h->hw_x[i] += dx; h->hw_y[i] += dy; }
}

static int32_t sat32(int64_t v) {
    if (v > INT32_MAX) return INT32_MAX;
    if (v < INT32_MIN) return INT32_MIN;
    return (int32_t)v;
}

void motion_history_sum(const motion_history_t *h, uint32_t now_ms,
                        uint32_t dur_ms, bool include_sw,
                        int32_t *x, int32_t *y) {
    int64_t sx = 0, sy = 0;
    if (dur_ms > 1000u) dur_ms = 1000u;
    for (uint32_t k = 0; k < dur_ms; k++) {
        uint32_t t = now_ms - k;
        uint32_t i = t & MASK;
        if (!h->used[i] || h->stamp[i] != t) continue;
        sx += h->hw_x[i];
        sy += h->hw_y[i];
        if (include_sw) { sx += h->sw_x[i]; sy += h->sw_y[i]; }
    }
    if (x) *x = sat32(sx);
    if (y) *y = sat32(sy);
}

#ifndef MOTION_HISTORY_EXTERNAL_CLOCK   /* tests supply their own clock */
uint32_t motion_history_now_ms(void) {
#ifdef _WIN32
    return (uint32_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL +
                      (uint64_t)ts.tv_nsec / 1000000ULL);
#endif
}
#endif
