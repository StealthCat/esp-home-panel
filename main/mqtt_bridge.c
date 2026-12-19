#include "mqtt_bridge.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "settings.h"
#include "sensors.h"
#include "c4001.h"
#include "ui.h"

static const char *TAG = "mqtt_bridge";

static esp_mqtt_client_handle_t s_client;
static bool s_connected;
static int64_t s_last_state_request_us;
static char s_client_id[64];

static char *s_topic_state_tapo;
static char *s_topic_state_overhead;
static char *s_topic_state_fan;
static char *s_topic_state_echo;

static char *s_topic_cmd_tapo;
static char *s_topic_cmd_overhead;
static char *s_topic_cmd_fan;
static char *s_topic_cmd_echo;

static char *s_topic_root;
static char *s_topic_availability;
static char *s_topic_request_state;
static char *s_topic_entity_request;
static char *s_topic_entity_page;
static char *s_topic_refresh_command;
static char *s_topic_changed; /* shared by all panels: an entity changed */
static volatile bool s_state_nudged;

static char *s_topic_presence;
static char *s_topic_presence_availability;
static char *s_discovery_presence_config;
static int64_t s_last_presence_publish_us;
static char *s_topic_lux;
static char *s_topic_lux_availability;
static char *s_discovery_lux_config;
static int64_t s_last_sensor_publish_us;
static char *s_topic_ha_status;
static char *s_discovery_connection_config;
static char *s_discovery_refresh_config;
static char *s_discovery_tapo_event_config;
static char *s_discovery_overhead_event_config;
static char *s_discovery_fan_event_config;
static char *s_discovery_echo_event_config;

typedef enum {
    CONTROL_TAPO = 0,
    CONTROL_OVERHEAD,
    CONTROL_FAN,
    CONTROL_ALEXA,
    CONTROL_COUNT,
} control_id_t;

/*
 * A touched control shows its new value at once. Home Assistant's view lags:
 * a light or speaker can take seconds to report the change, and until then
 * every state message still carries the old value. Such messages must not
 * snap the control back.
 *
 * After a local command, state for that control is ignored until it agrees
 * with what was commanded (confirmed) or STATE_HOLD_MAX_US has passed (the
 * command did not take effect: show the truth). Everything is ignored for the
 * first STATE_HOLD_MIN_US, which also covers commands with nothing to compare
 * (colour, next track). Meanwhile state is requested again at intervals.
 */
#define STATE_HOLD_MIN_US      (900LL * 1000LL)
#define STATE_HOLD_MAX_US      (6000LL * 1000LL)
#define STATE_REFRESH_DELAY_US (1200LL * 1000LL)
#define STATE_NUDGE_MIN_INTERVAL_US (2000LL * 1000LL)
#define STATE_LEVEL_TOLERANCE  2 /* percent: Home Assistant rounds via 0-255 */

typedef struct {
    int64_t min_until_us, max_until_us;
    int on;    /* expected on/playing: 0, 1, or -1 for no expectation */
    int level; /* expected brightness/volume percent, or -1 */
} state_hold_t;
static state_hold_t s_state_hold[CONTROL_COUNT];
static int64_t s_state_refresh_due_us;

static void note_local_command(control_id_t control)
{
    if (!s_connected || control < 0 || control >= CONTROL_COUNT) {
        return;
    }

    int64_t now = esp_timer_get_time();
    s_state_hold[control] = (state_hold_t){
        .min_until_us = now + STATE_HOLD_MIN_US, .max_until_us = now + STATE_HOLD_MIN_US,
        .on = -1, .level = -1,
    };
    s_state_refresh_due_us = now + STATE_REFRESH_DELAY_US;
}

/* Call after note_local_command(): what Home Assistant should report once the
 * command has taken effect. Pass -1 for a field the command does not set. */
static void expect_state(control_id_t control, int on, int level)
{
    if (!s_connected || control < 0 || control >= CONTROL_COUNT) return;
    s_state_hold[control].on = on;
    s_state_hold[control].level = level;
    s_state_hold[control].max_until_us = esp_timer_get_time() + STATE_HOLD_MAX_US;
}

static bool state_hold_active(void)
{
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < CONTROL_COUNT; ++i) {
        if (now < s_state_hold[i].max_until_us) return true;
    }
    return false;
}

static bool state_update_is_held(control_id_t control, const char *topic, bool on, int level)
{
    if (control < 0 || control >= CONTROL_COUNT) {
        return false;
    }

    state_hold_t *hold = &s_state_hold[control];
    int64_t now = esp_timer_get_time();
    if (now >= hold->max_until_us) {
        return false;
    }
    if (now >= hold->min_until_us) {
        bool on_matches = hold->on < 0 || (hold->on != 0) == on;
        /* A light that is off reports no meaningful brightness. */
        bool level_matches = hold->level < 0 || hold->on == 0 ||
            (level >= hold->level - STATE_LEVEL_TOLERANCE && level <= hold->level + STATE_LEVEL_TOLERANCE);
        if (on_matches && level_matches) {
            hold->max_until_us = 0; /* confirmed */
            return false;
        }
    }

    ESP_LOGI(TAG, "MQTT state ignored until the local change is confirmed: control=%d topic=%s remaining=%lld ms",
             (int)control, topic ? topic : "(unknown)", (hold->max_until_us - now) / 1000LL);
    return true;
}

static uint8_t clamp_pct(int value)
{
    if (value < 0) return 0;
    if (value > 100) return 100;
    return (uint8_t)value;
}

static uint8_t clamp_u8(int value)
{
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t)value;
}

static char *alloc_string(size_t len)
{
    char *value = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!value) {
        value = malloc(len);
    }
    return value;
}

static char *make_topic(const char *base, const char *suffix)
{
    size_t len = strlen(base) + strlen(suffix) + 1;
    char *topic = alloc_string(len);
    if (!topic) {
        return NULL;
    }

    snprintf(topic, len, "%s%s", base, suffix);
    return topic;
}

static char *make_discovery_topic(const char *prefix,
                                  const char *component,
                                  const char *panel_id,
                                  const char *suffix)
{
    const char *object_prefix = "esp_home_panel_";
    size_t len = strlen(prefix) + 1 + strlen(component) + 1 +
                 strlen(object_prefix) + strlen(panel_id) + 1 +
                 strlen(suffix) + strlen("/config") + 1;

    char *topic = alloc_string(len);
    if (!topic) {
        return NULL;
    }

    snprintf(topic, len, "%s/%s/%s%s_%s/config",
             prefix, component, object_prefix, panel_id, suffix);
    return topic;
}

static esp_err_t build_topics(const panel_settings_t *settings)
{
    const char *base = settings->mqtt_base_topic;
    const char *panel_id = settings->panel_id;
    const char *discovery = settings->mqtt_discovery_prefix;

    /* Settings only change across a reboot, so topics are built once.
     * Entries that already exist are kept when a failed start is retried. */
    if (!s_topic_root) {
        size_t root_len = strlen(base) + 1 + strlen(panel_id) + 1;
        s_topic_root = alloc_string(root_len);
        if (!s_topic_root) {
            return ESP_ERR_NO_MEM;
        }
        snprintf(s_topic_root, root_len, "%s/%s", base, panel_id);
    }

#define MAKE_TOPIC(dst, suffix) do { \
        if (!dst) dst = make_topic(s_topic_root, suffix); \
        if (!dst) return ESP_ERR_NO_MEM; \
    } while (0)
#define MAKE_DISCOVERY(dst, component, suffix) do { \
        if (!dst) dst = make_discovery_topic(discovery, component, panel_id, suffix); \
        if (!dst) return ESP_ERR_NO_MEM; \
    } while (0)

    if (!s_topic_changed) s_topic_changed = make_topic(base, "/changed");
    if (!s_topic_changed) return ESP_ERR_NO_MEM;
    MAKE_TOPIC(s_topic_state_tapo, "/state/tapo");
    MAKE_TOPIC(s_topic_state_overhead, "/state/overhead");
    MAKE_TOPIC(s_topic_state_fan, "/state/fan");
    MAKE_TOPIC(s_topic_state_echo, "/state/echo");

    MAKE_TOPIC(s_topic_cmd_tapo, "/cmd/tapo");
    MAKE_TOPIC(s_topic_cmd_overhead, "/cmd/overhead");
    MAKE_TOPIC(s_topic_cmd_fan, "/cmd/fan");
    MAKE_TOPIC(s_topic_cmd_echo, "/cmd/echo");

    MAKE_TOPIC(s_topic_presence, "/sensor/occupancy/state");
    MAKE_TOPIC(s_topic_presence_availability, "/sensor/occupancy/availability");
    MAKE_TOPIC(s_topic_lux, "/sensor/illuminance/state");
    MAKE_TOPIC(s_topic_lux_availability, "/sensor/illuminance/availability");
    MAKE_TOPIC(s_topic_availability, "/availability");
    MAKE_TOPIC(s_topic_entity_request, "/request_entities");
    MAKE_TOPIC(s_topic_entity_page, "/entity_page");
    MAKE_TOPIC(s_topic_request_state, "/request_state");
    MAKE_TOPIC(s_topic_refresh_command, "/control/refresh");

#undef MAKE_TOPIC

    if (!s_topic_ha_status) s_topic_ha_status = make_topic(discovery, "/status");
    if (!s_topic_ha_status) return ESP_ERR_NO_MEM;

    MAKE_DISCOVERY(s_discovery_presence_config, "binary_sensor", "occupancy");
    MAKE_DISCOVERY(s_discovery_lux_config, "sensor", "illuminance");
    MAKE_DISCOVERY(s_discovery_connection_config, "binary_sensor", "connection");
    MAKE_DISCOVERY(s_discovery_refresh_config, "button", "refresh");
    MAKE_DISCOVERY(s_discovery_tapo_event_config, "event", "tapo");
    MAKE_DISCOVERY(s_discovery_overhead_event_config, "event", "overhead");
    MAKE_DISCOVERY(s_discovery_fan_event_config, "event", "fan");
    MAKE_DISCOVERY(s_discovery_echo_event_config, "event", "echo");

#undef MAKE_DISCOVERY

    return ESP_OK;
}

static int mqtt_publish_logged(const char *topic,
                               const char *payload,
                               int qos,
                               int retain)
{
    if (!s_client || !topic) {
        ESP_LOGE(TAG, "MQTT TX refused: client/topic unavailable");
        return -1;
    }

    const char *safe_payload = payload ? payload : "";
    int msg_id = esp_mqtt_client_publish(
        s_client, topic, safe_payload, 0, qos, retain);

    ESP_LOGI(TAG,
             "MQTT TX PUBLISH msg_id=%d qos=%d retain=%d topic=\"%s\" payload=%s",
             msg_id, qos, retain, topic, safe_payload);
    return msg_id;
}

/* For periodic repeats of an unchanged value. */
static int mqtt_publish_quiet(const char *topic, const char *payload, int qos, int retain)
{
    if (!s_client || !topic) return -1;
    return esp_mqtt_client_publish(s_client, topic, payload ? payload : "", 0, qos, retain);
}

static int mqtt_subscribe_logged(const char *topic, int qos)
{
    if (!s_client || !topic) {
        ESP_LOGE(TAG, "MQTT SUBSCRIBE refused: client/topic unavailable");
        return -1;
    }

    int msg_id = esp_mqtt_client_subscribe(s_client, topic, qos);
    ESP_LOGI(TAG, "MQTT TX SUBSCRIBE msg_id=%d qos=%d topic=\"%s\"",
             msg_id, qos, topic);
    return msg_id;
}

static bool topic_equals(const esp_mqtt_event_handle_t event, const char *expected)
{
    if (!event || !event->topic || !expected) return false;
    size_t len = strlen(expected);
    return event->topic_len == (int)len && memcmp(event->topic, expected, len) == 0;
}

static bool payload_equals(const esp_mqtt_event_handle_t event, const char *expected)
{
    if (!event || !event->data || !expected) return false;
    size_t len = strlen(expected);
    return event->data_len == (int)len && memcmp(event->data, expected, len) == 0;
}

static bool json_bool(cJSON *root, const char *name, bool fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsBool(item)) return fallback;
    return cJSON_IsTrue(item);
}

static int json_int(cJSON *root, const char *name, int fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsNumber(item)) return fallback;
    return item->valueint;
}

static const char *json_string(cJSON *root, const char *name)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsString(item) || !item->valuestring) {
        return "";
    }
    return item->valuestring;
}

/*
 * Home Assistant answers every state poll with all four controls, changed or
 * not. Remember what each control last reported so that only a change reaches
 * the device log. The state is still applied every time.
 */
#define RX_STATE_SLOTS 4
static struct { bool seen; int len; uint32_t hash; } s_rx_last[RX_STATE_SLOTS];
static bool s_rx_repeat; /* the message being handled repeats the last one */

static void rx_repeat_reset(void)
{
    memset(s_rx_last, 0, sizeof(s_rx_last));
    s_rx_repeat = false;
}

static bool rx_state_repeats(int slot, const char *data, int len)
{
    if (slot < 0 || slot >= RX_STATE_SLOTS || !data || len < 0) return false;
    uint32_t hash = 2166136261u; /* FNV-1a */
    for (int i = 0; i < len; ++i) hash = (hash ^ (uint8_t)data[i]) * 16777619u;
    bool repeat = s_rx_last[slot].seen && s_rx_last[slot].len == len && s_rx_last[slot].hash == hash;
    s_rx_last[slot].seen = true;
    s_rx_last[slot].len = len;
    s_rx_last[slot].hash = hash;
    return repeat;
}

static void handle_state_message(esp_mqtt_event_handle_t event)
{
    cJSON *root = cJSON_ParseWithLength(event->data, event->data_len);
    if (!root) {
        ESP_LOGW(TAG, "MQTT state JSON invalid on topic=%.*s payload=%.*s",
                 event->topic_len, event->topic,
                 event->data_len, event->data);
        return;
    }

    if (topic_equals(event, s_topic_state_tapo)) {
        /* Bridges before 1.7.3 do not report availability. */
        ui_set_control_available(UI_CONTROL_TAPO, json_bool(root, "available", true));
        bool on = json_bool(root, "on", false);
        uint8_t brightness = clamp_pct(json_int(root, "brightness", 0));
        if (state_update_is_held(CONTROL_TAPO, s_topic_state_tapo, on, brightness)) {
            cJSON_Delete(root);
            return;
        }
        uint8_t r = clamp_u8(json_int(root, "r", 255));
        uint8_t g = clamp_u8(json_int(root, "g", 255));
        uint8_t b = clamp_u8(json_int(root, "b", 255));
        if (!s_rx_repeat) ESP_LOGI(TAG, "MQTT APPLY tapo on=%d brightness=%u rgb=%u,%u,%u",
                 on, brightness, r, g, b);
        ui_apply_tapo_state(on, brightness, r, g, b);
    } else if (topic_equals(event, s_topic_state_overhead)) {
        /* Bridges before 1.7.3 do not report availability. */
        ui_set_control_available(UI_CONTROL_OVERHEAD, json_bool(root, "available", true));
        bool on = json_bool(root, "on", false);
        uint8_t brightness = clamp_pct(json_int(root, "brightness", 0));
        if (state_update_is_held(CONTROL_OVERHEAD, s_topic_state_overhead, on, brightness)) {
            cJSON_Delete(root);
            return;
        }
        if (!s_rx_repeat) ESP_LOGI(TAG, "MQTT APPLY overhead on=%d brightness=%u", on, brightness);
        ui_apply_overhead_state(on, brightness);
    } else if (topic_equals(event, s_topic_state_fan)) {
        /* Bridges before 1.7.3 do not report availability. */
        ui_set_control_available(UI_CONTROL_FAN, json_bool(root, "available", true));
        bool on = json_bool(root, "on", false);
        if (state_update_is_held(CONTROL_FAN, s_topic_state_fan, on, -1)) {
            cJSON_Delete(root);
            return;
        }
        if (!s_rx_repeat) ESP_LOGI(TAG, "MQTT APPLY fan on=%d", on);
        ui_apply_fan_state(on);
    } else if (topic_equals(event, s_topic_state_echo)) {
        /* Bridges before 1.7.3 do not report availability. */
        ui_set_control_available(UI_CONTROL_ALEXA, json_bool(root, "available", true));
        uint8_t volume = clamp_pct(json_int(root, "volume", 0));
        bool muted = json_bool(root, "muted", false);
        bool playing = json_bool(root, "playing", false);
        const char *title = json_string(root, "title");
        const char *artist = json_string(root, "artist");
        if (!artist[0]) artist = json_string(root, "author");
        if (state_update_is_held(CONTROL_ALEXA, s_topic_state_echo, playing, volume)) {
            /* The hold protects what was touched, not the track text. */
            ui_apply_echo_media(title, artist);
            cJSON_Delete(root);
            return;
        }
        if (!s_rx_repeat) ESP_LOGI(TAG,
                 "MQTT APPLY alexa volume=%u muted=%d playing=%d title=\"%s\" artist=\"%s\"",
                 volume, muted, playing, title, artist);
        ui_apply_echo_state(volume, muted, playing, title, artist);
    }

    cJSON_Delete(root);
}

static void add_device_info(cJSON *root, const panel_settings_t *settings)
{
    cJSON *device = cJSON_AddObjectToObject(root, "device");
    if (!device) return;

    char identifier[80];
    char name[96];
    snprintf(identifier, sizeof(identifier), "esp_home_panel_%s", settings->panel_id);
    snprintf(name, sizeof(name), "ESP Home Panel %s", settings->panel_id);

    cJSON *identifiers = cJSON_AddArrayToObject(device, "identifiers");
    if (identifiers) {
        cJSON_AddItemToArray(identifiers, cJSON_CreateString(identifier));
    }

    cJSON_AddStringToObject(device, "name", name);
    cJSON_AddStringToObject(device, "manufacturer", "StealthCat");
    cJSON_AddStringToObject(device, "model", "ESP32-S3 Touch LCD Home Panel");
}

static void add_unique_id(cJSON *root,
                          const panel_settings_t *settings,
                          const char *suffix)
{
    char unique_id[96];
    snprintf(unique_id, sizeof(unique_id),
             "esp_home_panel_%s_%s", settings->panel_id, suffix);
    cJSON_AddStringToObject(root, "unique_id", unique_id);
}

static void publish_discovery_json(const char *topic, cJSON *root)
{
    char *payload = cJSON_PrintUnformatted(root);
    if (!payload) {
        ESP_LOGE(TAG, "Unable to encode Home Assistant discovery payload for %s", topic);
        return;
    }

    mqtt_publish_logged(topic, payload, 1, 1);
    free(payload);
}

/* Like occupancy: measurements repeat every interval and the retained
 * availability rarely changes, so only an availability change is logged and
 * sent. announce: send and log everything (new broker session, discovery). */
static void publish_ambient_light(bool announce)
{
    static int8_t last_available = -1;
    const panel_settings_t *cfg = settings_get();
    if (!s_connected || !cfg || !cfg->ambient_light_enabled) return;
    ambient_light_reading_t reading = sensors_ambient_light();
    int64_t now = esp_timer_get_time();
    bool available = reading.available &&
        now - reading.sampled_us <= (int64_t)(cfg->sensor_interval_seconds * 3 + 5) * 1000000;
    if (available) {
        char value[32];
        snprintf(value, sizeof(value), "%.2f", (double)reading.lux);
        /* Unretained measurements prevent replay of stale lux after HA restart. */
        if (announce || last_available != 1) {
            mqtt_publish_logged(s_topic_lux, value, 1, 0);
        } else {
            mqtt_publish_quiet(s_topic_lux, value, 1, 0);
        }
    }
    if (announce || last_available != available) {
        mqtt_publish_logged(s_topic_lux_availability, available ? "online" : "offline", 1, 1);
    }
    last_available = available;
}

static void publish_ambient_light_discovery(const panel_settings_t *cfg)
{
    if (!cfg->ambient_light_enabled) {
        mqtt_publish_logged(s_discovery_lux_config, "", 1, 1);
        mqtt_publish_logged(s_topic_lux, "", 1, 1);
        mqtt_publish_logged(s_topic_lux_availability, "offline", 1, 1);
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "name", "Ambient light");
    add_unique_id(root, cfg, "illuminance");
    add_device_info(root, cfg);
    cJSON_AddStringToObject(root, "state_topic", s_topic_lux);
    cJSON_AddStringToObject(root, "device_class", "illuminance");
    cJSON_AddStringToObject(root, "state_class", "measurement");
    cJSON_AddStringToObject(root, "unit_of_measurement", "lx");
    cJSON_AddNumberToObject(root, "expire_after", cfg->sensor_interval_seconds * 3 + 5);
    cJSON_AddStringToObject(root, "availability_mode", "all");
    cJSON *availability = cJSON_AddArrayToObject(root, "availability");
    const char *topics[] = {s_topic_availability, s_topic_lux_availability};
    for (int i = 0; i < 2; ++i) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "topic", topics[i]);
        cJSON_AddItemToArray(availability, item);
    }
    publish_discovery_json(s_discovery_lux_config, root);
    cJSON_Delete(root);
    publish_ambient_light(true);
}

/* Occupancy state is repeated every second because Home Assistant expires it
 * after five. Only changes are logged, and the retained availability is sent
 * only when it changes: otherwise these two messages fill the device log.
 * announce: send and log everything (new broker session, discovery). */
static void publish_presence(bool announce)
{
    static int8_t last_occupied = -1, last_available = -1;
    const panel_settings_t *cfg = settings_get();
    if (!s_connected || !cfg || !cfg->presence_enabled) return;
    presence_reading_t reading = c4001_reading();
    bool available = reading.available && esp_timer_get_time() - reading.sampled_us <= 3000000;
    if (available) {
        const char *state = reading.occupied ? "ON" : "OFF";
        if (announce || last_occupied != reading.occupied) {
            mqtt_publish_logged(s_topic_presence, state, 1, 0);
        } else {
            mqtt_publish_quiet(s_topic_presence, state, 1, 0);
        }
        last_occupied = reading.occupied;
    } else {
        last_occupied = -1;
    }
    if (announce || last_available != available) {
        mqtt_publish_logged(s_topic_presence_availability, available ? "online" : "offline", 1, 1);
    }
    last_available = available;
}

static void publish_presence_discovery(const panel_settings_t *cfg)
{
    if (!cfg->presence_enabled) {
        mqtt_publish_logged(s_discovery_presence_config, "", 1, 1);
        mqtt_publish_logged(s_topic_presence, "", 1, 1);
        mqtt_publish_logged(s_topic_presence_availability, "offline", 1, 1);
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "name", "Occupancy");
    add_unique_id(root, cfg, "occupancy");
    add_device_info(root, cfg);
    cJSON_AddStringToObject(root, "state_topic", s_topic_presence);
    cJSON_AddStringToObject(root, "device_class", "occupancy");
    cJSON_AddStringToObject(root, "payload_on", "ON");
    cJSON_AddStringToObject(root, "payload_off", "OFF");
    cJSON_AddNumberToObject(root, "expire_after", 5);
    cJSON_AddStringToObject(root, "availability_mode", "all");
    cJSON *availability = cJSON_AddArrayToObject(root, "availability");
    const char *topics[] = {s_topic_availability, s_topic_presence_availability};
    for (int i = 0; i < 2; ++i) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "topic", topics[i]);
        cJSON_AddItemToArray(availability, item);
    }
    publish_discovery_json(s_discovery_presence_config, root);
    cJSON_Delete(root);
    publish_presence(true);
}

static void publish_home_assistant_discovery(void)
{
    if (!s_connected) return;

    const panel_settings_t *settings = settings_get();
    if (!settings || settings->mqtt_discovery_prefix[0] == '\0') {
        return;
    }

    ESP_LOGI(TAG,
             "Publishing Home Assistant MQTT discovery prefix=\"%s\" runtime_root=\"%s\"",
             settings->mqtt_discovery_prefix, s_topic_root);

    publish_ambient_light_discovery(settings);
    publish_presence_discovery(settings);

    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "name", "Connection");
        add_unique_id(root, settings, "connection");
        cJSON_AddStringToObject(root, "state_topic", s_topic_availability);
        cJSON_AddStringToObject(root, "payload_on", "online");
        cJSON_AddStringToObject(root, "payload_off", "offline");
        cJSON_AddStringToObject(root, "device_class", "connectivity");
        cJSON_AddStringToObject(root, "entity_category", "diagnostic");
        add_device_info(root, settings);
        publish_discovery_json(s_discovery_connection_config, root);
        cJSON_Delete(root);
    }

    root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "name", "Refresh Home Assistant State");
        add_unique_id(root, settings, "refresh");
        cJSON_AddStringToObject(root, "command_topic", s_topic_refresh_command);
        cJSON_AddStringToObject(root, "payload_press", "refresh");
        cJSON_AddStringToObject(root, "availability_topic", s_topic_availability);
        cJSON_AddStringToObject(root, "payload_available", "online");
        cJSON_AddStringToObject(root, "payload_not_available", "offline");
        cJSON_AddStringToObject(root, "entity_category", "diagnostic");
        add_device_info(root, settings);
        publish_discovery_json(s_discovery_refresh_config, root);
        cJSON_Delete(root);
    }

    struct event_discovery {
        const char *topic;
        const char *name;
        const char *suffix;
        const char *state_topic;
        const char *types[5];
        size_t type_count;
    };

    const struct event_discovery events[] = {
        {
            .topic = s_discovery_tapo_event_config,
            .name = "Tapo Control",
            .suffix = "tapo",
            .state_topic = s_topic_cmd_tapo,
            .types = {"power", "brightness", "color"},
            .type_count = 3,
        },
        {
            .topic = s_discovery_overhead_event_config,
            .name = "Overhead Light Control",
            .suffix = "overhead",
            .state_topic = s_topic_cmd_overhead,
            .types = {"power", "brightness"},
            .type_count = 2,
        },
        {
            .topic = s_discovery_fan_event_config,
            .name = "Fan Control",
            .suffix = "fan",
            .state_topic = s_topic_cmd_fan,
            .types = {"power"},
            .type_count = 1,
        },
        {
            .topic = s_discovery_echo_event_config,
            .name = "Echo Control",
            .suffix = "echo",
            .state_topic = s_topic_cmd_echo,
            .types = {"volume", "mute", "play_pause", "previous_track", "next_track"},
            .type_count = 5,
        },
    };

    for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        root = cJSON_CreateObject();
        if (!root) continue;

        cJSON_AddStringToObject(root, "name", events[i].name);
        add_unique_id(root, settings, events[i].suffix);
        cJSON_AddStringToObject(root, "state_topic", events[i].state_topic);
        cJSON_AddStringToObject(root, "availability_topic", s_topic_availability);
        cJSON_AddStringToObject(root, "payload_available", "online");
        cJSON_AddStringToObject(root, "payload_not_available", "offline");

        cJSON *types = cJSON_AddArrayToObject(root, "event_types");
        if (types) {
            for (size_t j = 0; j < events[i].type_count; ++j) {
                cJSON_AddItemToArray(types, cJSON_CreateString(events[i].types[j]));
            }
        }

        add_device_info(root, settings);
        publish_discovery_json(events[i].topic, root);
        cJSON_Delete(root);
    }
}

/* logged: false for the ten-second poll, which would otherwise fill the device log. */
static void publish_state_request(bool logged)
{
    if (!s_client || !s_connected || !s_topic_request_state) {
        return;
    }

    const panel_settings_t *settings = settings_get();
    if (!settings) {
        return;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        ESP_LOGW(TAG, "Unable to allocate Home Assistant state request");
        return;
    }

    cJSON_AddNumberToObject(root, "request", 1);
    cJSON_AddStringToObject(root, "panel_id", settings->panel_id);
    cJSON_AddStringToObject(root, "tapo", settings->ha_tapo_entity);
    cJSON_AddStringToObject(root, "overhead", settings->ha_overhead_entity);
    cJSON_AddStringToObject(root, "fan", settings->ha_fan_entity);
    cJSON_AddStringToObject(root, "echo", settings->ha_echo_entity);

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        ESP_LOGW(TAG, "Unable to encode Home Assistant state request");
        return;
    }

    if (logged) {
        mqtt_publish_logged(s_topic_request_state, payload, 1, 0);
    } else {
        mqtt_publish_quiet(s_topic_request_state, payload, 1, 0);
    }
    free(payload);
    s_last_state_request_us = esp_timer_get_time();
}

static void log_rx_event(esp_mqtt_event_handle_t event)
{
    const char *topic = (event && event->topic) ? event->topic : "";
    int topic_len = (event && event->topic) ? event->topic_len : 0;
    const char *data = (event && event->data) ? event->data : "";
    int data_len = (event && event->data) ? event->data_len : 0;

    ESP_LOGI(TAG,
             "MQTT RX DATA msg_id=%d qos=%d retain=%d dup=%d offset=%d total=%d topic=\"%.*s\" payload=%.*s",
             event ? event->msg_id : -1,
             event ? event->qos : -1,
             event ? event->retain : 0,
             event ? event->dup : 0,
             event ? event->current_data_offset : 0,
             event ? event->total_data_len : 0,
             topic_len, topic,
             data_len, data);
}

static void publish_targeted_json(const char *topic, const char *entity_id, const char *json);

/*
 * Auto (lux hold) runs as a script in Home Assistant, while the panel only
 * remembers what it last asked for (in RAM: Auto is off after a reboot). The
 * two drift apart when the panel reboots, when Home Assistant restarts and
 * loses its running holds, or when a command is dropped while disconnected.
 * Send the panel's view again on every broker connection and every Home
 * Assistant birth message. A repeated command restarts or stops the hold.
 */
typedef struct { bool enabled; float target_lux; } light_auto_t;
static light_auto_t s_light_auto[2]; /* [0] Main Lights, [1] Light Strips */
static portMUX_TYPE s_light_auto_lock = portMUX_INITIALIZER_UNLOCKED;

static void publish_light_auto(bool strip, light_auto_t state)
{
    const panel_settings_t *cfg = settings_get();
    if (!cfg) return;
    const char *entity = strip ? cfg->ha_tapo_entity : cfg->ha_overhead_entity;
    if (!entity[0]) return;
    char json[120];
    snprintf(json, sizeof(json),
             "{\"event_type\":\"auto\",\"auto\":%s,\"target_lux\":%.2f}",
             state.enabled ? "true" : "false", state.enabled ? (double)state.target_lux : 0.0);
    publish_targeted_json(strip ? s_topic_cmd_tapo : s_topic_cmd_overhead, entity, json);
}

static void resync_light_auto(void)
{
    for (int strip = 0; strip < 2; ++strip) {
        portENTER_CRITICAL(&s_light_auto_lock);
        light_auto_t state = s_light_auto[strip];
        portEXIT_CRITICAL(&s_light_auto_lock);
        publish_light_auto(strip != 0, state);
    }
}

/* Only one HTTP handler requests a page at a time. MQTT delivery is asynchronous;
 * match the request ID so delayed or duplicate replies cannot fill a later page. */
static portMUX_TYPE s_entity_lock = portMUX_INITIALIZER_UNLOCKED;
static unsigned s_entity_sequence, s_entity_waiting;
static char *s_entity_reply;

static void accept_entity_page(esp_mqtt_event_handle_t event)
{
    if (event->data_len <= 0 || event->data_len > 16384) return;
    cJSON *page = cJSON_ParseWithLength(event->data, event->data_len);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(page, "request");
    if (cJSON_IsNumber(id) && id->valueint > 0 &&
        cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(page, "entities"))) {
        char *copy = alloc_string(event->data_len + 1);
        if (copy) {
            memcpy(copy, event->data, event->data_len);
            copy[event->data_len] = 0;
            portENTER_CRITICAL(&s_entity_lock);
            if (s_entity_waiting == (unsigned)id->valueint && !s_entity_reply) {
                s_entity_reply = copy;
                copy = NULL;
            }
            portEXIT_CRITICAL(&s_entity_lock);
            free(copy);
        }
    }
    cJSON_Delete(page);
}

char *mqtt_bridge_entity_page(unsigned offset)
{
    if (!s_client || !s_connected || !s_topic_entity_request) return NULL;
    if (++s_entity_sequence > 1000000000) s_entity_sequence = 1;
    char payload[80];
    snprintf(payload, sizeof(payload), "{\"request\":%u,\"offset\":%u}", s_entity_sequence, offset);
    portENTER_CRITICAL(&s_entity_lock);
    s_entity_waiting = s_entity_sequence;
    portEXIT_CRITICAL(&s_entity_lock);
    /* Publish from this task: a message that is only queued waits for the MQTT
     * task to finish its one-second read poll, which made every page of a long
     * entity list take over a second. */
    bool sent = esp_mqtt_client_publish(s_client, s_topic_entity_request, payload, 0, 1, 0) >= 0;
    char *reply = NULL;
    int64_t deadline = esp_timer_get_time() + 2500000;
    for (;;) {
        bool expired = esp_timer_get_time() >= deadline;
        portENTER_CRITICAL(&s_entity_lock);
        reply = s_entity_reply;
        s_entity_reply = NULL;
        bool done = reply || !sent || expired;
        if (done) s_entity_waiting = 0;
        portEXIT_CRITICAL(&s_entity_lock);
        if (done) return reply;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

/* Route one complete message (never a fragment). */
static void dispatch_data(esp_mqtt_event_handle_t event)
{
    const char *state_topics[RX_STATE_SLOTS] = {
        s_topic_state_tapo, s_topic_state_overhead, s_topic_state_fan, s_topic_state_echo,
    };
    s_rx_repeat = false;
    for (int slot = 0; slot < RX_STATE_SLOTS; ++slot) {
        if (topic_equals(event, state_topics[slot])) {
            s_rx_repeat = rx_state_repeats(slot, event->data, event->data_len);
            break;
        }
    }
    /* The entity catalogue for the settings page is every entity in Home
     * Assistant, a page at a time: none of it belongs in the device log. */
    bool catalogue = topic_equals(event, s_topic_entity_page);
    /* Home Assistant says some entity changed: routine, and frequent. */
    bool changed = topic_equals(event, s_topic_changed);
    if (!s_rx_repeat && !catalogue && !changed) log_rx_event(event);

    if (changed) {
        s_state_nudged = true; /* mqtt_bridge_poll() asks for state */
    } else if (catalogue) {
        accept_entity_page(event);
    } else if (topic_equals(event, s_topic_ha_status)) {
        if (payload_equals(event, "online")) {
            ESP_LOGI(TAG, "Home Assistant MQTT birth received; republishing discovery");
            publish_home_assistant_discovery();
            resync_light_auto();
            publish_state_request(true);
        }
    } else if (topic_equals(event, s_topic_refresh_command)) {
        ESP_LOGI(TAG, "Home Assistant refresh button requested state");
        publish_state_request(true);
    } else {
        handle_state_message(event);
    }
}

/*
 * esp-mqtt delivers a payload larger than its receive buffer as several DATA
 * events; only the first carries the topic. Reassemble before parsing.
 */
#define MQTT_RX_MAX (16 * 1024)
static char *s_rx_data;
static size_t s_rx_used, s_rx_total;
static char s_rx_topic[192];
static int s_rx_topic_len;

static void reset_reassembly(void)
{
    free(s_rx_data);
    s_rx_data = NULL;
    s_rx_used = s_rx_total = 0;
    s_rx_topic_len = 0;
}

static void handle_data_event(esp_mqtt_event_handle_t event)
{
    if (!event || event->data_len < 0) return;
    if (event->current_data_offset == 0 && event->total_data_len <= event->data_len) {
        reset_reassembly();
        dispatch_data(event);
        return;
    }

    if (event->current_data_offset == 0) {
        reset_reassembly();
        if (!event->topic || event->topic_len <= 0 ||
            event->topic_len >= (int)sizeof(s_rx_topic) ||
            event->total_data_len <= 0 || event->total_data_len > MQTT_RX_MAX) {
            ESP_LOGW(TAG, "Dropping fragmented MQTT message (%d bytes)", event->total_data_len);
            return;
        }
        s_rx_data = alloc_string((size_t)event->total_data_len + 1);
        if (!s_rx_data) {
            ESP_LOGW(TAG, "No memory to reassemble %d byte MQTT message", event->total_data_len);
            return;
        }
        memcpy(s_rx_topic, event->topic, (size_t)event->topic_len);
        s_rx_topic_len = event->topic_len;
        s_rx_total = (size_t)event->total_data_len;
    }

    if (!s_rx_data || (size_t)event->current_data_offset != s_rx_used ||
        (size_t)event->data_len > s_rx_total - s_rx_used) {
        if (s_rx_data) ESP_LOGW(TAG, "Out-of-order MQTT fragment; message dropped");
        reset_reassembly();
        return;
    }
    memcpy(s_rx_data + s_rx_used, event->data, (size_t)event->data_len);
    s_rx_used += (size_t)event->data_len;
    if (s_rx_used < s_rx_total) return;

    esp_mqtt_event_t whole = *event;
    whole.topic = s_rx_topic;
    whole.topic_len = s_rx_topic_len;
    whole.data = s_rx_data;
    whole.data_len = (int)s_rx_used;
    whole.current_data_offset = 0;
    whole.total_data_len = (int)s_rx_used;
    dispatch_data(&whole);
    reset_reassembly();
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_BEFORE_CONNECT:
        ESP_LOGI(TAG, "MQTT EVENT before_connect");
        break;

    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        rx_repeat_reset(); /* log the first state of each control in a new session */
        ui_set_mqtt_online(true);
        ESP_LOGI(TAG, "MQTT EVENT connected session_present=%d client_id=\"%s\"",
                 event ? event->session_present : 0, s_client_id);

        mqtt_subscribe_logged(s_topic_entity_page, 1);
        mqtt_subscribe_logged(s_topic_state_tapo, 1);
        mqtt_subscribe_logged(s_topic_state_overhead, 1);
        mqtt_subscribe_logged(s_topic_state_fan, 1);
        mqtt_subscribe_logged(s_topic_state_echo, 1);
        mqtt_subscribe_logged(s_topic_ha_status, 1);
        mqtt_subscribe_logged(s_topic_refresh_command, 1);
        mqtt_subscribe_logged(s_topic_changed, 0);

        mqtt_publish_logged(s_topic_availability, "online", 1, 1);
        publish_home_assistant_discovery();
        resync_light_auto();
        publish_state_request(true);
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ui_set_mqtt_online(false);
        ESP_LOGW(TAG, "MQTT EVENT disconnected");
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "MQTT EVENT subscribed msg_id=%d", event ? event->msg_id : -1);
        break;

    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(TAG, "MQTT EVENT unsubscribed msg_id=%d", event ? event->msg_id : -1);
        break;

    case MQTT_EVENT_PUBLISHED:
        ESP_LOGD(TAG, "MQTT EVENT published/acked msg_id=%d", event ? event->msg_id : -1);
        break;

    case MQTT_EVENT_DATA:
        /* Logged in dispatch_data, once per whole message. */
        handle_data_event(event);
        break;

    case MQTT_EVENT_ERROR:
        if (event && event->error_handle) {
            ESP_LOGE(TAG,
                     "MQTT EVENT error type=%d connect_return_code=%d sock_errno=%d",
                     (int)event->error_handle->error_type,
                     (int)event->error_handle->connect_return_code,
                     event->error_handle->esp_transport_sock_errno);
        } else {
            ESP_LOGE(TAG, "MQTT EVENT error without detail");
        }
        break;

#ifdef MQTT_EVENT_DELETED
    case MQTT_EVENT_DELETED:
        ESP_LOGW(TAG, "MQTT EVENT outbox message deleted msg_id=%d",
                 event ? event->msg_id : -1);
        break;
#endif

    default:
        ESP_LOGD(TAG, "MQTT EVENT id=%ld msg_id=%d",
                 (long)event_id, event ? event->msg_id : -1);
        break;
    }
}

static void publish_json(const char *topic, const char *json)
{
    if (!s_client || !s_connected) {
        ESP_LOGW(TAG, "MQTT command dropped while disconnected topic=%s payload=%s",
                 topic ? topic : "(null)", json ? json : "");
        return;
    }

    mqtt_publish_logged(topic, json, 1, 0);
}

static void publish_targeted_json(const char *topic,
                                  const char *entity_id,
                                  const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        ESP_LOGW(TAG, "Unable to parse command JSON: %s", json);
        return;
    }

    if (entity_id && entity_id[0] != '\0') {
        cJSON_AddStringToObject(root, "entity_id", entity_id);
    }

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        ESP_LOGW(TAG, "Unable to encode targeted MQTT command");
        return;
    }

    publish_json(topic, payload);
    free(payload);
}

static bool mqtt_uri_supported(const char *uri)
{
    static const char *schemes[] = {"mqtt://", "mqtts://", "ws://", "wss://"};
    for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); ++i) {
        size_t len = strlen(schemes[i]);
        if (strncmp(uri, schemes[i], len) == 0 && uri[len] != '\0') return true;
    }
    return false;
}

static void destroy_client(void)
{
    if (!s_client) return;
    esp_mqtt_client_destroy(s_client);
    s_client = NULL;
}

esp_err_t mqtt_bridge_start(void)
{
    if (s_client) {
        return ESP_OK;
    }

    const panel_settings_t *settings = settings_get();
    if (!settings) {
        return ESP_ERR_INVALID_STATE;
    }

    if (settings->mqtt_uri[0] == '\0') {
        ESP_LOGW(TAG, "MQTT URI is empty; MQTT disabled");
        return ESP_ERR_INVALID_STATE;
    }

    if (!mqtt_uri_supported(settings->mqtt_uri)) {
        ESP_LOGE(TAG, "MQTT URI must start with mqtt://, mqtts://, ws:// or wss://; MQTT disabled");
        return ESP_ERR_INVALID_ARG;
    }

    if (settings->mqtt_base_topic[0] == '\0') {
        ESP_LOGE(TAG, "MQTT runtime base topic is empty; MQTT disabled");
        return ESP_ERR_INVALID_STATE;
    }

    if (settings->mqtt_discovery_prefix[0] == '\0') {
        ESP_LOGE(TAG, "Home Assistant MQTT discovery prefix is empty; MQTT disabled");
        return ESP_ERR_INVALID_STATE;
    }

    if (settings->panel_id[0] == '\0') {
        ESP_LOGE(TAG, "Panel ID is empty; MQTT disabled");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = build_topics(settings);
    if (err != ESP_OK) {
        return err;
    }

    snprintf(s_client_id, sizeof(s_client_id), "esp-home-panel-%s", settings->panel_id);

    ESP_LOGI(TAG, "MQTT configuration:");
    /* The log can be read from the web page: never print credentials that
     * were embedded in the URI (scheme://user:password@host). */
    const char *authority = strstr(settings->mqtt_uri, "://");
    authority = authority ? authority + 3 : settings->mqtt_uri;
    const char *path = strchr(authority, '/');
    const char *at = strchr(authority, '@');
    if (at && (!path || at < path)) {
        ESP_LOGI(TAG, "  broker URI          = %.*s(credentials hidden)%s",
                 (int)(authority - settings->mqtt_uri), settings->mqtt_uri, at);
    } else {
        ESP_LOGI(TAG, "  broker URI          = %s", settings->mqtt_uri);
    }
    ESP_LOGI(TAG, "  username            = %s",
             settings->mqtt_username[0] ? settings->mqtt_username : "(none)");
    ESP_LOGI(TAG, "  client ID           = %s", s_client_id);
    ESP_LOGI(TAG, "  runtime base topic  = %s", settings->mqtt_base_topic);
    ESP_LOGI(TAG, "  panel topic root    = %s", s_topic_root);
    ESP_LOGI(TAG, "  HA discovery prefix = %s", settings->mqtt_discovery_prefix);
    ESP_LOGI(TAG, "  HA birth topic      = %s", s_topic_ha_status);
    ESP_LOGI(TAG, "  availability topic  = %s", s_topic_availability);
    ESP_LOGI(TAG, "  NOTE: MQTT password is intentionally not logged");

    const esp_mqtt_client_config_t cfg = {
        .broker.address.uri = settings->mqtt_uri,
        .credentials.username = settings->mqtt_username[0] ? settings->mqtt_username : NULL,
        .credentials.client_id = s_client_id,
        .credentials.authentication.password =
            settings->mqtt_password[0] ? settings->mqtt_password : NULL,
        .session.last_will = {
            .topic = s_topic_availability,
            .msg = "offline",
            .qos = 1,
            .retain = 1,
        },
        .network.reconnect_timeout_ms = 3000,
    };

    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return ESP_ERR_NO_MEM;
    }

    err = esp_mqtt_client_register_event(
        s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT event registration failed: %s", esp_err_to_name(err));
        destroy_client();
        return err;
    }

    err = esp_mqtt_client_start(s_client);
    ESP_LOGI(TAG, "esp_mqtt_client_start -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        destroy_client();
    }
    return err;
}

void mqtt_bridge_poll(void)
{
    if (!s_connected) {
        return;
    }

    const int64_t now = esp_timer_get_time();
    const panel_settings_t *cfg = settings_get();
    if (cfg && cfg->presence_enabled &&
        (s_last_presence_publish_us == 0 || now - s_last_presence_publish_us >= 1000000)) {
        publish_presence(false);
        s_last_presence_publish_us = now;
    }
    if (cfg && cfg->ambient_light_enabled &&
        (s_last_sensor_publish_us == 0 || now - s_last_sensor_publish_us >=
         (int64_t)sensors_ambient_light_interval_seconds() * 1000000)) {
        publish_ambient_light(false);
        s_last_sensor_publish_us = now;
    }

    if (s_state_refresh_due_us > 0) {
        if (now >= s_state_refresh_due_us) {
            /* Keep asking while a change is still unconfirmed. */
            s_state_refresh_due_us = state_hold_active() ? now + STATE_REFRESH_DELAY_US : 0;
            publish_state_request(false);
        }
        return;
    }

    /* Poll every ten seconds, or two seconds after the last request when Home
     * Assistant reports a change (bridges before 1.8.0 never do). */
    int64_t interval_us = s_state_nudged ? STATE_NUDGE_MIN_INTERVAL_US : 10LL * 1000LL * 1000LL;
    if (s_last_state_request_us == 0 || now - s_last_state_request_us >= interval_us) {
        s_state_nudged = false;
        publish_state_request(false);
    }
}

bool mqtt_bridge_light_auto(bool strip, bool enabled, float lux_target)
{
    bool online = s_connected && s_client;
    if (enabled && (!online || !isfinite(lux_target) || lux_target < 0)) return false;
    const panel_settings_t *cfg = settings_get();
    if (!cfg) return false;
    const char *entity = strip ? cfg->ha_tapo_entity : cfg->ha_overhead_entity;
    if (enabled && !entity[0]) return false;
    /* Switching off is remembered even while offline and sent on reconnect. */
    light_auto_t state = {enabled, enabled ? lux_target : 0};
    portENTER_CRITICAL(&s_light_auto_lock);
    s_light_auto[strip ? 1 : 0] = state;
    bool any_auto = s_light_auto[0].enabled || s_light_auto[1].enabled;
    portEXIT_CRITICAL(&s_light_auto_lock);
    /* Each lux report is one correction step: report faster while holding. */
    sensors_ambient_light_fast(any_auto);
    if (!online || !entity[0]) return false;
    publish_light_auto(strip, state);
    return true;
}

void mqtt_bridge_tapo_power(bool on)
{
    note_local_command(CONTROL_TAPO);
    expect_state(CONTROL_TAPO, on, -1);
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_tapo,
                          settings ? settings->ha_tapo_entity : NULL,
                          on ? "{\"event_type\":\"power\",\"on\":true}"
                             : "{\"event_type\":\"power\",\"on\":false}");
}

void mqtt_bridge_tapo_brightness(uint8_t percent)
{
    note_local_command(CONTROL_TAPO);
    expect_state(CONTROL_TAPO, percent > 0, clamp_pct(percent));
    char payload[72];
    snprintf(payload, sizeof(payload),
             "{\"event_type\":\"brightness\",\"on\":%s,\"brightness\":%u}",
             percent ? "true" : "false", clamp_pct(percent));
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_tapo,
                          settings ? settings->ha_tapo_entity : NULL,
                          payload);
}

void mqtt_bridge_tapo_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    note_local_command(CONTROL_TAPO);
    char payload[112];
    snprintf(payload, sizeof(payload),
             "{\"event_type\":\"color\",\"r\":%u,\"g\":%u,\"b\":%u}",
             r, g, b);
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_tapo,
                          settings ? settings->ha_tapo_entity : NULL,
                          payload);
}

void mqtt_bridge_overhead_power(bool on)
{
    note_local_command(CONTROL_OVERHEAD);
    expect_state(CONTROL_OVERHEAD, on, -1);
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_overhead,
                          settings ? settings->ha_overhead_entity : NULL,
                          on ? "{\"event_type\":\"power\",\"on\":true}"
                             : "{\"event_type\":\"power\",\"on\":false}");
}

void mqtt_bridge_overhead_brightness(uint8_t percent)
{
    note_local_command(CONTROL_OVERHEAD);
    expect_state(CONTROL_OVERHEAD, percent > 0, clamp_pct(percent));
    char payload[72];
    snprintf(payload, sizeof(payload),
             "{\"event_type\":\"brightness\",\"on\":%s,\"brightness\":%u}",
             percent ? "true" : "false", clamp_pct(percent));
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_overhead,
                          settings ? settings->ha_overhead_entity : NULL,
                          payload);
}

void mqtt_bridge_fan_power(bool on)
{
    note_local_command(CONTROL_FAN);
    expect_state(CONTROL_FAN, on, -1);
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_fan,
                          settings ? settings->ha_fan_entity : NULL,
                          on ? "{\"event_type\":\"power\",\"on\":true}"
                             : "{\"event_type\":\"power\",\"on\":false}");
}

void mqtt_bridge_echo_volume(uint8_t percent)
{
    note_local_command(CONTROL_ALEXA);
    expect_state(CONTROL_ALEXA, -1, clamp_pct(percent));
    char payload[64];
    snprintf(payload, sizeof(payload),
             "{\"event_type\":\"volume\",\"volume\":%u}",
             clamp_pct(percent));
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_echo,
                          settings ? settings->ha_echo_entity : NULL,
                          payload);
}

void mqtt_bridge_echo_mute(bool muted, uint8_t target_volume)
{
    note_local_command(CONTROL_ALEXA);
    expect_state(CONTROL_ALEXA, -1, muted ? 0 : clamp_pct(target_volume));

    char payload[112];
    snprintf(payload, sizeof(payload),
             "{\"event_type\":\"mute\",\"muted\":%s,\"volume\":%u}",
             muted ? "true" : "false",
             clamp_pct(target_volume));

    const panel_settings_t *settings = settings_get();
    publish_targeted_json(s_topic_cmd_echo,
                          settings ? settings->ha_echo_entity : NULL,
                          payload);
}

void mqtt_bridge_echo_play_pause(bool playing)
{
    note_local_command(CONTROL_ALEXA);
    expect_state(CONTROL_ALEXA, playing, -1);

    const panel_settings_t *settings = settings_get();
    publish_targeted_json(
        s_topic_cmd_echo,
        settings ? settings->ha_echo_entity : NULL,
        playing
            ? "{\"event_type\":\"play_pause\",\"playing\":true}"
            : "{\"event_type\":\"play_pause\",\"playing\":false}");
}

void mqtt_bridge_echo_track(bool next)
{
    note_local_command(CONTROL_ALEXA);
    const panel_settings_t *settings = settings_get();
    publish_targeted_json(
        s_topic_cmd_echo,
        settings ? settings->ha_echo_entity : NULL,
        next ? "{\"event_type\":\"next_track\"}"
             : "{\"event_type\":\"previous_track\"}");
}
