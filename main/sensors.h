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
/* Why the light sensor is, or is not, available. Points to a static string. */
const char *sensors_ambient_light_status(void);
