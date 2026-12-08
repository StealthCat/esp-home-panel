#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ui_start(esp_lcd_panel_handle_t panel, esp_lcd_touch_handle_t touch);

void ui_set_network_online(bool online);
void ui_set_mqtt_online(bool online);

/* Whether Home Assistant can reach the entity behind a control. */
typedef enum { UI_CONTROL_TAPO, UI_CONTROL_OVERHEAD, UI_CONTROL_FAN, UI_CONTROL_ALEXA, UI_CONTROL_COUNT } ui_control_t;
void ui_set_control_available(ui_control_t control, bool available);

void ui_apply_tapo_state(bool on, uint8_t brightness, uint8_t r, uint8_t g, uint8_t b);
void ui_apply_overhead_state(bool on, uint8_t brightness);
void ui_apply_fan_state(bool on);
void ui_apply_echo_state(uint8_t volume, bool muted, bool playing,
                         const char *title, const char *artist);
/* Track text only; leaves volume, mute and play/pause as they are. */
void ui_apply_echo_media(const char *title, const char *artist);

#ifdef __cplusplus
}
#endif
