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

#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app";

void app_main(void)
{
    ota_update_boot_begin();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }

    ESP_ERROR_CHECK(settings_init());

    board_7c_handles_t board;
    ESP_ERROR_CHECK(board_7c_init(&board));

    /*
     * Bring up the UI before networking. This gives immediate visual feedback
     * even if Wi-Fi or the MQTT broker is unavailable.
     */
    ESP_ERROR_CHECK(ui_start(board.panel, board.touch));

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
    weather_start();
    bool mqtt_started = false, mqtt_disabled = false;
    int64_t mqtt_retry_us = 0;
    while (true) {
        ota_update_boot_poll(web_ready);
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

