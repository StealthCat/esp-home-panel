#pragma once
#include <stdbool.h>
#include "esp_http_server.h"

#define UPDATE_URL_CAP 512

/* What the last automatic check found at the configured HTTPS URL. */
typedef enum {
    REMOTE_NOT_CHECKED = 0, /* no check since boot */
    REMOTE_DISABLED,        /* no update URL saved */
    REMOTE_CURRENT,         /* server has the installed version */
    REMOTE_OLDER,           /* server has a lower version: ignored */
    REMOTE_INSTALLING,      /* newer version being written */
    REMOTE_ROLLED_BACK,     /* newer build previously failed startup checks */
    REMOTE_INCOMPATIBLE,    /* not an image for this project/chip */
    REMOTE_ERROR,           /* HTTPS, HTTP or install failure */
} auto_update_remote_state_t;

typedef struct {
    auto_update_remote_state_t state;
    unsigned revision;       /* source/check request handled by this result */
    bool has_image;         /* version/project/build below are valid */
    char version[32];
    char project[32];
    unsigned char build[32]; /* app ELF SHA-256 */
    long long size;          /* Content-Length, or -1 */
    int http_status;         /* 0 when no HTTP response was received */
    long long checked_us;    /* esp_timer time of the last check; 0 = never */
    char detail[64];
} auto_update_remote_t;

void auto_update_remote(auto_update_remote_t *out);
const char *auto_update_remote_state_name(auto_update_remote_state_t state);
esp_err_t auto_update_check_now(httpd_req_t *req);
bool auto_update_has_ca(void);
esp_err_t auto_update_save_ca(httpd_req_t *req);
void auto_update_start(void);
void auto_update_read_url(char url[UPDATE_URL_CAP]);
esp_err_t auto_update_save(httpd_req_t *req);
bool ota_update_acquire(void);
void ota_update_release(void);
bool ota_image_compatible(const unsigned char *header);
