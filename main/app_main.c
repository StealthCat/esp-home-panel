#include "board_7c.h"
#include "mqtt_bridge.h"
#include "network.h"
#include "settings.h"
#include "sensors.h"
#include "ui.h"
#include "web_config.h"
#include "ota_update.h"
#include "auto_update.h"
#include "weather.h"
#include "esp_timer.h"
#include "reset_reason.h"
#include "log_buffer.h"
#include "console_stream.h"

#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app";

/*
 * Whether the display started under the last confirmed firmware. New firmware
 * must bring the display up to be confirmed, unless it was already down
 * before the update: a panel with a board fault must stay updatable.
 * Stored with the board profile, outside "panelcfg", so a settings reset keeps it.
 */
static bool display_worked_before(void)
{
    nvs_handle_t nvs;
    uint8_t value = 1;
    if (nvs_open("board", NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_u8(nvs, "display_ok", &value) != ESP_OK) value = 1;
        nvs_close(nvs);
    }
    return value != 0;
}

static void remember_display(bool ok)
{
    if (display_worked_before() == ok) return;
    nvs_handle_t nvs;
    if (nvs_open("board", NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_u8(nvs, "display_ok", ok) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}

void app_main(void)
{
    esp_reset_reason_t reset = esp_reset_reason();
    /* First, so everything this boot logs can be read from the web page. */
    log_buffer_start(panel_reset_reason_text(reset));
    /* One "Certificate validated" line per HTTPS request (every weather poll)
     * pushes everything else out of the device log. Failures still show. */
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
    ota_update_boot_begin();
    if (reset == ESP_RST_BROWNOUT || reset == ESP_RST_PANIC || reset == ESP_RST_INT_WDT ||
        reset == ESP_RST_TASK_WDT || reset == ESP_RST_WDT) {
        ESP_LOGW(TAG, "Last reset: %s", panel_reset_reason_text(reset));
    } else {
        ESP_LOGI(TAG, "Last reset: %s", panel_reset_reason_text(reset));
    }
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }

    ESP_ERROR_CHECK(settings_init());

    /*
     * A board fault (for example an I2C accessory holding the bus) must not
     * become a reboot loop: keep Wi-Fi and the web page running so the panel
     * can still be diagnosed and updated. The settings page shows the fault.
     */
    board_7c_handles_t board;
    err = board_7c_init(&board);
    bool display_ok = err == ESP_OK;
    if (!display_ok) {
        ESP_LOGE(TAG, "Display hardware unavailable (%s); continuing without the screen",
                 esp_err_to_name(err));
    } else {
        /* Bring up the UI before networking for immediate visual feedback
         * even if Wi-Fi or the MQTT broker is unavailable. */
        err = ui_start(board.panel, board.touch);
        display_ok = err == ESP_OK;
        if (!display_ok) ESP_LOGE(TAG, "UI startup failed: %s", esp_err_to_name(err));
    }

    /* Only confirmed firmware updates the record; a boot under test reads it. */
    bool display_gate = display_ok;
    if (!ota_update_boot_pending()) {
        remember_display(display_ok);
    } else if (!display_ok && !display_worked_before()) {
        ESP_LOGW(TAG, "Display was already unavailable before this update; not required to confirm it");
        display_gate = true;
    }

    err = network_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Network startup failed: %s", esp_err_to_name(err));
    }

    ui_set_network_online(network_is_connected());

    bool web_ready = false;
    if (err == ESP_OK) {
        esp_err_t web_err = web_config_start();
        web_ready = web_err == ESP_OK;
        if (web_err != ESP_OK) {
            ESP_LOGE(TAG, "Web configuration startup failed: %s", esp_err_to_name(web_err));
        }
    }

    if (web_ready) auto_update_start();
    if (err == ESP_OK) console_stream_start();
    weather_start();
    bool mqtt_started = false, mqtt_disabled = false;
    int64_t mqtt_retry_us = 0;
    int64_t loop_started_us = esp_timer_get_time();
    while (true) {
        /* This loop polls the sensors and feeds MQTT; it should come round
         * about five times a second. Say so when something held it up. */
        int64_t loop_now_us = esp_timer_get_time();
        if (loop_now_us - loop_started_us > 2000000) {
            ESP_LOGW(TAG, "Main loop was held up for %d ms",
                     (int)((loop_now_us - loop_started_us) / 1000));
        }
        loop_started_us = loop_now_us;
        /* New firmware is confirmed only if the display also came up (or was
         * already down before the update), so a build that breaks the board
         * still rolls back. */
        ota_update_boot_poll(web_ready && display_gate);
        board_7c_service();
        sensors_poll();
        /* Backlight, sleep and wake are driven only by the LVGL display
         * timer (ui_weather.inc), which also owns the wake shield. A second
         * controller here raced it on the IO expander. */
        bool online = network_is_connected();
        ui_set_network_online(online);

        if (online && !mqtt_started && !mqtt_disabled && esp_timer_get_time() >= mqtt_retry_us) {
            const panel_settings_t *settings = settings_get();
            if (settings && settings->mqtt_uri[0] != '\0') {
                esp_err_t mqtt_err = mqtt_bridge_start();
                if (mqtt_err == ESP_OK) {
                    mqtt_started = true;
                } else if (mqtt_err == ESP_ERR_INVALID_ARG || mqtt_err == ESP_ERR_INVALID_STATE) {
                    /* Configuration problem: retrying cannot help until it is fixed. */
                    ESP_LOGE(TAG, "MQTT disabled by configuration: %s", esp_err_to_name(mqtt_err));
                    mqtt_disabled = true;
                } else {
                    ESP_LOGE(TAG, "MQTT startup failed: %s; retrying in 10 s", esp_err_to_name(mqtt_err));
                    mqtt_retry_us = esp_timer_get_time() + 10LL * 1000000;
                }
            } else {
                mqtt_disabled = true;
            }
        }

        if (mqtt_started) {
            mqtt_bridge_poll();
        }

        /* Keep command reconciliation responsive; mqtt_bridge_poll() still
         * rate-limits ordinary state requests to 10 seconds. */
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

