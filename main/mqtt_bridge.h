#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t mqtt_bridge_start(void);
void mqtt_bridge_poll(void);
/* Called by the serial HTTP server. Caller frees the returned JSON page. */
char *mqtt_bridge_entity_page(unsigned offset);

/* Start/stop HA ambient-lux feedback for one light; false if offline. */
bool mqtt_bridge_light_auto(bool strip, bool enabled, float lux_target);

void mqtt_bridge_tapo_power(bool on);
void mqtt_bridge_tapo_brightness(uint8_t percent);
void mqtt_bridge_tapo_rgb(uint8_t r, uint8_t g, uint8_t b);

void mqtt_bridge_overhead_power(bool on);
void mqtt_bridge_overhead_brightness(uint8_t percent);

void mqtt_bridge_fan_power(bool on);

void mqtt_bridge_echo_volume(uint8_t percent);
void mqtt_bridge_echo_mute(bool muted, uint8_t target_volume);
void mqtt_bridge_echo_play_pause(bool playing);
void mqtt_bridge_echo_track(bool next);

#ifdef __cplusplus
}
#endif

