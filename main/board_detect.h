#pragma once
/*
 * Hardware-independent parts of board bring-up, kept separate so they can be
 * tested on the host: I2C bus recovery and the board-profile decision.
 */
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Open-drain line access for bus recovery. "high" releases the line. */
typedef struct {
    void (*set_scl)(void *ctx, bool high);
    void (*set_sda)(void *ctx, bool high);
    bool (*get_scl)(void *ctx);
    bool (*get_sda)(void *ctx);
    void (*delay_us)(void *ctx, unsigned us);
    void *ctx;
} i2c_line_ops_t;

typedef enum {
    I2C_RECOVER_IDLE = 0,    /* bus was already free */
    I2C_RECOVER_FREED,       /* a device was holding SDA low; clocked free */
    I2C_RECOVER_SCL_STUCK,   /* clock held low: nothing software can do */
    I2C_RECOVER_SDA_STUCK,   /* data still low after 9 clocks */
} i2c_recover_result_t;

/*
 * Free a bus left mid-transfer by a reset (the device kept its power, the
 * ESP32 did not): clock SCL up to nine times until SDA is released, then
 * send STOP. Run before the I2C driver takes the pins.
 */
i2c_recover_result_t i2c_bus_recover(const i2c_line_ops_t *ops);
const char *i2c_recover_name(i2c_recover_result_t result);

/* Board profile remembered in NVS from an earlier successful boot. */
typedef enum {
    BOARD_HINT_NONE = 0,
    BOARD_HINT_7C_BOX = 1,
    BOARD_HINT_TOUCH_LCD_7 = 2,
} board_hint_t;

typedef enum {
    BOARD_DETECT_USE_BOX,     /* expander answered on GPIO47/48 */
    BOARD_DETECT_RETRY,       /* recover the bus and probe again */
    BOARD_DETECT_TRY_LCD7,    /* no expander: try the CH422G layout */
    BOARD_DETECT_BUS_FAULT,   /* a 7C-BOX whose bus is not answering */
} board_detect_t;

/*
 * Decide what to do after one probe of the 7C-BOX expander.
 * "attempt" counts from 0; attempts below "retries" always retry on failure.
 * A panel known to be a 7C-BOX never falls back to the other layout, whose
 * pins are this board's display data lines: it reports a bus fault instead.
 * An unknown panel (first boot) still tries the other layout, and the caller
 * reports the 7C-BOX bus error if that fails too.
 */
board_detect_t board_detect_next(board_hint_t saved, esp_err_t box_probe,
                                 unsigned attempt, unsigned retries);

#ifdef __cplusplus
}
#endif
