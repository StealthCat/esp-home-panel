#!/usr/bin/env python3
"""Exercise production sensor polling against a fake clock and I2C device."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STUB = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <assert.h>
#include <math.h>
typedef int esp_err_t;
#define ESP_OK 0
#define I2C_ADDR_BIT_LEN_7 0
typedef void *i2c_master_bus_handle_t;
typedef void *i2c_master_dev_handle_t;
typedef void *esp_lcd_panel_handle_t;
typedef void *esp_lcd_touch_handle_t;
typedef struct {int dev_addr_length; int device_address; int scl_speed_hz;} i2c_device_config_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
static int64_t now;
static bool failed, no_bus;
static int writes, reads, adds;
static uint16_t raw;
static int64_t esp_timer_get_time(void) {return now;}
#include <string.h>
static int warnings, infos;
static const char *esp_err_to_name(int e) {return e?"ESP_ERR_INVALID_STATE":"ESP_OK";}
static void count_log(int *counter,const char *tag,const char *format,...) {(void)tag;(void)format;(*counter)++;}
#define ESP_LOGW(tag,...) count_log(&warnings,tag,__VA_ARGS__)
#define ESP_LOGI(tag,...) count_log(&infos,tag,__VA_ARGS__)
static int i2c_master_bus_add_device(void *b,const i2c_device_config_t *c,void **d) {
 assert(b && c->device_address==0x10 && c->scl_speed_hz==100000);*d=(void*)2;adds++;return 0;
}
static int i2c_master_transmit(void *d,const uint8_t *v,size_t n,int timeout) {
 assert(d && n==3 && timeout==20);writes++;
 assert((v[0]==3 && v[1]==0 && v[2]==0) || (v[0]==0 && v[1]==0 && v[2]==0x10));
 return failed ? -1:0;
}
static int i2c_master_transmit_receive(void *d,const uint8_t *v,size_t n,uint8_t *r,size_t m,int timeout) {
 assert(d && n==1 && *v==4 && m==2 && timeout==20);reads++;
 r[0]=raw&255;r[1]=raw>>8;return failed?-1:0;
}
'''
TEST = r'''
#include "sensors.c"
void c4001_poll(void) {}
static panel_settings_t cfg = {.sensor_interval_seconds=1};
const panel_settings_t *settings_get(void) {return &cfg;}
i2c_master_bus_handle_t board_7c_i2c_bus(void) {return no_bus?NULL:(void*)1;}
int main(void) {
 sensors_poll();assert(adds==0); /* disabled by default */
 cfg.ambient_light_enabled=1;no_bus=true;sensors_poll();assert(adds==0);
 no_bus=false;now=1000000;failed=true;sensors_poll();assert(!sensors_ambient_light().available);
 assert(warnings==1 && strstr(sensors_ambient_light_status(),"No I2C response"));

 now=2000000;sensors_poll();assert(warnings==1); /* an unchanged fault is logged once */
 failed=false;now=3000000;sensors_poll();assert(reads==0);
 now+=200000;sensors_poll();assert(reads==0); /* integration not complete */
 now+=50000;raw=100;sensors_poll();assert(reads==1);
 assert(sensors_ambient_light().available && fabsf(sensors_ambient_light().lux-53.76f)<0.01f);
 assert(!strcmp(sensors_ambient_light_status(),"Sensor connected"));
 now+=1000000;raw=0;sensors_poll();assert(sensors_ambient_light().available && sensors_ambient_light().lux==0);
 now+=1000000;failed=true;sensors_poll();assert(!sensors_ambient_light().available);
 now+=1000000;failed=false;sensors_poll(); /* reconnect reconfigures */
 now+=250000;raw=65535;sensors_poll();assert(!sensors_ambient_light().available);
 assert(strstr(sensors_ambient_light_status(),"saturated"));
 now+=1000000;raw=3000;sensors_poll();assert(sensors_ambient_light().available);
 assert(sensors_ambient_light().lux>raw*0.5376f); /* high-light correction */
 /* Fast mode (a light on Auto): sample every 2 s whatever the setting, and
    start at once, not after the rest of a long interval. */
 { cfg.sensor_interval_seconds=10;int before;
   now+=1000000;sensors_poll();before=reads;            /* next due in 10 s */
   assert(sensors_ambient_light_interval_seconds()==10);
   now+=3000000;sensors_poll();assert(reads==before);
   sensors_ambient_light_fast(true);assert(sensors_ambient_light_interval_seconds()==2);
   sensors_poll();assert(reads==before);                /* pulled in to 2 s from now */
   now+=2000000;sensors_poll();assert(reads==before+1);
   now+=1900000;sensors_poll();assert(reads==before+1);
   now+=100000;sensors_poll();assert(reads==before+2);
   cfg.sensor_interval_seconds=1;assert(sensors_ambient_light_interval_seconds()==1); /* never slower than set */
   cfg.sensor_interval_seconds=10;sensors_ambient_light_fast(false);
   assert(sensors_ambient_light_interval_seconds()==10);
   now+=2000000;sensors_poll();assert(reads==before+3); /* the read already scheduled */
   now+=9900000;sensors_poll();assert(reads==before+3); /* then back to the setting */
   now+=100000;sensors_poll();assert(reads==before+4);
   cfg.sensor_interval_seconds=1; }
 assert(adds==1); /* reuse handle, do not leak on reconnect */
 return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    d = Path(directory)
    (d/'stub.h').write_text(STUB)
    for header in ['esp_err.h','esp_timer.h','esp_lcd_panel_ops.h','esp_lcd_touch.h','driver/i2c_master.h','freertos/FreeRTOS.h','esp_log.h']:
        file=d/header
        file.parent.mkdir(parents=True,exist_ok=True)
        file.write_text('#include "stub.h"\n')
    (d/'test.c').write_text(TEST)
    subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-I'+str(d),'-I'+str(ROOT/'main'),str(d/'test.c'),'-lm','-o',str(d/'test')],check=True)
    subprocess.run([str(d/'test')],check=True)
print('Sensor startup, timing, conversion, disconnect, recovery and saturation checks passed')
