#include "auto_update.h"
#include "version_compare.h"
#include "web_security.h"
#include "network.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "auto_ota";
static atomic_uint source_revision;
#define CHECK_INTERVAL_US (2LL * 60 * 60 * 1000000)
#define HEADER_BYTES (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

void auto_update_read_url(char url[UPDATE_URL_CAP])
{
    nvs_handle_t nvs;
    url[0] = 0;
    if (nvs_open("panelcfg", NVS_READONLY, &nvs) != ESP_OK) return;
    size_t size = UPDATE_URL_CAP;
    if (nvs_get_str(nvs, "ota_url", url, &size) != ESP_OK) url[0] = 0;
    nvs_close(nvs);
}

static bool valid_url(const char *url)
{
    if (!*url) return true;
    if (strncmp(url, "https://", 8) != 0) return false;
    const char *host = url + 8;
    if (!*host || *host == '/' || *host == '?' || *host == ':') return false;
    for (const char *p = host; *p; ++p)
        if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127 ||
            *p == '@' || *p == '#' || *p == '\\') return false;
    return true;
}

static esp_err_t save_error(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_sendstr(req, message);
    return ESP_FAIL; /* Close the session, including any unread request body. */
}

esp_err_t auto_update_save(httpd_req_t *req)
{
    if (!web_security_authorize(req, true)) return ESP_FAIL;
    char token[34];
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Token", token, sizeof(token)) != ESP_OK ||
        !web_security_check_token(token))
        return save_error(req, "403 Forbidden", "Reload the firmware page and try again.");
    char url[UPDATE_URL_CAP];
    if (req->content_len >= sizeof(url))
        return save_error(req, "400 Bad Request", "Update URL is too long.");
    size_t received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, url + received, req->content_len - received);
        if (n <= 0) return save_error(req, "400 Bad Request", "Incomplete URL.");
        received += n;
    }
    url[received] = 0;
    if (strlen(url) != received || !valid_url(url))
        return save_error(req, "400 Bad Request", "Enter a direct HTTPS application image URL or leave it blank.");
    if (!ota_update_acquire())
        return save_error(req, "409 Conflict", "An update is in progress. Try again shortly.");
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("panelcfg", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "ota_url", url);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err == ESP_OK) atomic_fetch_add(&source_revision, 1);
    ota_update_release();
    if (err != ESP_OK) return save_error(req, "500 Internal Server Error", "Could not save update URL.");
    return httpd_resp_sendstr(req, "Saved");
}

static bool rejected_build(const esp_app_desc_t *candidate)
{
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t failed;
    return invalid && esp_ota_get_partition_description(invalid, &failed) == ESP_OK &&
           memcmp(failed.app_elf_sha256, candidate->app_elf_sha256, sizeof(failed.app_elf_sha256)) == 0;
}

static esp_err_t download(esp_http_client_handle_t client, const esp_partition_t *slot)
{
    int64_t length = esp_http_client_fetch_headers(client);
    if (esp_http_client_get_status_code(client) != 200 ||
        length < (int64_t)HEADER_BYTES || length > slot->size) return ESP_FAIL;

    unsigned char *buf = malloc(4096);
    if (!buf) return ESP_ERR_NO_MEM;
    size_t count = 0;
    esp_ota_handle_t handle;
    esp_err_t err = ESP_FAIL;
    while (count < HEADER_BYTES) {
        int n = esp_http_client_read(client, (char *)buf + count, HEADER_BYTES - count);
        if (n <= 0) goto done;
        count += n;
    }
    if (!ota_image_compatible(buf)) goto done;
    esp_app_desc_t candidate;
    memcpy(&candidate, buf + HEADER_BYTES - sizeof(candidate), sizeof(candidate));
    if (!panel_version_newer(candidate.version, esp_app_get_description()->version) ||
        rejected_build(&candidate)) {
        err = ESP_OK;
        goto done;
    }

    err = esp_ota_begin(slot, (size_t)length, &handle);
    if (err != ESP_OK) goto done;
    err = esp_ota_write(handle, buf, count);
    int64_t deadline = esp_timer_get_time() + 10LL * 60 * 1000000;
    while (err == ESP_OK && count < (size_t)length) {
        size_t remaining = (size_t)length - count;
        int n = esp_http_client_read(client, (char *)buf, remaining < 4096 ? remaining : 4096);
        if (n <= 0 || esp_timer_get_time() >= deadline) {
            err = ESP_FAIL;
            break;
        }
        err = esp_ota_write(handle, buf, n);
        count += n;
    }
    if (err != ESP_OK) {
        esp_ota_abort(handle);
        goto done;
    }
    err = esp_ota_end(handle);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(slot);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Restarting into verified firmware %s", candidate.version);
        esp_restart();
    }
done:
    free(buf);
    return err;
}

static void check_source(void)
{
    char url[UPDATE_URL_CAP];
    auto_update_read_url(url);
    if (!url[0]) return;
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running || !slot || slot->address == running->address) return;
    esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000, .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) err = download(client, slot);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) ESP_LOGW(TAG, "Update check failed: %s", esp_err_to_name(err));
}

static void update_task(void *arg)
{
    unsigned checked_revision = 0;
    int64_t next_check = 0;
    for (;;) {
        unsigned revision = atomic_load(&source_revision);
        if ((revision != checked_revision || esp_timer_get_time() >= next_check) &&
            network_is_connected() && ota_update_acquire()) {
            esp_ota_img_states_t state;
            if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
                state != ESP_OTA_IMG_PENDING_VERIFY) {
                check_source();
                checked_revision = revision;
                next_check = esp_timer_get_time() + CHECK_INTERVAL_US;
            }
            ota_update_release();
        }
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

void auto_update_start(void)
{
    if (xTaskCreate(update_task, "auto_ota", 8192, NULL, 3, NULL) != pdPASS)
        ESP_LOGE(TAG, "Could not start automatic firmware checks");
}
