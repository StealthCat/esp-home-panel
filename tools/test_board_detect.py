#!/usr/bin/env python3
"""Exercise I2C bus recovery and the board-profile decision with simulated lines."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "board_detect.h"

/* A simulated bus: the ESP32 side drives open-drain lines; a device may hold
 * SDA low until it has seen a number of SCL rising edges, or hold a line forever. */
typedef struct {
    bool scl_out, sda_out;      /* our side: true = released */
    int sda_held_for_clocks;    /* device releases SDA after this many rising edges */
    bool scl_stuck, sda_stuck;
    int rising_edges, stops;
    bool last_scl, last_sda;
} bus_t;

static bool scl_level(bus_t *b) { return b->scl_out && !b->scl_stuck; }
static bool sda_level(bus_t *b) { return b->sda_out && !b->sda_stuck && b->sda_held_for_clocks <= 0; }
static void observe(bus_t *b)
{
    bool scl = scl_level(b), sda = sda_level(b);
    if (scl && !b->last_scl) { b->rising_edges++; if (b->sda_held_for_clocks > 0) b->sda_held_for_clocks--; }
    if (scl && b->last_scl && sda && !b->last_sda) b->stops++; /* SDA rises while SCL high */
    b->last_scl = scl_level(b); b->last_sda = sda_level(b);
}
static void set_scl(void *c, bool h) { bus_t *b = c; b->scl_out = h; observe(b); }
static void set_sda(void *c, bool h) { bus_t *b = c; b->sda_out = h; observe(b); }
static bool get_scl(void *c) { return scl_level(c); }
static bool get_sda(void *c) { return sda_level(c); }
static void delay(void *c, unsigned us) { (void)c; assert(us > 0); }

static i2c_recover_result_t run(bus_t *b)
{
    b->scl_out = b->sda_out = true; b->last_scl = scl_level(b); b->last_sda = sda_level(b);
    i2c_line_ops_t ops = {set_scl, set_sda, get_scl, get_sda, delay, b};
    return i2c_bus_recover(&ops);
}

int main(void)
{
    /* Idle bus: no clocking needed, still ends with a STOP. */
    bus_t idle = {0};
    assert(run(&idle) == I2C_RECOVER_IDLE && idle.stops == 1 && idle.rising_edges == 1);

    /* A sensor reset mid-read holds SDA for a few bits: clock it free. */
    for (int held = 1; held <= 9; ++held) {
        bus_t b = {.sda_held_for_clocks = held};
        assert(run(&b) == I2C_RECOVER_FREED);
        assert(b.sda_held_for_clocks == 0 && b.stops == 1);
        assert(b.rising_edges <= held + 1 + 1); /* stops clocking as soon as SDA is free */
    }

    /* Beyond nine clocks, or a dead line, recovery reports what is stuck. */
    bus_t forever = {.sda_held_for_clocks = 100};
    assert(run(&forever) == I2C_RECOVER_SDA_STUCK);
    bus_t sda = {.sda_stuck = true};
    assert(run(&sda) == I2C_RECOVER_SDA_STUCK);
    bus_t scl = {.scl_stuck = true};
    assert(run(&scl) == I2C_RECOVER_SCL_STUCK && scl.rising_edges == 0);
    assert(!strcmp(i2c_recover_name(I2C_RECOVER_SCL_STUCK), "SCL held low"));

    /* Board decision. */
    const unsigned R = 4;
    assert(board_detect_next(BOARD_HINT_NONE, ESP_OK, 0, R) == BOARD_DETECT_USE_BOX);
    assert(board_detect_next(BOARD_HINT_7C_BOX, ESP_OK, 3, R) == BOARD_DETECT_USE_BOX);
    /* Any failure is retried before deciding (supply dip, held bus). */
    for (unsigned a = 0; a + 1 < R; ++a) {
        assert(board_detect_next(BOARD_HINT_7C_BOX, ESP_ERR_NOT_FOUND, a, R) == BOARD_DETECT_RETRY);
        assert(board_detect_next(BOARD_HINT_NONE, ESP_ERR_TIMEOUT, a, R) == BOARD_DETECT_RETRY);
    }
    /* A known 7C-BOX never switches layouts: its LCD-7 I2C pins are display lines. */
    assert(board_detect_next(BOARD_HINT_7C_BOX, ESP_ERR_NOT_FOUND, R - 1, R) == BOARD_DETECT_BUS_FAULT);
    assert(board_detect_next(BOARD_HINT_7C_BOX, ESP_ERR_TIMEOUT, R - 1, R) == BOARD_DETECT_BUS_FAULT);
    /* An unknown or LCD-7 panel may try the other layout after the retries. */
    assert(board_detect_next(BOARD_HINT_NONE, ESP_ERR_NOT_FOUND, R - 1, R) == BOARD_DETECT_TRY_LCD7);
    assert(board_detect_next(BOARD_HINT_TOUCH_LCD_7, ESP_ERR_NOT_FOUND, R - 1, R) == BOARD_DETECT_TRY_LCD7);
    puts("I2C bus recovery (held SDA, stuck lines, STOP) and board-profile decision checks passed");
}
'''

with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    (tmp / 'esp_err.h').write_text(
        'typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_NOT_FOUND 0x105\n#define ESP_ERR_TIMEOUT 0x107\n')
    (tmp / 'test.c').write_text(TEST)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-I' + str(tmp), '-I' + str(ROOT / 'main'), str(tmp / 'test.c'),
                    str(ROOT / 'main/board_detect.c'), '-o', str(tmp / 'test')], check=True)
    subprocess.run([str(tmp / 'test')], check=True)
