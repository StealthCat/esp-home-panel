#include "log_buffer.h"
#include <string.h>

#define LOG_RING_MAGIC 0x4c4f4731u /* "LOG1" */

static uint32_t ring_check(const log_ring_t *ring)
{
    return ring->magic ^ (ring->head * 2654435761u) ^ (ring->length * 40503u) ^ 0x5aa5c33cu;
}

void log_ring_open(log_ring_t *ring)
{
    if (ring->magic == LOG_RING_MAGIC && ring->head < LOG_RING_SIZE &&
        ring->length <= LOG_RING_SIZE && ring->check == ring_check(ring)) {
        ring->escape = false;
        return;
    }
    memset(ring, 0, sizeof(*ring));
    ring->magic = LOG_RING_MAGIC;
    ring->check = ring_check(ring);
}

void log_ring_write(log_ring_t *ring, const char *text, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = (unsigned char)text[i];
        /* Drop terminal colour sequences (ESC [ ... m) and other control bytes. */
        if (ring->escape) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ring->escape = false;
            continue;
        }
        if (c == 0x1b) {
            ring->escape = true;
            continue;
        }
        if (c == '\r' || (c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) continue;
        ring->data[ring->head] = (char)c;
        ring->head = (ring->head + 1) % LOG_RING_SIZE;
        if (ring->length < LOG_RING_SIZE) ++ring->length;
    }
    ring->check = ring_check(ring);
}

size_t log_ring_read(const log_ring_t *ring, char *out, size_t size)
{
    size_t count = ring->length < size ? ring->length : size;
    /* When out is too small keep the newest part. */
    size_t start = (ring->head + LOG_RING_SIZE - count) % LOG_RING_SIZE;
    for (size_t i = 0; i < count; ++i) out[i] = ring->data[(start + i) % LOG_RING_SIZE];
    return count;
}

size_t log_ring_read_from(const log_ring_t *ring, uint64_t total, uint64_t *cursor,
                          char *out, size_t size)
{
    if (*cursor > total) *cursor = total;
    uint64_t pending = total - *cursor;
    if (pending > ring->length) { /* fell behind: the oldest part is gone */
        pending = ring->length;
        *cursor = total - pending;
    }
    size_t count = pending < size ? (size_t)pending : size;
    size_t start = (ring->head + LOG_RING_SIZE - (size_t)pending) % LOG_RING_SIZE;
    for (size_t i = 0; i < count; ++i) out[i] = ring->data[(start + i) % LOG_RING_SIZE];
    *cursor += count;
    return count;
}

#ifndef LOG_BUFFER_HOST_TEST
#include <stdarg.h>
#include <stdio.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

/* Not initialised at start-up, so the contents survive software, panic and
 * watchdog resets. External RAM where the build allows it (the memory test at
 * boot leaves this segment alone); otherwise this falls back to internal RAM. */
static EXT_RAM_NOINIT_ATTR log_ring_t s_ring;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_console;
static uint64_t s_total; /* bytes ever stored, counting the history found at boot */

static void append(const char *text, size_t size)
{
    portENTER_CRITICAL_SAFE(&s_lock);
    uint32_t head = s_ring.head;
    log_ring_write(&s_ring, text, size);
    s_total += (s_ring.head + LOG_RING_SIZE - head) % LOG_RING_SIZE;
    portEXIT_CRITICAL_SAFE(&s_lock);
}

static int capture(const char *format, va_list args)
{
    char line[192];
    va_list copy;
    va_copy(copy, args);
    int length = vsnprintf(line, sizeof(line), format, copy);
    va_end(copy);
    if (length > 0) {
        bool cut = (size_t)length >= sizeof(line);
        append(line, cut ? sizeof(line) - 1 : (size_t)length);
        if (cut) append("...\n", 4);
    }
    return s_console ? s_console(format, args) : length;
}

void log_buffer_start(const char *restart_reason)
{
    if (s_console) return;
    log_ring_open(&s_ring);
    s_total = s_ring.length;
    char line[96];
    int length = snprintf(line, sizeof(line), "\n===== restart: %s =====\n",
                          restart_reason ? restart_reason : "unknown");
    if (length > 0) append(line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
    s_console = esp_log_set_vprintf(capture);
}

size_t log_buffer_copy(char *out, size_t size)
{
    portENTER_CRITICAL_SAFE(&s_lock);
    size_t count = log_ring_read(&s_ring, out, size);
    portEXIT_CRITICAL_SAFE(&s_lock);
    return count;
}

size_t log_buffer_follow(uint64_t *cursor, char *out, size_t size)
{
    portENTER_CRITICAL_SAFE(&s_lock);
    size_t count = log_ring_read_from(&s_ring, s_total, cursor, out, size);
    portEXIT_CRITICAL_SAFE(&s_lock);
    return count;
}
#endif
