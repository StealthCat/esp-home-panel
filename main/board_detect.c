#include "board_detect.h"

#define HALF_PERIOD_US 5 /* 100 kHz */

static void settle(const i2c_line_ops_t *ops) { ops->delay_us(ops->ctx, HALF_PERIOD_US); }

i2c_recover_result_t i2c_bus_recover(const i2c_line_ops_t *ops)
{
    ops->set_sda(ops->ctx, true);
    ops->set_scl(ops->ctx, true);
    settle(ops);
    if (!ops->get_scl(ops->ctx)) return I2C_RECOVER_SCL_STUCK;

    bool was_held = !ops->get_sda(ops->ctx);
    /* A device that is mid-read shifts out its byte on our clocks and
     * releases SDA at the (missing) ACK; nine clocks cover a whole byte. */
    for (unsigned i = 0; i < 9 && !ops->get_sda(ops->ctx); ++i) {
        ops->set_scl(ops->ctx, false);
        settle(ops);
        ops->set_scl(ops->ctx, true);
        settle(ops);
    }
    if (!ops->get_sda(ops->ctx)) return I2C_RECOVER_SDA_STUCK;

    /* STOP: SDA rises while SCL is high. Harmless on an idle bus and it
     * resets any device that saw a partial START. */
    ops->set_scl(ops->ctx, false);
    settle(ops);
    ops->set_sda(ops->ctx, false);
    settle(ops);
    ops->set_scl(ops->ctx, true);
    settle(ops);
    ops->set_sda(ops->ctx, true);
    settle(ops);
    return was_held ? I2C_RECOVER_FREED : I2C_RECOVER_IDLE;
}

const char *i2c_recover_name(i2c_recover_result_t result)
{
    switch (result) {
    case I2C_RECOVER_IDLE: return "idle";
    case I2C_RECOVER_FREED: return "freed a device holding SDA low";
    case I2C_RECOVER_SCL_STUCK: return "SCL held low";
    case I2C_RECOVER_SDA_STUCK: return "SDA held low";
    default: return "unknown";
    }
}

board_detect_t board_detect_next(board_hint_t saved, esp_err_t box_probe,
                                 unsigned attempt, unsigned retries)
{
    if (box_probe == ESP_OK) return BOARD_DETECT_USE_BOX;
    /* The expander may still be powering up after a supply dip, or a device
     * may have been holding the bus: recover and try again first. */
    if (attempt + 1 < retries) return BOARD_DETECT_RETRY;
    if (saved == BOARD_HINT_7C_BOX) return BOARD_DETECT_BUS_FAULT;
    return BOARD_DETECT_TRY_LCD7;
}
