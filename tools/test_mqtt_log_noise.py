#!/usr/bin/env python3
"""Check that repeated state replies and the entity catalogue stay out of the device log."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'main/mqtt_bridge.c').read_text()


def cut(start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


code = (cut('#define RX_STATE_SLOTS', 'static void handle_state_message(')
        + cut('static void log_rx_event(', 'static void publish_targeted_json(')
        + cut('/* Route one complete message', '/*\n * esp-mqtt delivers'))

STUB = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static const char *TAG = "test";
static int logged, applied, catalogue, requests;
static bool last_apply_repeat;
static void count_log(const char *tag, const char *format, ...) { (void)tag; (void)format; logged++; }
#define ESP_LOGI(tag, ...) count_log(tag, __VA_ARGS__)
typedef struct {
    int msg_id, qos, retain, dup;
    char *topic; int topic_len;
    char *data; int data_len;
    int current_data_offset, total_data_len;
} esp_mqtt_event_t;
typedef esp_mqtt_event_t *esp_mqtt_event_handle_t;
static const char *s_topic_state_tapo = "p/state/tapo", *s_topic_state_overhead = "p/state/overhead";
static const char *s_topic_state_fan = "p/state/fan", *s_topic_state_echo = "p/state/echo";
static const char *s_topic_entity_page = "p/entity_page", *s_topic_ha_status = "homeassistant/status";
static const char *s_topic_refresh_command = "p/refresh";
static const char *s_topic_changed = "base/changed";
static volatile bool s_state_nudged;
static bool topic_equals(esp_mqtt_event_handle_t e, const char *t)
{ return (int)strlen(t) == e->topic_len && !memcmp(t, e->topic, (size_t)e->topic_len); }
static bool payload_equals(esp_mqtt_event_handle_t e, const char *t)
{ return (int)strlen(t) == e->data_len && !memcmp(t, e->data, (size_t)e->data_len); }
static void accept_entity_page(esp_mqtt_event_handle_t e) { (void)e; catalogue++; }
static void publish_home_assistant_discovery(void) {}
static void resync_light_auto(void) {}
static void publish_state_request(bool announce) { assert(announce); requests++; }
static bool s_rx_repeat;
static void handle_state_message(esp_mqtt_event_handle_t e) { (void)e; applied++; last_apply_repeat = s_rx_repeat; }
'''

TEST = r'''
static void deliver(const char *topic, const char *data)
{
    esp_mqtt_event_t e = {0};
    e.topic = (char *)topic; e.topic_len = (int)strlen(topic);
    e.data = (char *)data; e.data_len = (int)strlen(data); e.total_data_len = e.data_len;
    dispatch_data(&e);
}
int main(void)
{
    /* The first state of each control is logged and applied. */
    deliver("p/state/fan", "{\"on\":false}");
    deliver("p/state/tapo", "{\"on\":false}");
    assert(logged == 2 && applied == 2 && !last_apply_repeat);
    /* The same reply to the next poll is applied but not logged. */
    deliver("p/state/fan", "{\"on\":false}");
    assert(logged == 2 && applied == 3 && last_apply_repeat);
    /* A change is logged, and so is the change back. */
    deliver("p/state/fan", "{\"on\":true}");
    assert(logged == 3 && applied == 4 && !last_apply_repeat);
    deliver("p/state/fan", "{\"on\":false}");
    assert(logged == 4 && !last_apply_repeat);
    /* Controls are tracked separately even with identical payloads. */
    deliver("p/state/overhead", "{\"on\":false}");
    assert(logged == 5 && !last_apply_repeat);
    deliver("p/state/tapo", "{\"on\":false}");
    assert(logged == 5 && last_apply_repeat);
    /* Same length, different content. */
    deliver("p/state/echo", "{\"volume\":40}");
    deliver("p/state/echo", "{\"volume\":41}");
    assert(logged == 7 && !last_apply_repeat);
    /* Entity catalogue pages are delivered to the settings page without a log line. */
    deliver("p/entity_page", "{\"request\":3,\"entities\":[[\"switch.other\",\"Other\"]]}");
    assert(logged == 7 && catalogue == 1 && applied == 9);
    /* Other topics are still logged; the birth message also logs its own line. */
    deliver("p/refresh", "PRESS");
    assert(logged == 9 && requests == 1);
    deliver("homeassistant/status", "online");
    assert(logged == 11 && requests == 2);
    /* "Something changed" from Home Assistant is frequent: no log line, and
     * the request it prompts is left to the rate-limited poll. */
    deliver("base/changed", "1");
    assert(logged == 11 && requests == 2 && applied == 9 && s_state_nudged);
    /* A new broker session logs each control's state once more. */
    rx_repeat_reset();
    deliver("p/state/fan", "{\"on\":false}");
    assert(logged == 12 && !last_apply_repeat);
    puts("MQTT repeat suppression and entity catalogue logging checks passed");
}
'''

with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    body = code.replace('static bool s_rx_repeat; /* the message being handled repeats the last one */', '')
    (tmp / 'test.c').write_text(STUB + body + TEST)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    str(tmp / 'test.c'), '-o', str(tmp / 'test')], check=True)
    subprocess.run([str(tmp / 'test')], check=True)
