#include "console_stream.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "log_buffer.h"
#include "settings.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

/* One client at a time, so these can be static instead of on the task stack. */
static char s_chunk[512];
static char s_wire[2 * sizeof(s_chunk)];

static bool send_all(int client, const char *data, size_t size)
{
    while (size) {
        int sent = send(client, data, size, 0);
        if (sent <= 0) return false; /* closed, or stalled past the send timeout */
        data += sent;
        size -= (size_t)sent;
    }
    return true;
}

static bool send_text(int client, const char *text) { return send_all(client, text, strlen(text)); }

/* Compare without stopping at the first difference. */
static bool password_matches(const char *given, const char *expected)
{
    size_t given_length = strlen(given), expected_length = strlen(expected);
    unsigned char difference = given_length != expected_length;
    for (size_t i = 0; i < expected_length; ++i) {
        difference |= (unsigned char)(expected[i] ^ given[i < given_length ? i : given_length]);
    }
    return expected_length > 0 && !difference;
}

static bool read_password(int client, char *out, size_t size)
{
    size_t length = 0;
    while (true) {
        char c;
        if (recv(client, &c, 1, 0) != 1) return false; /* closed or timed out */
        if (c == '\n') break;
        if (c == '\r') continue;
        if (length + 1 >= size) return false;
        out[length++] = c;
    }
    out[length] = '\0';
    return true;
}

void console_stream_serve(int client)
{
    struct timeval receive = {.tv_sec = 30}, transmit = {.tv_sec = 5};
    int enable = 1;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &receive, sizeof(receive));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &transmit, sizeof(transmit));
    setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable));

    const char *expected = settings_get()->admin_password;
    if (!expected[0]) {
        send_text(client, "Set an administrator password in the panel settings first.\r\n");
        return;
    }
    char given[PANEL_ADMIN_PASSWORD_MAX + 2];
    if (!send_text(client, "ESP Home Panel console\r\nPassword: ")) return;
    if (!read_password(client, given, sizeof(given)) || !password_matches(given, expected)) {
        memset(given, 0, sizeof(given));
        /* Slows guessing: there is only ever one connection being served. */
        vTaskDelay(pdMS_TO_TICKS(2000));
        send_text(client, "Access denied.\r\n");
        return;
    }
    memset(given, 0, sizeof(given));
    if (!send_text(client, "Connected (read only). Stored log follows, then live output.\r\n\r\n")) return;

    uint64_t cursor = 0;
    while (true) {
        size_t count = log_buffer_follow(&cursor, s_chunk, sizeof(s_chunk));
        if (count) {
            size_t wire = 0;
            for (size_t i = 0; i < count; ++i) {
                if (s_chunk[i] == '\n') s_wire[wire++] = '\r';
                s_wire[wire++] = s_chunk[i];
            }
            if (!send_all(client, s_wire, wire)) return;
            continue;
        }
        /* Idle: notice a client that went away, and discard anything typed. */
        char ignored[16];
        int received = recv(client, ignored, sizeof(ignored), MSG_DONTWAIT);
        if (received == 0 || (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) return;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

#ifndef CONSOLE_STREAM_HOST_TEST
static const char *TAG = "console";

static void console_task(void *argument)
{
    (void)argument;
    while (true) {
        int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct sockaddr_in address = {
            .sin_family = AF_INET, .sin_port = htons(CONSOLE_STREAM_PORT),
            .sin_addr.s_addr = htonl(INADDR_ANY),
        };
        int enable = 1;
        if (listener >= 0) setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
        if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
            listen(listener, 1) != 0) {
            ESP_LOGW(TAG, "Console stream unavailable (errno %d); retrying", errno);
            if (listener >= 0) close(listener);
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }
        ESP_LOGI(TAG, "Console stream listening on TCP port %d", CONSOLE_STREAM_PORT);
        while (true) {
            struct sockaddr_in peer;
            socklen_t peer_size = sizeof(peer);
            int client = accept(listener, (struct sockaddr *)&peer, &peer_size);
            if (client < 0) break;
            char name[16] = "?";
            inet_ntop(AF_INET, &peer.sin_addr, name, sizeof(name));
            ESP_LOGI(TAG, "Console stream connection from %s", name);
            console_stream_serve(client);
            close(client);
            ESP_LOGI(TAG, "Console stream connection from %s closed", name);
        }
        close(listener);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void console_stream_start(void)
{
    static bool started;
    if (started || !settings_get()->console_stream_enabled) return;
    if (xTaskCreate(console_task, "console", 4096, NULL, 2, NULL) == pdPASS) started = true;
    else ESP_LOGW(TAG, "Unable to start the console stream task");
}
#endif
