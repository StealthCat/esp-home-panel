#!/usr/bin/env python3
"""Exercise the production MQTT fragment reassembly with a fake event stream."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'main/mqtt_bridge.c').read_text()
start = source.index('#define MQTT_RX_MAX')
end = source.index('static void mqtt_event_handler(', start)
code = source[start:end]

STUB = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG = "test";
typedef struct {
    int msg_id, qos, retain, dup;
    char *topic; int topic_len;
    char *data; int data_len;
    int current_data_offset, total_data_len;
} esp_mqtt_event_t;
typedef esp_mqtt_event_t *esp_mqtt_event_handle_t;
static char *alloc_string(size_t len) { return malloc(len); }
static char got_topic[64], got_data[64];
static int dispatched;
static void dispatch_data(esp_mqtt_event_handle_t e)
{
    assert(e->current_data_offset == 0 && e->total_data_len == e->data_len);
    snprintf(got_topic, sizeof(got_topic), "%.*s", e->topic_len, e->topic);
    snprintf(got_data, sizeof(got_data), "%.*s", e->data_len, e->data);
    dispatched++;
}
'''

TEST = r'''
static void deliver(const char *topic, const char *data, int offset, int total)
{
    esp_mqtt_event_t e = {0};
    e.topic = (char *)topic; e.topic_len = topic ? (int)strlen(topic) : 0;
    e.data = (char *)data; e.data_len = (int)strlen(data);
    e.current_data_offset = offset; e.total_data_len = total;
    handle_data_event(&e);
}
int main(void)
{
    /* Unfragmented messages pass straight through. */
    deliver("p/state/echo", "{\"volume\":5}", 0, 12);
    assert(dispatched == 1 && !strcmp(got_topic, "p/state/echo") && !strcmp(got_data, "{\"volume\":5}"));
    /* Later fragments carry no topic; the whole message is dispatched once. */
    deliver("p/state/echo", "{\"title\":", 0, 17);
    deliver(NULL, "\"ab", 9, 17);
    assert(dispatched == 1);
    deliver(NULL, "cde\"}", 12, 17);
    assert(dispatched == 2 && !strcmp(got_topic, "p/state/echo") && !strcmp(got_data, "{\"title\":\"abcde\"}"));
    /* A missing fragment drops the message instead of parsing garbage. */
    deliver("p/state/fan", "{\"on\":", 0, 11);
    deliver(NULL, "ue}", 8, 11);
    deliver(NULL, "tr", 6, 11);
    assert(dispatched == 2);
    /* Oversized messages are dropped, and stray fragments are ignored. */
    deliver("p/state/fan", "x", 0, MQTT_RX_MAX + 1);
    deliver(NULL, "y", 1, MQTT_RX_MAX + 1);
    assert(dispatched == 2 && !s_rx_data);
    /* A new message after a dropped one still works. */
    deliver("p/state/fan", "{\"on\":", 0, 11);
    deliver(NULL, "true}", 6, 11);
    assert(dispatched == 3 && !strcmp(got_data, "{\"on\":true}") && !s_rx_data);
    puts("MQTT fragment reassembly, ordering and size limit checks passed");
}
'''

with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    (tmp / 'test.c').write_text(STUB + code + TEST)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    str(tmp / 'test.c'), '-o', str(tmp / 'test')], check=True)
    subprocess.run([str(tmp / 'test')], check=True)
