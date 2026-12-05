#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"

/*
 * Recent console output, kept in RAM so it can be read from the web page
 * without a serial cable. The buffer is not cleared by a restart (only by a
 * power cycle), so the lines leading up to a crash or watchdog reset remain.
 * It lives in external RAM: internal RAM is scarce on this board.
 */
#ifdef CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY
#define LOG_RING_SIZE 65536
#else
#define LOG_RING_SIZE 8192 /* internal RAM fallback */
#endif

typedef struct {
    uint32_t magic;
    uint32_t head;   /* next write position */
    uint32_t length; /* valid bytes, at most LOG_RING_SIZE */
    uint32_t check;  /* detects indices left over from other firmware or a power cycle */
    bool escape;     /* inside a terminal colour sequence */
    char data[LOG_RING_SIZE];
} log_ring_t;

/* Ring primitives: no locking, no platform calls (host tested). */
void log_ring_open(log_ring_t *ring);
void log_ring_write(log_ring_t *ring, const char *text, size_t size);
size_t log_ring_read(const log_ring_t *ring, char *out, size_t size);
/* Bytes that follow stream position *cursor, given that `total` bytes have
 * been written so far. Advances the cursor; skips what was overwritten. */
size_t log_ring_read_from(const log_ring_t *ring, uint64_t total, uint64_t *cursor,
                          char *out, size_t size);

/* Start capturing ESP_LOG output. Call once, first thing in app_main. */
void log_buffer_start(const char *restart_reason);
/* Copy the log, oldest first; returns the number of bytes written to out. */
size_t log_buffer_copy(char *out, size_t size);
/* Follow the log: start with *cursor = 0 to receive the stored history, then
 * call again for whatever was logged since. */
size_t log_buffer_follow(uint64_t *cursor, char *out, size_t size);
