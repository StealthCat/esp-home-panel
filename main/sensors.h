#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool available;
    float lux;
    int64_t sampled_us;
} ambient_light_reading_t;

/* Called from the application loop; never waits for an integration cycle. */
void sensors_poll(void);
ambient_light_reading_t sensors_ambient_light(void);
/*
 * While a light is held at a lux target (Auto), each reading produces one
 * brightness correction, so the configured interval would make it slow to
 * react. Fast mode samples and reports every SENSORS_FAST_INTERVAL_SECONDS
 * unless the configured interval is already shorter. Not faster than that:
 * a correction must take effect at the lamp before the next reading.
 */
#define SENSORS_FAST_INTERVAL_SECONDS 2
void sensors_ambient_light_fast(bool fast);
/* Seconds between readings right now: the setting, or the fast interval. */
unsigned sensors_ambient_light_interval_seconds(void);
/* Why the light sensor is, or is not, available. Points to a static string. */
const char *sensors_ambient_light_status(void);
