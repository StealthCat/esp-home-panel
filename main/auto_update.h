#pragma once
#include <stdbool.h>
#include "esp_http_server.h"

#define UPDATE_URL_CAP 512
bool auto_update_has_ca(void);
esp_err_t auto_update_save_ca(httpd_req_t *req);
void auto_update_start(void);
void auto_update_read_url(char url[UPDATE_URL_CAP]);
esp_err_t auto_update_save(httpd_req_t *req);
bool ota_update_acquire(void);
void ota_update_release(void);
bool ota_image_compatible(const unsigned char *header);
