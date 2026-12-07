#include "web_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network.h"
#include "mqtt_bridge.h"
#include "network_identity.h"
#include "settings.h"
#include "sensors.h"
#include "c4001.h"
#include "esp_timer.h"
#include "web_security.h"
#include "ota_update.h"
#include "board_status.h"
#include "reset_reason.h"

static const char *TAG = "web_config";
static httpd_handle_t s_server;

#include "web_config_assets.h"
#include "log_buffer.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"

static void html_escape(const char *src, char *dst, size_t dst_size)
{
    size_t used = 0;
    if (!dst_size) return;

    for (; *src && used + 1 < dst_size; ++src) {
        const char *rep = NULL;
        switch (*src) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default:
            dst[used++] = *src;
            continue;
        }

        size_t n = strlen(rep);
        if (used + n >= dst_size) break;
        memcpy(dst + used, rep, n);
        used += n;
    }
    dst[used] = '\0';
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Accept only a complete #RRGGBB value, including black (zero). */
/* "HH:MM" (as sent by <input type=time>) to minutes after midnight. */
static bool parse_time_of_day(const char *text, uint16_t *minutes)
{
    if (strlen(text) != 5 || text[2] != ':') return false;
    for (int i = 0; i < 5; ++i)
        if (i != 2 && (text[i] < '0' || text[i] > '9')) return false;
    unsigned hour = (unsigned)(text[0] - '0') * 10 + (unsigned)(text[1] - '0');
    unsigned minute = (unsigned)(text[3] - '0') * 10 + (unsigned)(text[4] - '0');
    if (hour > 23 || minute > 59) return false;
    *minutes = (uint16_t)(hour * 60 + minute);
    return true;
}

static bool parse_preset_color(const char *text, uint32_t *rgb)
{
    if (strlen(text) != 7 || text[0] != '#') return false;
    uint32_t value = 0;
    for (int i = 1; i < 7; ++i) {
        int digit = hex_value(text[i]);
        if (digit < 0) return false;
        value = (value << 4) | (uint32_t)digit;
    }
    *rgb = value;
    return true;
}

static void url_decode(char *dst, size_t dst_size, const char *src, size_t src_len)
{
    size_t out = 0;
    if (!dst_size) return;

    for (size_t i = 0; i < src_len && out + 1 < dst_size; ++i) {
        if (src[i] == '+') {
            dst[out++] = ' ';
        } else if (src[i] == '%' && i + 2 < src_len) {
            int hi = hex_value(src[i + 1]);
            int lo = hex_value(src[i + 2]);
            if (hi >= 0 && lo >= 0 && (hi != 0 || lo != 0)) {
                dst[out++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                dst[out++] = src[i];
            }
        } else {
            dst[out++] = src[i];
        }
    }
    dst[out] = '\0';
}

static bool form_get(const char *body, const char *key, char *out, size_t out_size)
{
    size_t key_len = strlen(key);
    const char *p = body;

    while (*p) {
        const char *pair_end = strchr(p, '&');
        if (!pair_end) pair_end = p + strlen(p);

        const char *eq = memchr(p, '=', (size_t)(pair_end - p));
        if (eq && (size_t)(eq - p) == key_len && memcmp(p, key, key_len) == 0) {
            url_decode(out, out_size, eq + 1, (size_t)(pair_end - eq - 1));
            return true;
        }

        p = *pair_end ? pair_end + 1 : pair_end;
    }

    if (out_size) out[0] = '\0';
    return false;
}

/* Decode a field into dst without silently truncating it.
 * Returns 0 when the field is missing, 1 when copied, -1 when too long. */
static int form_get_bounded(const char *body, const char *key, char *dst, size_t dst_size)
{
    char value[260];
    if (dst_size == 0 || dst_size >= sizeof(value)) return -1;
    /* One extra byte detects overlong input. */
    if (!form_get(body, key, value, dst_size + 1)) return 0;
    if (strlen(value) >= dst_size) return -1;
    memcpy(dst, value, strlen(value) + 1);
    return 1;
}

static bool form_has(const char *body, const char *key)
{
    char tmp[8];
    return form_get(body, key, tmp, sizeof(tmp));
}

static bool valid_panel_id(const char *value)
{
    if (!value || value[0] == '\0') {
        return false;
    }

    size_t len = strlen(value);
    if (len > PANEL_ID_MAX) {
        return false;
    }

    for (const char *p = value; *p; ++p) {
        if ((*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') ||
            *p == '-' || *p == '_') {
            continue;
        }
        return false;
    }

    return true;
}

static bool valid_display_title(const char *value)
{
    if (!value || value[0] == '\0') {
        return false;
    }

    size_t len = strlen(value);
    if (len > PANEL_DISPLAY_TITLE_MAX) {
        return false;
    }

    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p < 0x20 || *p == 0x7F) {
            return false;
        }
    }

    return true;
}

static bool valid_mqtt_prefix(const char *value)
{
    if (!value || value[0] == '\0') {
        return false;
    }

    for (const char *p = value; *p; ++p) {
        if (*p == '+' || *p == '#') {
            return false;
        }
        if ((unsigned char)*p < 0x20) {
            return false;
        }
    }

    return true;
}

/* esp-mqtt rejects a URI without a scheme; catch that before rebooting. */
static bool valid_mqtt_uri(const char *value)
{
    if (!value || value[0] == '\0') return true; /* MQTT disabled */
    static const char *schemes[] = {"mqtt://", "mqtts://", "ws://", "wss://"};
    const char *host = NULL;
    for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); ++i) {
        size_t len = strlen(schemes[i]);
        if (strncmp(value, schemes[i], len) == 0) {
            host = value + len;
            break;
        }
    }
    if (!host || !host[0] || host[0] == '/' || host[0] == ':') return false;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p <= 0x20 || *p == 0x7F) return false;
    }
    return true;
}

static bool valid_entity_syntax(const char *value)
{
    if (!value || value[0] == '\0') {
        return true;
    }

    const char *dot = strchr(value, '.');
    if (!dot || dot == value || dot[1] == '\0' || strchr(dot + 1, '.')) {
        return false;
    }

    for (const char *p = value; *p; ++p) {
        if (*p == '.') {
            continue;
        }
        if ((*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') ||
            *p == '_') {
            continue;
        }
        return false;
    }

    return true;
}

static bool entity_domain_is(const char *value, const char *domain)
{
    if (!value || value[0] == '\0') {
        return true;
    }

    size_t len = strlen(domain);
    return strncmp(value, domain, len) == 0 && value[len] == '.';
}

static bool valid_home_assistant_targets(const panel_settings_t *cfg)
{
    if (!valid_entity_syntax(cfg->ha_tapo_entity) ||
        !valid_entity_syntax(cfg->ha_overhead_entity) ||
        !valid_entity_syntax(cfg->ha_fan_entity) ||
        !valid_entity_syntax(cfg->ha_echo_entity)) {
        return false;
    }

    if (!entity_domain_is(cfg->ha_tapo_entity, "light") ||
        !entity_domain_is(cfg->ha_overhead_entity, "light") ||
        !entity_domain_is(cfg->ha_echo_entity, "media_player")) {
        return false;
    }

    if (cfg->ha_fan_entity[0] != '\0' &&
        !entity_domain_is(cfg->ha_fan_entity, "fan") &&
        !entity_domain_is(cfg->ha_fan_entity, "switch")) {
        return false;
    }

    return true;
}

static esp_err_t send_chunk(httpd_req_t *req, const char *text)
{
    return httpd_resp_send_chunk(req, text, HTTPD_RESP_USE_STRLEN);
}

/* Read only: no bus activity in the HTTP server task. Sensor snapshots are
 * produced in the application polling loop, independently of MQTT. */
static esp_err_t entity_page_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    char query[32], trailing;
    unsigned offset;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        sscanf(query, "offset=%u%c", &offset, &trailing) != 1 || offset > 1000000) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Invalid offset");
    }
    char *page = mqtt_bridge_entity_page(offset);
    if (!page) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "Entity list unavailable");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, page);
    free(page);
    return err;
}

static esp_err_t sensor_status_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    const panel_settings_t *cfg = settings_get();
    ambient_light_reading_t light = sensors_ambient_light();
    presence_reading_t presence = c4001_reading();
    presence_diagnostic_t radar = c4001_diagnostic();
    int64_t now = esp_timer_get_time();
    int64_t light_age = light.sampled_us > 0 && now >= light.sampled_us
        ? (now - light.sampled_us) / 1000 : -1;
    int64_t presence_age = presence.sampled_us > 0 && now >= presence.sampled_us
        ? (now - presence.sampled_us) / 1000 : -1;
    /* Treat old samples as unavailable, never as fresh lux or vacancy. */
    bool light_ok = cfg->ambient_light_enabled && light.available &&
        light_age >= 0 && light_age <= (int64_t)(cfg->sensor_interval_seconds * 3 + 5) * 1000;
    bool presence_ok = cfg->presence_enabled && presence.available &&
        presence_age >= 0 && presence_age <= 5000;

    char response[512];
    snprintf(response, sizeof(response),
        "{\"light\":{\"enabled\":%s,\"available\":%s,\"lux\":%.2f,\"age_ms\":%lld},"
        "\"presence\":{\"enabled\":%s,\"available\":%s,\"occupied\":%s,\"age_ms\":%lld,"
        "\"detected\":%s,\"other_address\":%s,\"address\":\"0x%02X\","
        "\"raw_status\":%u,\"status_valid\":%s,\"diagnostic\":\"%s\"}}",
        cfg->ambient_light_enabled ? "true" : "false", light_ok ? "true" : "false",
        light_ok ? (double)light.lux : 0.0, (long long)light_age,
        cfg->presence_enabled ? "true" : "false", presence_ok ? "true" : "false",
        presence_ok && presence.occupied ? "true" : "false", (long long)presence_age,
        radar.responding ? "true" : "false", radar.alternate_address ? "true" : "false",
        cfg->presence_address, radar.raw_status, radar.status_valid ? "true" : "false",
        radar.reason);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, response);
}

/* Recent console output plus a short state summary, as plain text, for
 * diagnosing a panel without a serial cable. Read only. */
static esp_err_t log_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");

    const panel_settings_t *cfg = settings_get();
    presence_diagnostic_t radar = c4001_diagnostic();
    ambient_light_reading_t light = sensors_ambient_light();
    const char *problem = board_7c_problem();
    int64_t uptime = esp_timer_get_time() / 1000000;
    char head[768];
    snprintf(head, sizeof(head),
        "ESP Home Panel %s\n"
        "Uptime: %lldd %02lld:%02lld:%02lld\n"
        "Last restart: %s\n"
        "Free memory: internal %u (lowest %u), external %u bytes\n"
        "Network: %s, IP %s\n"
        "Hardware: %s\n"
        "Light sensor: %s, %s\n"
        "Radar: %s, address 0x%02X, %s",
        esp_app_get_description()->version,
        (long long)(uptime / 86400), (long long)(uptime / 3600 % 24),
        (long long)(uptime / 60 % 60), (long long)(uptime % 60),
        panel_reset_reason_text(esp_reset_reason()),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        network_is_connected() ? "connected" : "not connected",
        network_get_sta_ip() ? network_get_sta_ip() : "none",
        problem && problem[0] ? problem : "no problem reported",
        !cfg->ambient_light_enabled ? "disabled" : light.available ? "reading" : "unavailable",
        sensors_ambient_light_status(),
        cfg->presence_enabled ? "enabled" : "disabled", cfg->presence_address,
        radar.reason ? radar.reason : "");
    ESP_RETURN_ON_ERROR(send_chunk(req, head), TAG, "log header");
    if (radar.status_valid) {
        snprintf(head, sizeof(head), " (status 0x%02X)", radar.raw_status);
        ESP_RETURN_ON_ERROR(send_chunk(req, head), TAG, "log header");
    }
    ESP_RETURN_ON_ERROR(send_chunk(req,
        "\n\n----- Device log (oldest first; kept across restarts, cleared by power loss) -----\n"),
        TAG, "log header");

    char *log = heap_caps_malloc(LOG_RING_SIZE + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!log) log = malloc(LOG_RING_SIZE + 1);
    if (!log) {
        send_chunk(req, "(not enough memory to copy the log)\n");
        return httpd_resp_send_chunk(req, NULL, 0);
    }
    size_t size = log_buffer_copy(log, LOG_RING_SIZE);
    log[size] = '\0';
    esp_err_t err = size ? httpd_resp_send_chunk(req, log, size) : ESP_OK;
    free(log);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t root_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    const panel_settings_t *cfg = settings_get();

    char ssid[128], mqtt_uri[384], mqtt_user[160], mqtt_topic[320], mqtt_discovery[160], panel_id[96], timezone[224];
    char display_title[128];
    char ha_tapo[160], ha_overhead[160], ha_fan[160], ha_echo[160];
    html_escape(cfg->wifi_ssid, ssid, sizeof(ssid));
    html_escape(cfg->mqtt_uri, mqtt_uri, sizeof(mqtt_uri));
    html_escape(cfg->mqtt_username, mqtt_user, sizeof(mqtt_user));
    html_escape(cfg->mqtt_base_topic, mqtt_topic, sizeof(mqtt_topic));
    html_escape(cfg->mqtt_discovery_prefix, mqtt_discovery, sizeof(mqtt_discovery));
    html_escape(cfg->panel_id, panel_id, sizeof(panel_id));
    html_escape(cfg->display_title, display_title, sizeof(display_title));
    html_escape(cfg->ha_tapo_entity, ha_tapo, sizeof(ha_tapo));
    html_escape(cfg->ha_overhead_entity, ha_overhead, sizeof(ha_overhead));
    html_escape(cfg->ha_fan_entity, ha_fan, sizeof(ha_fan));
    html_escape(cfg->ha_echo_entity, ha_echo, sizeof(ha_echo));
    html_escape(cfg->timezone, timezone, sizeof(timezone));

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, PAGE_HEAD));

    char buf[2048];
    const char *ip = network_get_sta_ip();
    snprintf(buf, sizeof(buf),
             "<div class='top'><div class='brand'><span class='brandmark' aria-hidden='true'>&#9638;</span><div>ESP Home Panel"
             "<div class='eyebrow'>Device settings</div></div></div>"
             "<div class='pill'>%s</div></div>",
             network_is_connected() ? "Wi-Fi connected" : "Setup mode");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<div class='intro'><div class='eyebrow'>Configuration</div><h1>Panel settings</h1><p class='sub'>Connection, display, sensors, and Home Assistant.</p></div>"));

    snprintf(buf, sizeof(buf),
             "<div class='status'>"
             "<span>IP address <b>%s</b></span>"
             "<span>Setup access point <b>%s</b>%s%s</span></div>",
             ip ? ip : "not connected",
             network_config_ap_active() ? network_get_config_ap_ssid() : "inactive",
             network_config_ap_active() ? " &nbsp; Password: " : "",
             network_config_ap_active() ? network_get_config_ap_password() : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    /* Hardware faults (e.g. a sensor holding the I2C bus) keep the panel
     * running without its screen or touch; say so here, where it is visible. */
    const char *problem = board_7c_problem();
    esp_reset_reason_t reset = esp_reset_reason();
    if (problem && problem[0]) {
        char escaped[400];
        html_escape(problem, escaped, sizeof(escaped));
        snprintf(buf, sizeof(buf), "<div class='notice error' role='alert'><b>Hardware problem:</b> %s"
                 "<br>Last restart: %s.</div>", escaped, panel_reset_reason_text(reset));
        ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    } else if (reset == ESP_RST_BROWNOUT || reset == ESP_RST_PANIC || reset == ESP_RST_INT_WDT ||
               reset == ESP_RST_TASK_WDT || reset == ESP_RST_WDT) {
        snprintf(buf, sizeof(buf), "<div class='notice' role='status'>Last restart: %s.%s</div>",
                 panel_reset_reason_text(reset), reset == ESP_RST_BROWNOUT ?
                 " The 3.3 V supply dipped; check the power supply and any attached sensors." : "");
        ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    }

    snprintf(buf, sizeof(buf), "<nav id='settings-tabs' class='tabs' role='tablist' aria-label='Settings sections' hidden></nav><div id='save-notice' class='notice' role='status' aria-live='polite' hidden></div>"
             "<form id='settings-form' method='post' action='/save'><input type='hidden' name='csrf' value='%s'><div id='settings-grid' class='grid'>", web_security_token());
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    bool has_password = settings_get()->admin_password[0] != '\0';
    snprintf(buf, sizeof(buf),
        "<section class='card' data-tab='system'><h2>Administrator access</h2>"
        "<label>New administrator password</label><input name='admin_password' type='password' minlength='8' maxlength='64' autocomplete='new-password' placeholder='%s'%s>"
        "<div class='hint'>%sSign in as <b>admin</b> to access settings and updates. Use 8&ndash;64 printable ASCII characters. Use this HTTP interface only on your trusted local network.</div></section>",
        has_password ? "Leave blank to keep current password" : "Required before settings can be saved",
        has_password ? "" : " required",
        has_password ? "" : "<b>No password is set: anyone on this network can open this page.</b> Choose one to save settings. ");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    snprintf(buf, sizeof(buf),
             "<section class='card' data-tab='network'><h2>Wi-Fi &amp; Network</h2>"
             "<label>Hostname</label><input name='hostname' maxlength='32' required pattern='[a-z0-9](([a-z0-9]|-){0,30}[a-z0-9])?' value=\"%s\" autocapitalize='none' spellcheck='false'>"
             "<div class='hint'>Use a unique name without a domain, such as bedroom-panel. Advertised through DHCP and mDNS; independent of the MQTT panel ID.</div>"
             "<label>SSID</label><input name='wifi_ssid' maxlength='32' value=\"%s\" autocomplete='off'>"
             "<label>Password</label><input name='wifi_password' type='password' maxlength='64' placeholder='Leave blank to keep current password' autocomplete='new-password'>"
             "<label class='check'><input type='checkbox' name='clear_wifi_password' value='1'>Clear saved Wi-Fi password</label>"
             "<div class='hint'>If the panel cannot join this network after reboot, it starts a setup access point automatically.</div>"
             "</section>", cfg->hostname, ssid);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    char domain[PANEL_DOMAIN_MAX + 1];
    network_identity_get_domain(domain, sizeof(domain));
    snprintf(buf, sizeof(buf),
             "<section class='card' data-tab='network'><h2>Current network names</h2>"
             "<p>mDNS: <b>%s.local</b></p>"
             "<p>DHCP domain: <b>%s</b></p>"
             "<p>LAN name: <b>%s%s%s</b></p>"
             "<div class='hint'>LAN DNS records are managed by your router/DNS server. UniFi may need a lease refresh to show a changed hostname. The DHCP domain does not replace the .local mDNS domain.</div></section>",
             cfg->hostname, domain[0] ? domain : "Not supplied",
             cfg->hostname, domain[0] ? "." : "", domain);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    snprintf(buf, sizeof(buf),
             "<section class='card' data-tab='display'><h2>Display &amp; Theme</h2>"
             "<label>Display title</label><input name='display_title' required maxlength='31' value=\"%s\" placeholder='Home Control'>"
             "<div class='hint'>Shown as the large title in the upper-left of the panel.</div>"
             "<label>Theme</label><select name='theme'>"
             "<option value='0'%s>Classic dark</option>"
             "<option value='1'%s>Soccer green</option>"
             "<option value='2'%s>Kittens pink</option>"
             "<option value='3'%s>Magic / bricks blue</option>"
             "</select>"
             "<label>Backlight <span id='backlightValue'></span></label>"
             "<input id='backlight' name='backlight' type='range' min='0' max='100' value='%u'>"
             "<div class='hint'>The ESP32-S3-Touch-LCD-7 hardware has switch-only backlight control; non-zero values are treated as on. 7C-BOX supports PWM brightness.</div>"
             "<label>POSIX timezone</label><input name='timezone' maxlength='95' value=\"%s\">"
             "</section>",
             display_title,
             cfg->theme == 0 ? " selected" : "",
             cfg->theme == 1 ? " selected" : "",
             cfg->theme == 2 ? " selected" : "",
             cfg->theme == 3 ? " selected" : "",
             cfg->backlight_percent,
             timezone);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card' data-tab='display'><h2>Wake &amp; brightness</h2>"
        "<p class='hint'>Sleep requires the C4001 sensor enabled under Sensors. The first tap only wakes the screen. Missing presence data keeps it awake.</p>"));
    snprintf(buf, sizeof(buf), "<label>Turn off when unoccupied</label><select name='sleep_enabled'><option value='0'%s>Off</option><option value='1'%s>On</option></select>", cfg->sleep_enabled ? "" : " selected", cfg->sleep_enabled ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<label>Absence delay (seconds)</label><input name='sleep_delay_seconds' type='number' required min='5' max='240' value='%u'>", cfg->sleep_delay_seconds);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<label>Stay awake after touch (minutes)</label><input name='touch_wake_minutes' type='number' required min='1' max='30' value='%u'>", cfg->touch_wake_minutes);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf),
             "<label>Touch-only hours</label><select name='quiet_hours_enabled'>"
             "<option value='0'%s>Off</option><option value='1'%s>On</option></select>"
             "<div class='row'><div><label>From</label><input name='quiet_start' type='time' required value='%02u:%02u'></div>"
             "<div><label>Until</label><input name='quiet_end' type='time' required value='%02u:%02u'></div></div>"
             "<label>Turn off after inactivity (seconds)</label>"
             "<input name='quiet_idle_seconds' type='number' required min='10' max='255' value='%u'>"
             "<p class='hint'>During these hours the screen turns off after this long without a touch, and only a "
             "touch wakes it; the presence sensor is ignored. The window may cross midnight; the same start and "
             "end time means all day. Uses the panel's timezone and needs the clock to be set (Wi-Fi).</p>",
             cfg->quiet_hours_enabled ? "" : " selected", cfg->quiet_hours_enabled ? " selected" : "",
             cfg->quiet_start_minute / 60, cfg->quiet_start_minute % 60,
             cfg->quiet_end_minute / 60, cfg->quiet_end_minute % 60, cfg->quiet_idle_seconds);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<label>Automatic brightness</label><select name='auto_brightness'><option value='0'%s>Off</option><option value='1'%s>On</option></select>", cfg->auto_brightness ? "" : " selected", cfg->auto_brightness ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<label>Minimum brightness (%%)</label><input name='brightness_min' type='number' required min='5' max='100' value='%u'>", cfg->brightness_min);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<label>Maximum brightness (%%)</label><input name='brightness_max' type='number' required min='5' max='100' value='%u'>", cfg->brightness_max);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<p class='hint'>Auto brightness requires the VEML7700 and PWM-capable 7C-BOX. LCD-7 supports on/off only. Manual brightness is the fallback. Absence delay is additional to the radar vacancy delay.</p>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</section><section class='card full' data-tab='weather'><h2>Weather display</h2><p class='hint'>Choose your station service and a forecast source. Swipe or tap the display header to open Weather.</p>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<label>Weather page</label><select name='weather_enabled'>"));
    snprintf(buf, sizeof(buf), "<option value='0'%s>Off</option>", cfg->weather_enabled == 0 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<option value='1'%s>On</option>", cfg->weather_enabled == 1 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</select>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<p class='hint' id='weather-summary' aria-live='polite'>Configure your station below, then enable the weather display.</p></section><section class='card' data-tab='weather'><h2>Current conditions</h2><fieldset id='weather-station-settings'>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<label>Observation provider</label><select name='weather_provider'>"));
    snprintf(buf, sizeof(buf), "<option value='0'%s>Weather Underground</option>", cfg->weather_provider == 0 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<option value='1'%s>Ambient Weather</option>", cfg->weather_provider == 1 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</select>"));
    char weather_station[768];
    html_escape(cfg->weather_station, weather_station, sizeof(weather_station));
    snprintf(buf, sizeof(buf), "<label id='weather-station-label'>Station ID or Ambient name / MAC</label><input name='weather_station' maxlength='127' value=\"%s\" autocapitalize='none' spellcheck='false'><p class='hint' id='weather-station-help'>Weather Underground: PWS station ID (not its upload password). Ambient: exact station name or MAC address; matching is case-insensitive.</p>", weather_station);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<label id='weather-api-label'>Station API key</label><input name='weather_api_key' data-saved='%u' data-provider='%u' type='password' maxlength='128' autocomplete='new-password' placeholder='%s'><label class='check'><input type='checkbox' name='clear_weather_api_key'> Clear saved key</label>", !!cfg->weather_api_key[0], cfg->weather_provider, cfg->weather_api_key[0] ? "Saved - leave blank to keep" : "Not configured");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<fieldset id='weather-ambient-key'><label>Ambient application key</label><input name='weather_app_key' data-saved='%u' type='password' maxlength='128' autocomplete='new-password' placeholder='%s'><label class='check'><input type='checkbox' name='clear_weather_app_key'> Clear saved key</label></fieldset>", !!cfg->weather_app_key[0], cfg->weather_app_key[0] ? "Saved - leave blank to keep" : "Not configured");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<p class='hint'>Blank keys keep saved credentials. Enter a new station API key when changing station providers.</p></fieldset></section><section class='card' data-tab='weather'><h2>Forecast</h2><fieldset id='weather-forecast-settings'>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<label>Forecast source</label><select name='weather_forecast'>"));
    snprintf(buf, sizeof(buf), "<option value='0'%s>Open-Meteo — hourly and daily</option>", cfg->weather_forecast == 0 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<option value='1'%s>Weather Underground — daily</option>", cfg->weather_forecast == 1 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<option value='2'%s>No forecast</option>", cfg->weather_forecast == 2 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</select>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<p class='hint' id='weather-forecast-help' aria-live='polite'>Open-Meteo needs no key. Weather Underground requires a key with forecast access.</p>"));
    snprintf(buf, sizeof(buf), "<fieldset id='weather-wu-key'><label id='weather-forecast-key-label'>Weather Underground forecast API key</label><input name='weather_forecast_key' data-saved='%u' type='password' maxlength='128' autocomplete='new-password' placeholder='%s'><label class='check'><input type='checkbox' name='clear_weather_forecast_key'> Clear saved key</label></fieldset>", !!cfg->weather_forecast_key[0], cfg->weather_forecast_key[0] ? "Saved - leave blank to keep" : "Not configured");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<p class='hint'>Forecasts use the station location and refresh every 15 minutes. Set the display timezone to match your station.</p></fieldset></section><section class='card full' data-tab='weather'><h2>Units &amp; refresh</h2><fieldset id='weather-display-settings'><div class='row'><div>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "<label>Display units</label><select name='weather_units'>"));
    snprintf(buf, sizeof(buf), "<option value='0'%s>Fahrenheit / mph / inches</option>", cfg->weather_units == 0 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    snprintf(buf, sizeof(buf), "<option value='1'%s>Celsius / km/h / mm</option>", cfg->weather_units == 1 ? " selected" : "");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</select>"));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</div><div>"));
    snprintf(buf, sizeof(buf), "<label>Observation refresh (minutes)</label><input name='weather_poll_minutes' type='number' min='1' max='30' required value='%u'>", cfg->weather_poll_minutes);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</div></div></fieldset></section>"));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card full' data-tab='sensors'><h2>Live sensor readings</h2>"
        "<div class='hint'>Live measurements from the panel (no MQTT required). Updates every 2 seconds while this tab is open.</div>"
        "<div class='row' style='margin-top:14px'>"
        "<div style='padding:16px;border:1px solid var(--line);border-radius:12px'>"
        "<div class='eyebrow'>VEML7700 &middot; Ambient light</div>"
        "<div id='live-lux' style='font-size:28px;font-weight:700;margin:8px 0'>-- lx</div>"
        "<div id='live-light-status' class='hint' role='status'>Connecting...</div></div>"
        "<div style='padding:16px;border:1px solid var(--line);border-radius:12px'>"
        "<div class='eyebrow'>SEN0610 &middot; Room occupancy</div>"
        "<div id='live-occupancy' style='font-size:28px;font-weight:700;margin:8px 0'>--</div>"
        "<div id='live-presence-status' class='hint' role='status'>Connecting...</div></div></div>"
        "<div id='live-connection' class='hint' aria-live='polite'>Connecting to the panel...</div>"
        "</section>"));

    snprintf(buf, sizeof(buf),
             "<section class='card' data-tab='sensors'><h2>Ambient light</h2>"
             "<label>Ambient light sensor</label><select name='ambient_light_enabled'>"
             "<option value='0'%s>Disabled</option><option value='1'%s>VEML7700 (I2C 0x10)</option></select>"
             "<label>Reporting interval (seconds)</label><input name='sensor_interval_seconds' type='number' min='1' max='60' required value='%u'>"
             "<div class='hint'>Connect a 3.3 V compatible VEML7700 to the shared I2C bus. Home Assistant automatically discovers Ambient light under this panel. Missing sensors report unavailable. Save and reboot to apply.</div></section>",
             cfg->ambient_light_enabled ? "" : " selected",
             cfg->ambient_light_enabled ? " selected" : "", cfg->sensor_interval_seconds);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    snprintf(buf, sizeof(buf),
             "<section class='card' data-tab='sensors'><h2>Presence sensor</h2>"
             "<label>Sensor</label><select name='presence_enabled'>"
             "<option value='0'%s>Disabled</option><option value='1'%s>Gravity C4001 (SEN0610, I2C)</option></select>"
             "<label>I2C address (match hardware switch)</label><select name='presence_address'>"
             "<option value='42'%s>0x2A</option><option value='43'%s>0x2B</option></select>"
             "<label>Maximum detection range (meters)</label><input type='number' name='presence_max_m' min='3' max='8' required value='%u'>"
             "<label>Trigger sensitivity (0-9)</label><input type='number' name='presence_trigger_sensitivity' min='0' max='9' required value='%u'>"
             "<label>Hold sensitivity (0-9)</label><input type='number' name='presence_keep_sensitivity' min='0' max='9' required value='%u'>"
             "<label>Vacancy delay (seconds)</label><input type='number' name='presence_hold_seconds' min='2' max='120' required value='%u'>"
             "<div class='hint'>Set the sensor hardware to I2C. Reports Occupancy through Home Assistant MQTT discovery, independently of lux reporting. Range starts at 0.3 m; practical coverage depends on mounting. Save and reboot to apply.</div></section>",
             cfg->presence_enabled ? "" : " selected", cfg->presence_enabled ? " selected" : "",
             cfg->presence_address == 42 ? " selected" : "", cfg->presence_address == 43 ? " selected" : "",
             cfg->presence_max_m, cfg->presence_trigger_sensitivity, cfg->presence_keep_sensitivity,
             cfg->presence_hold_seconds);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card' data-tab='display'><h2>Tapo color circles</h2>"
        "<div class='hint'>Choose the six preset colors, ordered left to right on the display. "
        "These colors apply to every theme after Save &amp; reboot.</div><div class='presets'>"));
    for (int i = 0; i < PANEL_COLOR_PRESET_COUNT; ++i) {
        snprintf(buf, sizeof(buf),
                 "<div><label for='color_%d'>Circle %d</label>"
                 "<input id='color_%d' name='color_%d' type='color' value='#%06lx'></div>",
                 i, i + 1, i, i, (unsigned long)cfg->color_presets[i]);
        ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, "</div></section>"));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card full' data-tab='home-assistant'><h2>MQTT</h2>"));

    snprintf(buf, sizeof(buf),
             "<div class='row'><div><label>Broker URI</label><input name='mqtt_uri' maxlength='191' value=\"%s\" placeholder='mqtt://192.168.1.2'></div>"
             "<div><label>Base topic</label><input name='mqtt_base_topic' maxlength='127' value=\"%s\"></div></div>",
             mqtt_uri, mqtt_topic);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    snprintf(buf, sizeof(buf),
             "<div class='row'><div><label>Panel ID</label><input name='panel_id' required pattern='[a-z0-9_-]+' maxlength='31' value=\"%s\" autocapitalize='none' spellcheck='false'></div>"
             "<div><label>Effective topic root</label><input id='topic-preview' value=\"%s/%s\" readonly></div></div>",
             panel_id, mqtt_topic, panel_id);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<div class='hint'>Each panel must have a unique ID. Fresh panels default to a stable ID derived from their MAC address, so multiple panels can share one broker and one base topic safely.</div>"));

    snprintf(buf, sizeof(buf),
             "<div class='row'><div><label>Home Assistant discovery prefix</label>"
             "<input name='mqtt_discovery_prefix' required maxlength='63' value=\"%s\" autocapitalize='none' spellcheck='false'></div>"
             "<div><label>Discovery status topic</label><input id='discovery-preview' value=\"%s/status\" readonly></div></div>",
             mqtt_discovery, mqtt_discovery);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<div class='hint'>Home Assistant's default MQTT discovery prefix is <b>homeassistant</b>. "
        "This is separate from the panel runtime base topic <b>home/7c-panel</b>. "
        "If you change the base topic, set <b>panel_base_topic</b> in the Home Assistant package to the same value, "
        "otherwise Home Assistant will not receive panel commands.</div>"));

    snprintf(buf, sizeof(buf),
             "<div class='row'><div><label>Username</label><input name='mqtt_username' maxlength='63' value=\"%s\" autocomplete='off'></div>"
             "<div><label>Password</label><input name='mqtt_password' type='password' maxlength='127' placeholder='Leave blank to keep current password' autocomplete='new-password'></div></div>",
             mqtt_user);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<label class='check'><input type='checkbox' name='clear_mqtt_password' value='1'>Clear saved MQTT password</label>"
        "</section>"));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card full' data-tab='home-assistant'><h2>Home Assistant targets</h2>"
        "<div class='hint' id='entity-status' role='status'>Choose a Home Assistant entity or enter its ID.</div>"
        "<button hidden class='secondary' id='entity-refresh' type='button'>Refresh entity list</button>"));

    snprintf(buf, sizeof(buf),
             "<div class='row'><div><label>Light Strips</label>"
             "<input name='ha_tapo_entity' maxlength='127' value=\"%s\" placeholder='light.tapo_led_strips' autocapitalize='none' spellcheck='false'></div>"
             "<div><label>Main Lights</label>"
             "<input name='ha_overhead_entity' maxlength='127' value=\"%s\" placeholder='light.office_overhead' autocapitalize='none' spellcheck='false'></div></div>",
             ha_tapo, ha_overhead);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    snprintf(buf, sizeof(buf),
             "<div class='row'><div><label>Ceiling fan / switch</label>"
             "<input name='ha_fan_entity' maxlength='127' value=\"%s\" placeholder='fan.office_fan or switch.office_fan' autocapitalize='none' spellcheck='false'></div>"
             "<div><label>Alexa / media player</label>"
             "<input name='ha_echo_entity' maxlength='127' value=\"%s\" placeholder='media_player.office_echo' autocapitalize='none' spellcheck='false'></div></div>",
             ha_fan, ha_echo);
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<div class='hint'>Leave a field blank to leave that control unmapped. Light controls require light.*, Echo requires media_player.*, "
        "fan accepts fan.* or switch.*.</div>"
        "</section>"));

    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card' data-tab='system'><h2>Firmware updates</h2>"
        "<p class='muted'>Install a new firmware version from your browser. Your saved settings stay in place.</p>"
        "<a class='button-link secondary' href='/firmware'>Open firmware updater &rarr;</a>"
        "<p class='hint'>Set an administrator password before your first upload.</p></section>"));
    snprintf(buf, sizeof(buf),
        "<section class='card' data-tab='system'><h2>Diagnostics</h2>"
        "<p class='muted'>Recent device messages and a status summary, for troubleshooting without a serial cable. The log survives restarts but not a power cycle.</p>"
        "<a class='button-link secondary' href='/api/logs' target='_blank' rel='noopener'>Open device log &rarr;</a>"
        "<label>Live console stream</label><select name='console_stream_enabled'>"
        "<option value='0'%s>Off</option><option value='1'%s>On (TCP port 2323)</option></select>"
        "<div class='hint'>Follows the console live, read only: run <code>nc %s 2323</code> and enter the administrator password. "
        "The password and the log cross the network unencrypted, as with this page; leave it off when you are not troubleshooting.</div></section>",
        cfg->console_stream_enabled ? "" : " selected", cfg->console_stream_enabled ? " selected" : "",
        network_get_sta_ip() ? network_get_sta_ip() : "panel-address");
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req,
        "<section class='card full danger-card' data-tab='system'><h2>Restart or reset</h2>"
        "<p class='hint'>Reboot keeps your saved settings. Unsaved edits will be discarded.</p>"
        "<p class='hint'>Reset configuration restores firmware defaults for Wi-Fi, MQTT, display, sensors, and administrator access, and clears the automatic update URL and any uploaded update certificate. The panel will restart.</p>"
        "<div class='actions'><button class='secondary' type='submit' form='reboot-form'>Reboot</button>"
        "<button class='danger' type='submit' form='reset-form'>Reset configuration</button></div></section>"
        "</div><div class='savebar'><div><strong id='change-status'>Settings ready</strong>"
        "<small>Saving applies all tabs and restarts the panel.</small></div><div class='actions'>"
        "<button class='secondary' id='discard-settings' type='reset'>Discard changes</button>"
        "<button id='save-settings' type='submit'>Save &amp; restart</button>"
        "</div></div></form>"));
    snprintf(buf, sizeof(buf), "<form id='reset-form' method='post' action='/reset'><input type='hidden' name='csrf' value='%s'></form>", web_security_token());
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));

    snprintf(buf, sizeof(buf), "<form id='reboot-form' method='post' action='/reboot'><input type='hidden' name='csrf' value='%s'></form>", web_security_token());
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, buf));
    ESP_ERROR_CHECK_WITHOUT_ABORT(send_chunk(req, PAGE_FOOT));
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t read_request_body(httpd_req_t *req, char **out_body)
{
    if (req->content_len <= 0 || req->content_len > 8192) {
        return ESP_ERR_INVALID_SIZE;
    }

    char *body = malloc(req->content_len + 1);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    size_t received = 0;
    unsigned timeouts = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (n <= 0) {
            free(body);
            return ESP_FAIL;
        }
        timeouts = 0;
        received += (size_t)n;
    }

    body[received] = '\0';
    *out_body = body;
    return ESP_OK;
}

static esp_err_t save_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    char *body = NULL;
    esp_err_t err = read_request_body(req, &body);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form body");
        return ESP_OK;
    }

    char csrf[34];
    if (!form_get(body, "csrf", csrf, sizeof(csrf)) || !web_security_check_token(csrf)) {
        free(body);
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Session expired. Reload settings and try again.");
        return ESP_OK;
    }
    panel_settings_t updated = *settings_get();
    char tmp[256];

    char password[PANEL_ADMIN_PASSWORD_MAX + 2];
    if (form_get(body, "admin_password", password, sizeof(password)) && password[0]) {
        size_t length = strlen(password);
        bool valid = length >= 8 && length <= PANEL_ADMIN_PASSWORD_MAX;
        for (size_t i = 0; i < length; ++i) {
            if ((unsigned char)password[i] < 32 || (unsigned char)password[i] > 126) valid = false;
        }
        if (!valid) {
            free(body);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Administrator password must be 8-64 printable ASCII characters.");
            return ESP_OK;
        }
        strlcpy(updated.admin_password, password, sizeof(updated.admin_password));
    }
    /* Without a password every page, including this one, is open to the whole
     * network, so nothing is stored until one has been chosen. */
    if (!updated.admin_password[0]) {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Set an administrator password (8-64 characters) before saving settings.");
        return ESP_OK;
    }

    /* One extra byte detects overlong input instead of silently truncating it.
     * Missing fields preserve the hostname for older clients. */
    char hostname[PANEL_HOSTNAME_MAX + 2];
    if (form_get(body, "hostname", hostname, sizeof(hostname))) {
        if (!settings_valid_hostname(hostname)) {
            free(body);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                "Invalid hostname. Use 1-32 lowercase letters, digits or hyphens; no leading/trailing hyphen or domain suffix.");
            return ESP_OK;
        }
        strlcpy(updated.hostname, hostname, sizeof(updated.hostname));
    }

    struct text_field {
        const char *name;
        const char *label;
        char *value;
        size_t size;
        bool keep_when_blank; /* secrets: blank keeps the saved value */
    };
    const struct text_field text_fields[] = {
        {"wifi_ssid", "Wi-Fi SSID", updated.wifi_ssid, sizeof(updated.wifi_ssid), false},
        {"wifi_password", "Wi-Fi password", updated.wifi_password, sizeof(updated.wifi_password), true},
        {"mqtt_uri", "MQTT broker URI", updated.mqtt_uri, sizeof(updated.mqtt_uri), false},
        {"mqtt_username", "MQTT username", updated.mqtt_username, sizeof(updated.mqtt_username), false},
        {"mqtt_password", "MQTT password", updated.mqtt_password, sizeof(updated.mqtt_password), true},
        {"mqtt_base_topic", "MQTT base topic", updated.mqtt_base_topic, sizeof(updated.mqtt_base_topic), false},
        {"mqtt_discovery_prefix", "Discovery prefix", updated.mqtt_discovery_prefix,
         sizeof(updated.mqtt_discovery_prefix), false},
        {"panel_id", "Panel ID", updated.panel_id, sizeof(updated.panel_id), false},
        {"display_title", "Display title", updated.display_title, sizeof(updated.display_title), false},
        {"ha_tapo_entity", "Light Strips entity", updated.ha_tapo_entity, sizeof(updated.ha_tapo_entity), false},
        {"ha_overhead_entity", "Main Lights entity", updated.ha_overhead_entity,
         sizeof(updated.ha_overhead_entity), false},
        {"ha_fan_entity", "Fan entity", updated.ha_fan_entity, sizeof(updated.ha_fan_entity), false},
        {"ha_echo_entity", "Alexa entity", updated.ha_echo_entity, sizeof(updated.ha_echo_entity), false},
        {"timezone", "Timezone", updated.timezone, sizeof(updated.timezone), false},
    };
    for (size_t i = 0; i < sizeof(text_fields) / sizeof(text_fields[0]); ++i) {
        const struct text_field *field = &text_fields[i];
        int found = form_get_bounded(body, field->name, tmp, field->size);
        if (found < 0) {
            free(body);
            char message[96];
            snprintf(message, sizeof(message), "%s is too long (maximum %u characters).",
                     field->label, (unsigned)(field->size - 1));
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, message);
            return ESP_OK;
        }
        if (found && (!field->keep_when_blank || tmp[0])) {
            strlcpy(field->value, tmp, field->size);
        }
    }
    if (form_has(body, "clear_wifi_password")) updated.wifi_password[0] = '\0';
    if (form_has(body, "clear_mqtt_password")) updated.mqtt_password[0] = '\0';

    const char *weather_keys[] = {"weather_station", "weather_api_key", "weather_app_key", "weather_forecast_key"};
    char *weather_targets[] = {updated.weather_station, updated.weather_api_key, updated.weather_app_key, updated.weather_forecast_key};
    for (unsigned i = 0; i < 4; ++i) {
        char value[130];
        if (form_get(body, weather_keys[i], value, sizeof(value))) {
            size_t limit = i ? 128 : 127;
            bool valid = strlen(value) <= limit;
            for (const char *p = value; *p; ++p) if ((unsigned char)*p < 32 || (unsigned char)*p == 127) valid = false;
            if (!valid) {
                free(body);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid weather station or key length.");
                return ESP_OK;
            }
            if (!i || value[0]) strlcpy(weather_targets[i], value, limit + 1);
        }
        if (i) {
            char clear_name[64];
            snprintf(clear_name, sizeof(clear_name), "clear_%s", weather_keys[i]);
            if (form_has(body, clear_name)) weather_targets[i][0] = 0;
        }
    }

    struct sensor_field { const char *name; uint8_t *value; long min; long max; };
    struct sensor_field sensor_fields[] = {
        {"weather_provider", &updated.weather_provider, 0, 1},
        {"weather_forecast", &updated.weather_forecast, 0, 2},
        {"weather_units", &updated.weather_units, 0, 1},
        {"weather_poll_minutes", &updated.weather_poll_minutes, 1, 30},

        {"sleep_enabled", &updated.sleep_enabled, 0, 1},
        {"sleep_delay_seconds", &updated.sleep_delay_seconds, 5, 240},
        {"touch_wake_minutes", &updated.touch_wake_minutes, 1, 30},
        {"quiet_hours_enabled", &updated.quiet_hours_enabled, 0, 1},
        {"quiet_idle_seconds", &updated.quiet_idle_seconds, 10, 255},
        {"auto_brightness", &updated.auto_brightness, 0, 1},
        {"brightness_min", &updated.brightness_min, 5, 100},
        {"brightness_max", &updated.brightness_max, 5, 100},
        {"weather_enabled", &updated.weather_enabled, 0, 1},

        {"console_stream_enabled", &updated.console_stream_enabled, 0, 1},
        {"ambient_light_enabled", &updated.ambient_light_enabled, 0, 1},
        {"sensor_interval_seconds", &updated.sensor_interval_seconds, 1, 60},
        {"presence_enabled", &updated.presence_enabled, 0, 1},
        {"presence_address", &updated.presence_address, 42, 43},
        {"presence_max_m", &updated.presence_max_m, 3, 8},
        {"presence_trigger_sensitivity", &updated.presence_trigger_sensitivity, 0, 9},
        {"presence_keep_sensitivity", &updated.presence_keep_sensitivity, 0, 9},
        {"presence_hold_seconds", &updated.presence_hold_seconds, 2, 120},
    };
    for (size_t i = 0; i < sizeof(sensor_fields) / sizeof(sensor_fields[0]); ++i) {
        if (form_get(body, sensor_fields[i].name, tmp, sizeof(tmp))) {
            char *end = NULL;
            long value = strtol(tmp, &end, 10);
            if (!tmp[0] || *end || value < sensor_fields[i].min || value > sensor_fields[i].max) {
                free(body);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid sensor setting.");
                return ESP_OK;
            }
            *sensor_fields[i].value = (uint8_t)value;
        }
    }

    /* Missing fields keep the saved window (older clients). */
    const char *time_fields[] = {"quiet_start", "quiet_end"};
    uint16_t *time_targets[] = {&updated.quiet_start_minute, &updated.quiet_end_minute};
    for (unsigned i = 0; i < 2; ++i) {
        if (form_get(body, time_fields[i], tmp, sizeof(tmp)) && !parse_time_of_day(tmp, time_targets[i])) {
            free(body);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid touch-only hours. Use HH:MM (24-hour).");
            return ESP_OK;
        }
    }

    if (form_get(body, "theme", tmp, sizeof(tmp))) {
        long theme = strtol(tmp, NULL, 10);
        if (theme >= 0 && theme <= 3) {
            updated.theme = (uint8_t)theme;
        }
    }

    if (form_get(body, "backlight", tmp, sizeof(tmp))) {
        long backlight = strtol(tmp, NULL, 10);
        if (backlight >= 0 && backlight <= 100) {
            updated.backlight_percent = (uint8_t)backlight;
        }
    }

    for (int i = 0; i < PANEL_COLOR_PRESET_COUNT; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "color_%d", i);
        /* Missing fields preserve saved colors for older clients. */
        if (form_get(body, key, tmp, sizeof(tmp)) &&
            !parse_preset_color(tmp, &updated.color_presets[i])) {
            free(body);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "Invalid circle color. Use #RRGGBB.");
            return ESP_OK;
        }
    }

    if (!valid_panel_id(updated.panel_id)) {
        free(body);
        httpd_resp_send_err(
            req,
            HTTPD_400_BAD_REQUEST,
            "Invalid panel ID. Use 1-31 lowercase letters, digits, '-' or '_'.");
        return ESP_OK;
    }

    if (!valid_display_title(updated.display_title)) {
        free(body);
        httpd_resp_send_err(
            req,
            HTTPD_400_BAD_REQUEST,
            "Invalid display title. Use 1-31 printable characters.");
        return ESP_OK;
    }

    if (!valid_mqtt_prefix(updated.mqtt_discovery_prefix)) {
        free(body);
        httpd_resp_send_err(
            req,
            HTTPD_400_BAD_REQUEST,
            "Invalid Home Assistant MQTT discovery prefix.");
        return ESP_OK;
    }

    if (!valid_mqtt_uri(updated.mqtt_uri)) {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "Invalid MQTT broker URI. Use mqtt://host, mqtts://host, ws://host or wss://host, optionally with :port.");
        return ESP_OK;
    }

    if (updated.weather_enabled && updated.weather_provider != settings_get()->weather_provider &&
        (!form_get(body,"weather_api_key",tmp,sizeof(tmp)) || !tmp[0])) {
        free(body);
        httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Enter a new station API key when changing weather providers.");
        return ESP_OK;
    }
    if (updated.weather_enabled && (!updated.weather_station[0] || !updated.weather_api_key[0] ||
        (updated.weather_provider == 1 && !updated.weather_app_key[0]) ||
        (updated.weather_provider == 1 && updated.weather_forecast == 1 && !updated.weather_forecast_key[0]))) {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Enter station and provider keys. Ambient also needs an application key; WU forecasts with Ambient need a separate WU key.");
        return ESP_OK;
    }
    if (updated.brightness_min > updated.brightness_max) {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Minimum brightness must not exceed maximum brightness.");
        return ESP_OK;
    }
    if (!valid_home_assistant_targets(&updated)) {
        free(body);
        httpd_resp_send_err(
            req,
            HTTPD_400_BAD_REQUEST,
            "Invalid Home Assistant entity ID or entity domain");
        return ESP_OK;
    }

    free(body);

    size_t mqtt_base_len = strlen(updated.mqtt_base_topic);
    while (mqtt_base_len > 0 && updated.mqtt_base_topic[mqtt_base_len - 1] == '/') {
        updated.mqtt_base_topic[--mqtt_base_len] = '\0';
    }
    if (updated.mqtt_base_topic[0] == '\0') {
        strlcpy(updated.mqtt_base_topic, "home/7c-panel", sizeof(updated.mqtt_base_topic));
    }
    size_t discovery_len = strlen(updated.mqtt_discovery_prefix);
    while (discovery_len > 0 && updated.mqtt_discovery_prefix[discovery_len - 1] == '/') {
        updated.mqtt_discovery_prefix[--discovery_len] = '\0';
    }
    if (updated.mqtt_discovery_prefix[0] == '\0') {
        strlcpy(updated.mqtt_discovery_prefix, "homeassistant",
                sizeof(updated.mqtt_discovery_prefix));
    }
    if (updated.timezone[0] == '\0') {
        strlcpy(updated.timezone, "EST5EDT,M3.2.0/2,M11.1.0/2", sizeof(updated.timezone));
    }

    err = settings_save(&updated);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save web configuration: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to save configuration");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Configuration saved; rebooting to apply settings");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req,
        "<!doctype html><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<body style='background:#07111c;color:#fff;font-family:system-ui;padding:30px'>"
        "<h2>Configuration saved</h2><p>The panel is rebooting now. Reconnect in a few seconds.</p></body>");

    vTaskDelay(pdMS_TO_TICKS(700));
    esp_restart();
    return ESP_OK;
}

static esp_err_t reboot_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    char *body = NULL, csrf[34];
    esp_err_t err = read_request_body(req, &body);
    bool valid = err == ESP_OK && form_get(body, "csrf", csrf, sizeof(csrf)) && web_security_check_token(csrf);
    free(body);
    if (!valid) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Session expired. Reload settings and try again.");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "Reboot requested from web configuration");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req,
        "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Panel rebooting</title></head><body style='background:#07111c;color:#fff;font-family:system-ui;padding:30px'>"
        "<h2>Panel rebooting</h2><p>Your saved settings have been kept. Wait a few seconds for the panel to reconnect.</p>"
        "<a style='color:#79cfff' href='/#system'>Reconnect to panel</a></body></html>");
    vTaskDelay(pdMS_TO_TICKS(700));
    esp_restart();
    return ESP_OK;
}

static esp_err_t reset_handler(httpd_req_t *req)
{
    if (!web_security_authorize(req, false)) return ESP_OK;
    char *body = NULL, csrf[34];
    esp_err_t err = read_request_body(req, &body);
    bool valid = err == ESP_OK && form_get(body, "csrf", csrf, sizeof(csrf)) && web_security_check_token(csrf);
    free(body);
    if (!valid) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Session expired. Reload settings and try again.");
        return ESP_OK;
    }
    err = settings_reset();
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to reset configuration");
        return ESP_OK;
    }

    ESP_LOGW(TAG, "Saved configuration reset to firmware defaults; rebooting");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req,
        "<!doctype html><body style='background:#07111c;color:#fff;font-family:system-ui;padding:30px'>"
        "<h2>Configuration reset</h2><p>The panel is rebooting with firmware defaults.</p></body>");
    vTaskDelay(pdMS_TO_TICKS(700));
    esp_restart();
    return ESP_OK;
}

esp_err_t web_config_start(void)
{
    if (s_server) {
        return ESP_OK;
    }

    web_security_init();
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 15;
    config.stack_size = 12288;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_handler,
    };
    const httpd_uri_t save = {
        .uri = "/save",
        .method = HTTP_POST,
        .handler = save_handler,
    };
    const httpd_uri_t reset = {
        .uri = "/reset",
        .method = HTTP_POST,
        .handler = reset_handler,
    };

    const httpd_uri_t reboot = {
        .uri = "/reboot",
        .method = HTTP_POST,
        .handler = reboot_handler,
    };

    const httpd_uri_t entity_page = {
        .uri = "/api/ha-entities", .method = HTTP_GET, .handler = entity_page_handler,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &entity_page));
    const httpd_uri_t sensor_status = {
        .uri = "/api/sensors",
        .method = HTTP_GET,
        .handler = sensor_status_handler,
    };
    const httpd_uri_t logs = {
        .uri = "/api/logs",
        .method = HTTP_GET,
        .handler = log_handler,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &logs));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &sensor_status));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &reboot));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &root));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &save));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &reset));
    ESP_ERROR_CHECK(ota_update_register(s_server));

    if (network_is_connected() && network_get_sta_ip()) {
        ESP_LOGI(TAG, "Configuration UI: http://%s/", network_get_sta_ip());
    }
    if (network_config_ap_active()) {
        ESP_LOGI(TAG, "Configuration UI: http://192.168.4.1/");
    }

    return ESP_OK;
}


