#include "c4001.h"
#include "board_i2c.h"
#include "settings.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include <string.h>

/* SEN0610 register protocol: DFRobot/DFRobot_C4001, src/DFRobot_C4001.*.
 * Presence mode only. All multi-byte parameters are little-endian.
 * Commands settle across loop iterations; no blocking conversion delays.
 * As in that driver's I2C path, settings are written and saved while the
 * radar runs; it is only started if it reports that it is not running.
 */
#define REG_STATUS 0x00
#define REG_CONTROL 0x01
#define REG_COMMAND 0x02
#define REG_RESULT 0x10
#define REG_CONFIG 0x20
#define CMD_START 0x55
#define CMD_SAVE 0x5c
#define CMD_CHANGE_MODE 0x3b

typedef enum { CHECK_MODE, VERIFY_CONFIG, STARTED, RUNNING } stage_t;
static stage_t s_stage;
static i2c_master_dev_handle_t s_device;
static int64_t s_due_us = 2000000; /* let the radar boot before configuration */
static presence_reading_t s_reading;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static presence_diagnostic_t s_diagnostic = {.reason = "Waiting for first radar poll"};
static const char *TAG = "c4001";
static const char *s_logged_reason; /* reasons are static strings */
static esp_err_t s_error;      /* last failed I2C transfer in this poll */
static unsigned s_busy_retries;
/* After a save or start command the radar may not answer for a while (a real
 * module stayed silent for 200-400 ms). Ask again for up to 3 s before
 * starting over. */
#define BUSY_RETRIES 14

presence_diagnostic_t c4001_diagnostic(void)
{
    portENTER_CRITICAL(&s_lock);
    presence_diagnostic_t result = s_diagnostic;
    portEXIT_CRITICAL(&s_lock);
    return result;
}

/* Mirror the web diagnostic on the serial console, once per change, so a
 * radar that stays unavailable explains itself without the web UI. */
static void log_diagnostic(const char *reason, bool fault, bool status_valid, uint8_t status)
{
    if (reason == s_logged_reason) return;
    s_logged_reason = reason;
    const panel_settings_t *cfg = settings_get();
    unsigned address = cfg ? cfg->presence_address : 0;
    if (fault && status_valid) {
        ESP_LOGW(TAG, "Radar 0x%02X: %s (status 0x%02X, I2C %s)", address, reason, status,
                 esp_err_to_name(s_error));
    } else if (fault) {
        ESP_LOGW(TAG, "Radar 0x%02X: %s (I2C %s)", address, reason, esp_err_to_name(s_error));
    } else {
        ESP_LOGI(TAG, "Radar 0x%02X: %s", address, reason);
    }
}

static void store_diagnostic(const char *reason, bool fault, bool responding, bool alternate,
                             bool status_valid, uint8_t status)
{
    log_diagnostic(reason, fault, status_valid, status);
    portENTER_CRITICAL(&s_lock);
    s_diagnostic = (presence_diagnostic_t){
        .responding = responding, .alternate_address = alternate,
        .status_valid = status_valid, .raw_status = status, .reason = reason
    };
    portEXIT_CRITICAL(&s_lock);
}

presence_reading_t c4001_reading(void)
{
    portENTER_CRITICAL(&s_lock);
    presence_reading_t reading = s_reading;
    portEXIT_CRITICAL(&s_lock);
    return reading;
}

static void store_reading(bool available, bool occupied, int64_t now)
{
    portENTER_CRITICAL(&s_lock);
    s_reading = (presence_reading_t){available, occupied, now};
    portEXIT_CRITICAL(&s_lock);
}

static esp_err_t read_register(uint8_t reg, uint8_t *data, size_t size)
{
    esp_err_t err = i2c_master_transmit_receive(s_device, &reg, 1, data, size, 20);
    if (err != ESP_OK) s_error = err;
    return err;
}

static esp_err_t command(uint8_t reg, uint8_t value)
{
    uint8_t bytes[] = {reg, value};
    esp_err_t err = i2c_master_transmit(s_device, bytes, sizeof(bytes), 20);
    if (err != ESP_OK) s_error = err;
    return err;
}

/* True while it is still worth waiting for a radar that is busy with a command. */
static bool still_busy(int64_t now)
{
    if (s_busy_retries >= BUSY_RETRIES) return false;
    ++s_busy_retries;
    s_due_us = now + 200000;
    return true;
}

static void log_config(const char *label, const uint8_t data[11])
{
    ESP_LOGW(TAG, "Radar config %s: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X", label,
             data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7], data[8],
             data[9], data[10]);
}

static void desired_config(const panel_settings_t *cfg, uint8_t data[11])
{
    uint16_t max_cm = (uint16_t)cfg->presence_max_m * 100;
    uint16_t hold = (uint16_t)cfg->presence_hold_seconds * 2; /* 0.5 s units */
    const uint8_t bytes[11] = {
        cfg->presence_trigger_sensitivity, cfg->presence_keep_sensitivity,
        0, /* immediate trigger; vacancy delay is handled by the radar */
        (uint8_t)hold, (uint8_t)(hold >> 8),
        30, 0, /* 0.3 m minimum */
        (uint8_t)max_cm, (uint8_t)(max_cm >> 8),
        (uint8_t)max_cm, (uint8_t)(max_cm >> 8), /* same trigger range */
    };
    memcpy(data, bytes, sizeof(bytes));
}

void c4001_poll(void)
{
    const panel_settings_t *cfg = settings_get();
    if (!cfg || !cfg->presence_enabled) return;
    int64_t now = esp_timer_get_time();
    if (now < s_due_us) return;
    s_due_us = now + 500000;
    s_error = ESP_OK;
    i2c_master_bus_handle_t bus = board_7c_i2c_bus();
    if (!bus) {
        store_diagnostic("I2C bus unavailable", true, false, false, false, 0);
        return;
    }
    const char *reason = "Radar I2C communication error";
    bool responding = true, alternate = false, status_valid = false;
    uint8_t status = 0;
    if (!s_device) {
        /* Probe before creating the device: detect wiring and address mismatches.
         * Only probe while initializing, never in the HTTP server task. */
        s_error = i2c_master_probe(bus, cfg->presence_address, 20);
        if (s_error != ESP_OK) {
            uint8_t other = cfg->presence_address == 0x2A ? 0x2B : 0x2A;
            alternate = i2c_master_probe(bus, other, 20) == ESP_OK;
            responding = alternate;
            reason = alternate ? "Radar responds at the other I2C address" :
                "No I2C response: check wiring and I2C mode switch";
            goto failed;
        }
        store_diagnostic("Radar detected; initializing", false, true, false, false, 0);
        i2c_device_config_t device = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = cfg->presence_address,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &device, &s_device) != ESP_OK) {
            reason = "Unable to register radar on I2C bus";
            goto failed;
        }
    }

    uint8_t result, actual[11], desired[11];
    desired_config(cfg, desired);
    switch (s_stage) {
    case CHECK_MODE:
        if (read_register(REG_STATUS, &status, 1) != ESP_OK) {
            reason = "Cannot read radar status register";
            responding = false;
            goto failed;
        }
        status_valid = true;
        if (!(status & 0x80)) {
            reason = "Radar is responding but not initialized";
            goto failed;
        }
        if (status & 0x02) {
            /* This command toggles modes. Always read status before issuing it. */
            if (command(REG_COMMAND, CMD_CHANGE_MODE) != ESP_OK) {
                reason = "Radar mode change command failed";
                goto failed;
            }
            store_diagnostic("Switching radar to presence mode", false, true, false, true, status);
            s_due_us = now + 1500000;
            return;
        }
        /* Like DFRobot's I2C driver, configure the radar while it runs. It is
         * not stopped first: real modules keep reporting "running" after a
         * stop command, and do not answer at all for a while after one. */
        if (read_register(REG_CONFIG, actual, sizeof(actual)) != ESP_OK) {
            reason = "Cannot read radar configuration";
            goto failed;
        }
        if (memcmp(actual, desired, sizeof(actual)) != 0) {
            uint8_t bytes[12] = {REG_CONFIG};
            memcpy(bytes + 1, desired, sizeof(desired));
            if (i2c_master_transmit(s_device, bytes, sizeof(bytes), 20) != ESP_OK) {
                reason = "Cannot write radar configuration";
                goto failed;
            }
            if (command(REG_COMMAND, CMD_SAVE) != ESP_OK) {
                reason = "Cannot save radar configuration";
                goto failed;
            }
            store_diagnostic("Radar detected; configuring", false, true, false, true, status);
            s_stage = VERIFY_CONFIG;
            s_busy_retries = 0;
            s_due_us = now + 500000;
            return;
        }
        /* fall through - already configured */
    case VERIFY_CONFIG:
        if (s_stage == VERIFY_CONFIG) {
            /* The radar may not answer while it stores its settings. */
            if (read_register(REG_CONFIG, actual, sizeof(actual)) != ESP_OK ||
                read_register(REG_STATUS, &status, 1) != ESP_OK) {
                if (still_busy(now)) return;
                reason = "Cannot verify radar configuration";
                goto failed;
            }
            status_valid = true;
            if (memcmp(actual, desired, sizeof(actual)) != 0) {
                log_config("wanted", desired);
                log_config("radar has", actual);
                reason = "Radar configuration readback differs";
                goto failed;
            }
        }
        s_busy_retries = 0;
        if ((status & 0x83) == 0x81) {
            s_stage = RUNNING;
            s_due_us = now; /* read the first result on the next loop */
            return;
        }
        if (command(REG_CONTROL, CMD_START) != ESP_OK) {
            reason = "Radar start command failed";
            goto failed;
        }
        store_diagnostic("Radar configured; starting", false, true, false, true, status);
        s_stage = STARTED;
        s_due_us = now + 200000;
        return;
    case STARTED:
    case RUNNING:
        if (read_register(REG_STATUS, &status, 1) != ESP_OK) {
            if (s_stage == STARTED && still_busy(now)) return;
            reason = "Cannot read radar running status";
            responding = false;
            goto failed;
        }
        status_valid = true;
        if ((status & 0x83) != 0x81) {
            /* Starting can take longer than the first answer. */
            if (s_stage == STARTED && still_busy(now)) return;
            reason = "Radar not running in presence mode";
            goto failed;
        }
        if (read_register(REG_RESULT, &result, 1) != ESP_OK) {
            reason = "Cannot read occupancy result";
            goto failed;
        }
        store_diagnostic("Radar connected", false, true, false, true, status);
        store_reading(true, (result & 1) != 0, now);
        s_stage = RUNNING;
        s_busy_retries = 0;
        return;
    }
failed:
    /* A missing/stopped/rebooting radar is unavailable, never a vacant room. */
    store_diagnostic(reason, true, responding, alternate, status_valid, status);
    store_reading(false, false, now);
    s_stage = CHECK_MODE;
    s_busy_retries = 0;
    s_due_us = now + 5000000;
}
