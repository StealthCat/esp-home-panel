#include "board_7c.h"
#include "board_i2c.h"
#include "settings.h"

#include <string.h>

#ifdef WOKWI_EMULATOR

i2c_master_bus_handle_t board_7c_i2c_bus(void) { return NULL; }

#include "esp_check.h"
#include "esp_log.h"
#include "wokwi_panel.h"

static const char *TAG = "board_7c";

bool board_7c_has_pwm_backlight(void) { return true; }

esp_err_t board_7c_set_backlight(uint8_t percent)
{
    ESP_LOGD(TAG, "Wokwi virtual backlight: %u%%", percent);
    return ESP_OK;
}

void board_7c_service(void) {}

const char *board_7c_problem(void) { return ""; }

esp_err_t board_7c_init(board_7c_handles_t *handles)
{
    ESP_RETURN_ON_FALSE(handles, ESP_ERR_INVALID_ARG, TAG, "handles is NULL");
    memset(handles, 0, sizeof(*handles));
    ESP_LOGI(TAG, "Initializing Wokwi 7C BOX transport");
    ESP_RETURN_ON_ERROR(wokwi_panel_init(), TAG, "Wokwi panel transport init failed");
    ESP_LOGI(TAG, "Wokwi 7C BOX ready: 800x480 virtual RGB565 display");
    return ESP_OK;
}

#else


#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "iox_monitor.h"
#include "board_detect.h"
#include "touch_guard.h"
#include "esp_rom_sys.h"
#include "nvs.h"
#include <stdarg.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "board_7c";

/* The IO expander output shadow is changed by the LVGL task (backlight) and
 * the main loop (supply-dip restore). Serialize every read-modify-write. */
static SemaphoreHandle_t s_iox_lock;
static void iox_lock(void) { if (s_iox_lock) xSemaphoreTakeRecursive(s_iox_lock, portMAX_DELAY); }
static void iox_unlock(void) { if (s_iox_lock) xSemaphoreGiveRecursive(s_iox_lock); }

#define I2C_PORT            I2C_NUM_0
#define I2C_FREQ_HZ         100000

#define BOX_I2C_SDA         GPIO_NUM_47
#define BOX_I2C_SCL         GPIO_NUM_48
#define LCD7_I2C_SDA        GPIO_NUM_8
#define LCD7_I2C_SCL        GPIO_NUM_9

/* 7C-BOX register-mapped IO extension controller. */
#define BOX_IOX_ADDR        0x24
#define BOX_IOX_REG_MODE    0x02
#define BOX_IOX_REG_OUTPUT  0x03
#define BOX_IOX_REG_INPUT   0x04
#define BOX_IOX_REG_PWM     0x05
#define BOX_LCD_RST         0
#define BOX_TOUCH_RST       1
#define BOX_BACKLIGHT       2
#define BOX_LCD_VDD_EN      5

/* ESP32-S3-Touch-LCD-7 CH422G command addresses. */
#define CH422G_WR_SET_ADDR   (0x48 >> 1) /* 0x24 */
#define CH422G_WR_IO_ADDR    (0x70 >> 1) /* 0x38 */
#define CH422G_IO_OE         0x01
#define LCD7_TOUCH_RST       1
#define LCD7_BACKLIGHT       2
#define LCD7_LCD_RST         3

#define TOUCH_INT           GPIO_NUM_4

#define LCD_PCLK_HZ         (16 * 1000 * 1000)
#define LCD_VSYNC           GPIO_NUM_3
#define LCD_HSYNC           GPIO_NUM_46
#define LCD_DE              GPIO_NUM_5
#define LCD_PCLK            GPIO_NUM_7

typedef enum {
    HW_PROFILE_UNKNOWN = 0,
    HW_PROFILE_7C_BOX,
    HW_PROFILE_TOUCH_LCD_7,
} hw_profile_t;

static hw_profile_t s_hw_profile;
static i2c_master_bus_handle_t s_i2c_bus;
i2c_master_bus_handle_t board_7c_i2c_bus(void) { return s_i2c_bus; }
static i2c_master_dev_handle_t s_box_iox;
static i2c_master_dev_handle_t s_ch422g_wr_set;
static i2c_master_dev_handle_t s_ch422g_wr_io;
static uint16_t s_box_output = 0xFFFF;
static uint8_t s_box_pwm;
static iox_monitor_t s_box_monitor;
static uint8_t s_ch422g_output = 0xFF;
static gpio_num_t s_i2c_sda = GPIO_NUM_NC;
static gpio_num_t s_i2c_scl = GPIO_NUM_NC;

static esp_err_t create_i2c_bus(gpio_num_t sda, gpio_num_t scl)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_PORT,
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (err == ESP_OK) {
        s_i2c_sda = sda;
        s_i2c_scl = scl;
    }
    return err;
}

static void destroy_i2c_bus(void)
{
    if (s_i2c_bus) {
        esp_err_t err = i2c_del_master_bus(s_i2c_bus);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Unable to delete probe I2C bus: %s", esp_err_to_name(err));
        }
    }
    s_i2c_bus = NULL;
    s_i2c_sda = GPIO_NUM_NC;
    s_i2c_scl = GPIO_NUM_NC;
}

/* Human-readable hardware fault for the web page; empty when healthy. */
static char s_problem[192];

static void set_problem(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_problem, sizeof(s_problem), fmt, args);
    va_end(args);
    ESP_LOGE(TAG, "%s", s_problem);
}

const char *board_7c_problem(void) { return s_problem; }

/* Open-drain GPIO access for i2c_bus_recover(), before the driver owns the pins. */
typedef struct { gpio_num_t sda, scl; } line_pins_t;
static void line_set_scl(void *ctx, bool high) { gpio_set_level(((line_pins_t *)ctx)->scl, high); }
static void line_set_sda(void *ctx, bool high) { gpio_set_level(((line_pins_t *)ctx)->sda, high); }
static bool line_get_scl(void *ctx) { return gpio_get_level(((line_pins_t *)ctx)->scl); }
static bool line_get_sda(void *ctx) { return gpio_get_level(((line_pins_t *)ctx)->sda); }
static void line_delay(void *ctx, unsigned us) { (void)ctx; esp_rom_delay_us(us); }

static i2c_recover_result_t recover_pins(gpio_num_t sda, gpio_num_t scl)
{
    line_pins_t pins = { sda, scl };
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << sda) | (1ULL << scl),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&cfg) != ESP_OK) return I2C_RECOVER_IDLE;
    const i2c_line_ops_t ops = {
        line_set_scl, line_set_sda, line_get_scl, line_get_sda, line_delay, &pins,
    };
    i2c_recover_result_t result = i2c_bus_recover(&ops);
    if (result != I2C_RECOVER_IDLE) {
        ESP_LOGW(TAG, "I2C bus on SDA=%d SCL=%d: %s", sda, scl, i2c_recover_name(result));
    }
    return result;
}

/* Board type from an earlier boot. Kept outside "panelcfg" so a settings
 * reset does not make the panel guess again. */
static board_hint_t load_hint(void)
{
    nvs_handle_t nvs;
    uint8_t value = BOARD_HINT_NONE;
    if (nvs_open("board", NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_u8(nvs, "profile", &value) != ESP_OK) value = BOARD_HINT_NONE;
        nvs_close(nvs);
    }
    return value <= BOARD_HINT_TOUCH_LCD_7 ? (board_hint_t)value : BOARD_HINT_NONE;
}

static void save_hint(board_hint_t saved, board_hint_t detected)
{
    if (saved == detected) return;
    nvs_handle_t nvs;
    if (nvs_open("board", NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_u8(nvs, "profile", detected) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}

static esp_err_t add_i2c_device(uint8_t address, i2c_master_dev_handle_t *handle)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = I2C_FREQ_HZ,
    };
    return i2c_master_bus_add_device(s_i2c_bus, &cfg, handle);
}

static esp_err_t box_write3(uint8_t reg, uint16_t value)
{
    uint8_t buf[3] = { reg, (uint8_t)(value & 0xFF), (uint8_t)(value >> 8) };
    return i2c_master_transmit(s_box_iox, buf, sizeof(buf), 100);
}

static esp_err_t ch422g_write(i2c_master_dev_handle_t dev, uint8_t value)
{
    return i2c_master_transmit(dev, &value, 1, 100);
}

static esp_err_t iox_set_pin_locked(uint8_t pin, bool value);

static esp_err_t iox_set_pin(uint8_t pin, bool value)
{
    iox_lock();
    esp_err_t err = iox_set_pin_locked(pin, value);
    iox_unlock();
    return err;
}

static esp_err_t iox_set_pin_locked(uint8_t pin, bool value)
{
    if (s_hw_profile == HW_PROFILE_7C_BOX) {
        if (pin > 15) {
            return ESP_ERR_INVALID_ARG;
        }

        if (value) {
            s_box_output |= (1U << pin);
        } else {
            s_box_output &= ~(1U << pin);
        }
        return box_write3(BOX_IOX_REG_OUTPUT, s_box_output);
    }

    if (s_hw_profile == HW_PROFILE_TOUCH_LCD_7) {
        if (pin > 7) {
            return ESP_ERR_INVALID_ARG;
        }

        if (value) {
            s_ch422g_output |= (1U << pin);
        } else {
            s_ch422g_output &= ~(1U << pin);
        }
        return ch422g_write(s_ch422g_wr_io, s_ch422g_output);
    }

    return ESP_ERR_INVALID_STATE;
}

static void log_i2c_devices(void)
{
    static const uint8_t addresses[] = {
        0x14, 0x20, 0x23, 0x24, 0x26, 0x38, 0x51, 0x55, 0x5D
    };
    bool found_any = false;

    ESP_LOGI(TAG, "Scanning I2C bus on SDA=%d SCL=%d", s_i2c_sda, s_i2c_scl);
    for (size_t i = 0; i < sizeof(addresses); ++i) {
        esp_err_t err = i2c_master_probe(s_i2c_bus, addresses[i], 50);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "I2C ACK at 0x%02X", addresses[i]);
            found_any = true;
        }
    }

    if (!found_any) {
        ESP_LOGW(TAG, "No known Waveshare 7-inch devices responded on this bus");
    }
}

#define BOX_PROBE_ATTEMPTS 4

/* Probe the 7C-BOX expander, clearing the bus and retrying on failure.
 * Leaves the bus created on GPIO47/48 unless it asks to try the LCD-7 layout. */
static esp_err_t probe_box(board_hint_t hint, board_detect_t *decision)
{
    for (unsigned attempt = 0;; ++attempt) {
        recover_pins(BOX_I2C_SDA, BOX_I2C_SCL);
        esp_err_t err = create_i2c_bus(BOX_I2C_SDA, BOX_I2C_SCL);
        if (err != ESP_OK) {
            *decision = BOARD_DETECT_BUS_FAULT;
            return err;
        }
        esp_err_t probe = i2c_master_probe(s_i2c_bus, BOX_IOX_ADDR, 100);
        *decision = board_detect_next(hint, probe, attempt, BOX_PROBE_ATTEMPTS);
        if (*decision != BOARD_DETECT_RETRY) return probe;
        /* ESP_ERR_NOT_FOUND is a NACK; anything else means the bus itself failed. */
        ESP_LOGW(TAG, "7C-BOX expander probe %u/%u: %s; clearing the bus and retrying",
                 attempt + 1, BOX_PROBE_ATTEMPTS, esp_err_to_name(probe));
        destroy_i2c_bus();
        vTaskDelay(pdMS_TO_TICKS(50 * (attempt + 1))); /* let a sagging rail recover */
    }
}

static esp_err_t init_box(void)
{
    s_hw_profile = HW_PROFILE_7C_BOX;
    ESP_LOGI(TAG, "Detected Waveshare ESP32-S3-Touch-LCD-7C-BOX hardware");
    ESP_RETURN_ON_ERROR(add_i2c_device(BOX_IOX_ADDR, &s_box_iox), TAG,
                        "7C-BOX IO expander add failed");
    ESP_RETURN_ON_ERROR(box_write3(BOX_IOX_REG_MODE, 0xFFFF), TAG,
                        "7C-BOX IO expander mode write failed");
    ESP_RETURN_ON_ERROR(box_write3(BOX_IOX_REG_OUTPUT, s_box_output), TAG,
                        "7C-BOX IO expander output write failed");
    return ESP_OK;
}

/* Try the ESP32-S3-Touch-LCD-7 (CH422G) layout. On failure the bus is deleted. */
static esp_err_t init_lcd7(void)
{
    recover_pins(LCD7_I2C_SDA, LCD7_I2C_SCL);
    ESP_RETURN_ON_ERROR(create_i2c_bus(LCD7_I2C_SDA, LCD7_I2C_SCL), TAG,
                        "Touch-LCD-7 I2C bus init failed");

    bool found = false;
    for (unsigned attempt = 0; attempt < 2 && !found; ++attempt) {
        if (attempt) vTaskDelay(pdMS_TO_TICKS(50));
        found = i2c_master_probe(s_i2c_bus, CH422G_WR_SET_ADDR, 100) == ESP_OK ||
                i2c_master_probe(s_i2c_bus, CH422G_WR_IO_ADDR, 100) == ESP_OK;
    }
    if (!found) {
        log_i2c_devices();
        destroy_i2c_bus();
        return ESP_ERR_NOT_FOUND;
    }

    s_hw_profile = HW_PROFILE_TOUCH_LCD_7;
    ESP_LOGI(TAG, "Detected Waveshare ESP32-S3-Touch-LCD-7 (CH422G) hardware");

    ESP_RETURN_ON_ERROR(add_i2c_device(CH422G_WR_SET_ADDR, &s_ch422g_wr_set), TAG,
                        "CH422G WR_SET device add failed");
    ESP_RETURN_ON_ERROR(add_i2c_device(CH422G_WR_IO_ADDR, &s_ch422g_wr_io), TAG,
                        "CH422G WR_IO device add failed");

    /* Enable IO0..IO7 outputs and drive the initial all-high shadow state. */
    ESP_RETURN_ON_ERROR(ch422g_write(s_ch422g_wr_set, CH422G_IO_OE), TAG,
                        "CH422G output-enable write failed");
    ESP_RETURN_ON_ERROR(ch422g_write(s_ch422g_wr_io, s_ch422g_output), TAG,
                        "CH422G output write failed");
    return ESP_OK;
}

static esp_err_t detect_and_init_i2c(void)
{
    /*
     * Newer 7C-BOX:
     *   I2C SDA/SCL = GPIO47/GPIO48
     *   RGB G5/G6   = GPIO9/GPIO8
     *   IO extension controller responds at 0x24 as a register-mapped device.
     *
     * Earlier/non-BOX ESP32-S3-Touch-LCD-7:
     *   I2C SDA/SCL = GPIO8/GPIO9
     *   RGB G5/G6   = GPIO48/GPIO47
     *   CH422G uses command addresses such as 0x24 (WR_SET) and 0x38 (WR_IO).
     *
     * Accessories share these buses. One failed probe must not be mistaken
     * for the other board, whose I2C pins are this board's display lines.
     */
    board_hint_t hint = load_hint();
    if (hint == BOARD_HINT_TOUCH_LCD_7) {
        if (init_lcd7() == ESP_OK) return ESP_OK;
        ESP_LOGW(TAG, "Saved Touch-LCD-7 profile did not answer; probing for a 7C-BOX");
    }

    board_detect_t decision;
    esp_err_t probe = probe_box(hint, &decision);
    if (decision == BOARD_DETECT_USE_BOX) {
        ESP_RETURN_ON_ERROR(init_box(), TAG, "7C-BOX IO expander init failed");
        save_hint(hint, BOARD_HINT_7C_BOX);
        return ESP_OK;
    }
    if (decision == BOARD_DETECT_BUS_FAULT) {
        if (s_i2c_bus) log_i2c_devices();
        set_problem("The 7C-BOX I2C bus did not answer (%s). Check that every sensor is powered "
                    "from 3.3 V, the C4001 switch is set to I2C, and wiring is short; then "
                    "power the panel off and on.", esp_err_to_name(probe));
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "No 7C-BOX expander on GPIO47/GPIO48 (%s); trying ESP32-S3-Touch-LCD-7 layout",
             esp_err_to_name(probe));
    log_i2c_devices();
    destroy_i2c_bus();
    if (hint != BOARD_HINT_TOUCH_LCD_7 && init_lcd7() == ESP_OK) {
        save_hint(hint, BOARD_HINT_TOUCH_LCD_7);
        return ESP_OK;
    }
    set_problem("No supported panel answered on I2C (7C-BOX expander: %s; CH422G: not found). "
                "A sensor may be holding the bus: disconnect sensors, power-cycle, then "
                "reconnect them one at a time.", esp_err_to_name(probe));
    return ESP_ERR_NOT_FOUND;
}

bool board_7c_has_pwm_backlight(void) { return s_hw_profile == HW_PROFILE_7C_BOX; }

static esp_err_t set_backlight_locked(uint8_t percent);

esp_err_t board_7c_set_backlight(uint8_t percent)
{
    iox_lock();
    esp_err_t err = set_backlight_locked(percent);
    iox_unlock();
    return err;
}

static esp_err_t set_backlight_locked(uint8_t percent)
{
    if (s_hw_profile == HW_PROFILE_UNKNOWN) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_hw_profile == HW_PROFILE_TOUCH_LCD_7) {
        /* CH422G board provides switch control, not PWM brightness control. */
        return iox_set_pin(LCD7_BACKLIGHT, percent > 0);
    }

    if (!s_box_iox) {
        return ESP_ERR_INVALID_STATE;
    }

    if (percent == 0) {
        return iox_set_pin(BOX_BACKLIGHT, false);
    }

    if (percent < 5) {
        percent = 5;
    }
    if (percent > 100) {
        percent = 100;
    }

    const uint8_t pwm = (uint8_t)((percent * 255U) / 100U);
    uint8_t buf[2] = { BOX_IOX_REG_PWM, pwm };
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_box_iox, buf, sizeof(buf), 100), TAG,
                        "Backlight PWM write failed");
    s_box_pwm = pwm;
    return iox_set_pin(BOX_BACKLIGHT, true);
}

/*
 * GT911 address selection for a controller that is already registered with
 * LVGL: hold INT low across the reset release (0x5D) without reconfiguring
 * the pin's interrupt, which esp_lcd_touch owns.
 */
static esp_err_t box_touch_rearm(void)
{
    gpio_intr_disable(TOUCH_INT);
    esp_err_t err = gpio_set_direction(TOUCH_INT, GPIO_MODE_OUTPUT);
    if (err == ESP_OK) err = gpio_set_level(TOUCH_INT, 0);
    if (err == ESP_OK) err = iox_set_pin(BOX_TOUCH_RST, false);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(10));
        err = iox_set_pin(BOX_TOUCH_RST, true);
    }
    vTaskDelay(pdMS_TO_TICKS(60));
    esp_err_t input_err = gpio_set_direction(TOUCH_INT, GPIO_MODE_INPUT);
    gpio_intr_enable(TOUCH_INT);
    return err != ESP_OK ? err : input_err;
}

/* Re-apply everything the expander forgets when it resets: pin directions,
 * output levels (LCD power/reset, touch reset, backlight enable) and PWM. */
static esp_err_t box_restore_iox(void)
{
    ESP_RETURN_ON_ERROR(box_write3(BOX_IOX_REG_MODE, 0xFFFF), TAG, "IO expander mode restore failed");
    ESP_RETURN_ON_ERROR(box_write3(BOX_IOX_REG_OUTPUT, s_box_output), TAG,
                        "IO expander output restore failed");
    if (s_box_output & (1U << BOX_BACKLIGHT)) {
        uint8_t buf[2] = { BOX_IOX_REG_PWM, s_box_pwm };
        ESP_RETURN_ON_ERROR(i2c_master_transmit(s_box_iox, buf, sizeof(buf), 100), TAG,
                            "Backlight PWM restore failed");
    }
    /* The touch reset line was released too; GT911 may have re-latched the
     * wrong I2C address with INT floating. */
    return box_touch_rearm();
}

void board_7c_service(void)
{
    if (s_hw_profile != HW_PROFILE_7C_BOX || !s_box_iox) return;
    int64_t now = esp_timer_get_time();
    if (!iox_monitor_due(&s_box_monitor, now)) return;

    iox_lock();
    uint8_t reg = BOX_IOX_REG_INPUT, raw[2] = { 0 };
    bool ok = i2c_master_transmit_receive(s_box_iox, &reg, 1, raw, sizeof(raw), 50) == ESP_OK;
    uint16_t levels = (uint16_t)raw[0] | ((uint16_t)raw[1] << 8);
    bool was_calibrated = s_box_monitor.calibrated;
    bool repair = iox_monitor_update(&s_box_monitor, now, s_box_output, ok, levels);
    if (!was_calibrated && s_box_monitor.calibrated) {
        ESP_LOGI(TAG, "IO expander readback check covers pins 0x%04X", s_box_monitor.verified);
    }
    if (!repair) {
        iox_unlock();
        return;
    }

    ESP_LOGW(TAG, "IO expander lost its output state (driving 0x%04X, reads 0x%04X), "
             "likely a supply dip on the shared 3.3 V rail; restoring display and touch",
             s_box_output, levels);
    esp_err_t err = box_restore_iox();
    iox_unlock();
    if (err != ESP_OK) ESP_LOGW(TAG, "IO expander restore incomplete: %s", esp_err_to_name(err));
}

static esp_err_t touch_reset_sequence(void)
{
    gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << TOUCH_INT,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&int_cfg), TAG, "Touch INT GPIO config failed");

    const uint8_t rst_pin = (s_hw_profile == HW_PROFILE_7C_BOX) ? BOX_TOUCH_RST : LCD7_TOUCH_RST;

    /* INT low while reset is released selects the GT911 0x5D address. */
    ESP_RETURN_ON_ERROR(iox_set_pin(rst_pin, false), TAG, "Touch reset low failed");
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_RETURN_ON_ERROR(gpio_set_level(TOUCH_INT, 0), TAG, "Touch INT low failed");
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_RETURN_ON_ERROR(iox_set_pin(rst_pin, true), TAG, "Touch reset high failed");
    vTaskDelay(pdMS_TO_TICKS(200));

    /* Return INT to input mode before the GT911 driver attaches to it. */
    ESP_RETURN_ON_ERROR(gpio_set_direction(TOUCH_INT, GPIO_MODE_INPUT), TAG,
                        "Touch INT input mode failed");

    return ESP_OK;
}

static esp_err_t touch_init(esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_ERROR(touch_reset_sequence(), TAG, "Touch reset sequence failed");

    esp_lcd_panel_io_handle_t touch_io = NULL;
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    io_cfg.scl_speed_hz = I2C_FREQ_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_i2c_bus, &io_cfg, &touch_io), TAG,
                        "GT911 panel IO init failed");

    static esp_lcd_touch_io_gt911_config_t gt911_cfg;
    gt911_cfg.dev_addr = io_cfg.dev_addr;

    const esp_lcd_touch_config_t touch_cfg = {
        .x_max = PANEL_H_RES,
        .y_max = PANEL_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = TOUCH_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
        .driver_data = &gt911_cfg,
    };

    esp_err_t err = esp_lcd_touch_new_i2c_gt911(touch_io, &touch_cfg, out_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GT911 init failed: %s", esp_err_to_name(err));
        esp_lcd_panel_io_del(touch_io); /* retried by the caller */
        *out_touch = NULL;
        return err;
    }
    /* The bus is shared with optional sensors; a transient I2C error during a
     * touch read must not abort the firmware from inside esp_lvgl_port. */
    touch_guard_install(*out_touch);
    return ESP_OK;
}

static esp_err_t lcd_control_init(void)
{
    if (s_hw_profile == HW_PROFILE_TOUCH_LCD_7) {
        ESP_RETURN_ON_ERROR(iox_set_pin(LCD7_LCD_RST, false), TAG, "LCD reset low failed");
        vTaskDelay(pdMS_TO_TICKS(10));
        ESP_RETURN_ON_ERROR(iox_set_pin(LCD7_LCD_RST, true), TAG, "LCD reset high failed");
        vTaskDelay(pdMS_TO_TICKS(100));
        return ESP_OK;
    }

    if (s_hw_profile == HW_PROFILE_7C_BOX) {
        ESP_RETURN_ON_ERROR(iox_set_pin(BOX_LCD_VDD_EN, true), TAG, "LCD VDD enable failed");
        ESP_RETURN_ON_ERROR(iox_set_pin(BOX_LCD_RST, false), TAG, "LCD reset low failed");
        vTaskDelay(pdMS_TO_TICKS(10));
        ESP_RETURN_ON_ERROR(iox_set_pin(BOX_LCD_RST, true), TAG, "LCD reset high failed");
        vTaskDelay(pdMS_TO_TICKS(100));
        return ESP_OK;
    }

    return ESP_ERR_INVALID_STATE;
}

static esp_err_t lcd_init(esp_lcd_panel_handle_t *out_panel)
{
    ESP_RETURN_ON_ERROR(lcd_control_init(), TAG, "LCD control initialization failed");

    const gpio_num_t data8 =
        (s_hw_profile == HW_PROFILE_7C_BOX) ? GPIO_NUM_9 : GPIO_NUM_48;
    const gpio_num_t data9 =
        (s_hw_profile == HW_PROFILE_7C_BOX) ? GPIO_NUM_8 : GPIO_NUM_47;

    const esp_lcd_rgb_panel_config_t panel_cfg = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = LCD_PCLK_HZ,
            .h_res = PANEL_H_RES,
            .v_res = PANEL_V_RES,
            .hsync_pulse_width = 4,
            .hsync_back_porch = 8,
            .hsync_front_porch = 8,
            .vsync_pulse_width = 4,
            .vsync_back_porch = 8,
            .vsync_front_porch = 8,
            .flags.pclk_active_neg = true,
        },
        .data_width = 16,
        .bits_per_pixel = 16,
        .num_fbs = 2,
        .bounce_buffer_size_px = PANEL_H_RES * 10,
        .sram_trans_align = 4,
        .dma_burst_size = 64,

        .hsync_gpio_num = LCD_HSYNC,
        .vsync_gpio_num = LCD_VSYNC,
        .de_gpio_num = LCD_DE,
        .pclk_gpio_num = LCD_PCLK,
        .disp_gpio_num = GPIO_NUM_NC,

        .data_gpio_nums = {
            GPIO_NUM_14, /* B3 */
            GPIO_NUM_38, /* B4 */
            GPIO_NUM_18, /* B5 */
            GPIO_NUM_17, /* B6 */
            GPIO_NUM_10, /* B7 */
            GPIO_NUM_39, /* G2 */
            GPIO_NUM_0,  /* G3 */
            GPIO_NUM_45, /* G4 */
            data8,       /* G5 */
            data9,       /* G6 */
            GPIO_NUM_21, /* G7 */
            GPIO_NUM_1,  /* R3 */
            GPIO_NUM_2,  /* R4 */
            GPIO_NUM_42, /* R5 */
            GPIO_NUM_41, /* R6 */
            GPIO_NUM_40, /* R7 */
        },
        .flags.fb_in_psram = true,
    };

    ESP_RETURN_ON_ERROR(esp_lcd_new_rgb_panel(&panel_cfg, out_panel), TAG,
                        "RGB panel creation failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(*out_panel), TAG, "RGB panel init failed");
    return ESP_OK;
}

esp_err_t board_7c_init(board_7c_handles_t *handles)
{
    ESP_RETURN_ON_FALSE(handles, ESP_ERR_INVALID_ARG, TAG, "handles is NULL");
    memset(handles, 0, sizeof(*handles));

    ESP_LOGI(TAG, "Initializing Waveshare 7-inch panel hardware");
    if (!s_iox_lock) s_iox_lock = xSemaphoreCreateRecursiveMutex();
    ESP_RETURN_ON_FALSE(s_iox_lock, ESP_ERR_NO_MEM, TAG, "IO expander lock allocation failed");

    s_problem[0] = '\0';
    ESP_RETURN_ON_ERROR(detect_and_init_i2c(), TAG, "Hardware profile / I2C init failed");
    ESP_RETURN_ON_ERROR(board_7c_set_backlight(0), TAG, "Backlight off failed");

    /* A sensor on the shared bus can disturb the first transfers. Retry, and
     * if touch still fails keep going: a display without touch, plus the web
     * page for diagnosis and updates, beats a reboot loop. */
    esp_err_t touch_err = ESP_FAIL;
    for (unsigned attempt = 0; attempt < 3 && touch_err != ESP_OK; ++attempt) {
        if (attempt) {
            i2c_master_bus_reset(s_i2c_bus);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        touch_err = touch_init(&handles->touch);
    }
    if (touch_err != ESP_OK) {
        handles->touch = NULL;
        set_problem("The touch controller did not answer on I2C (%s); touch is disabled until "
                    "restart. Check sensor wiring and power on the shared I2C bus.",
                    esp_err_to_name(touch_err));
    }

    if (lcd_init(&handles->panel) != ESP_OK) {
        set_problem("The LCD panel failed to initialize; see the serial log.");
        return ESP_FAIL;
    }

    /* Start dim and let the display policy ramp up: keeps the boot current
     * peak (backlight + Wi-Fi + accessories on one 3.3 V rail) lower. */
    uint8_t target = settings_get()->backlight_percent;
    ESP_RETURN_ON_ERROR(board_7c_set_backlight(target < BOARD_BOOT_BACKLIGHT_MAX ? target :
                                               BOARD_BOOT_BACKLIGHT_MAX),
                        TAG, "Backlight on failed");

    ESP_LOGI(TAG, "Waveshare panel ready: 800x480 RGB565 + GT911 (%s)",
             s_hw_profile == HW_PROFILE_7C_BOX ? "7C-BOX" : "ESP32-S3-Touch-LCD-7");
    return ESP_OK;
}

#endif

