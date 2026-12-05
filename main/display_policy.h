#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "settings.h"

typedef struct {
    int64_t vacant_since_us, touch_until_us;
    int64_t last_touch_us;   /* 0 until the first step, which counts as activity */
    bool vacant_tracking, asleep;
    float filtered_lux;
    bool have_lux;
    uint8_t brightness;
} display_policy_t;

/* True when touch-only hours are enabled and "minute" (0-1439 of the local
 * day) falls in the window. A window may cross midnight; start == end means
 * all day. minute < 0 (clock not set yet) is never inside the window. */
bool display_policy_in_quiet_hours(const panel_settings_t *cfg, int minute);

void display_policy_touch(display_policy_t *state, const panel_settings_t *cfg, int64_t now);

/* local_minute: minute of the local day (0-1439), or -1 while unknown.
 * Inside touch-only hours the screen turns off quiet_idle_seconds after the
 * last touch and only a touch wakes it; presence is ignored. */
uint8_t display_policy_step(display_policy_t *state, const panel_settings_t *cfg,
    int64_t now, bool presence_valid, bool occupied, bool lux_valid, float lux, bool pwm,
    int local_minute);
