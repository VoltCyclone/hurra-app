/*
 * motion_history.h — recent x/y input, bucketed per millisecond, for
 * km.catch_xy.
 *
 * Spec ("Catch XY"): km.catch_xy(duration, include_sw) replies at once with
 * the x/y input summed over the LAST `duration` milliseconds (0..1000):
 * physical input only, or physical plus software input when include_sw is 1.
 * The bridge records physical motion from the firmware's physical-only
 * telemetry and software motion from the moves it sends, and sums the
 * buckets that fall in (now - duration, now].
 */
#ifndef HURRA_MOTION_HISTORY_H
#define HURRA_MOTION_HISTORY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Power of two, larger than the 1000 ms catch_xy maximum. */
#define MOTION_HISTORY_SLOTS 1024u

typedef struct {
    uint32_t stamp[MOTION_HISTORY_SLOTS];   /* ms the bucket belongs to */
    bool     used [MOTION_HISTORY_SLOTS];
    int32_t  hw_x [MOTION_HISTORY_SLOTS];
    int32_t  hw_y [MOTION_HISTORY_SLOTS];
    int32_t  sw_x [MOTION_HISTORY_SLOTS];
    int32_t  sw_y [MOTION_HISTORY_SLOTS];
} motion_history_t;

void motion_history_init(motion_history_t *h);

/* Record motion at time now_ms. software: true for input the host sent,
 * false for physical input. */
void motion_history_add(motion_history_t *h, uint32_t now_ms,
                        int32_t dx, int32_t dy, bool software);

/* Sum the motion recorded in (now_ms - dur_ms, now_ms]. dur_ms is clamped
 * to 1000. Sums saturate at the int32 range. */
void motion_history_sum(const motion_history_t *h, uint32_t now_ms,
                        uint32_t dur_ms, bool include_sw,
                        int32_t *x, int32_t *y);

/* Monotonic milliseconds. */
uint32_t motion_history_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* HURRA_MOTION_HISTORY_H */
