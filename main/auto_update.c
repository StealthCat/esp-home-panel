#include "auto_update.h"
#include "version_compare.h"
#include "web_security.h"
#include "network.h"

#include <ctype.h>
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
#include <stdio.h>
#include "nvs.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/sha256.h"

#define CA_PEM_MAX 4096

static const char *TAG = "auto_ota";
static atomic_uint source_revision;
#define CHECK_INTERVAL_US (2LL * 60 * 60 * 1000000)
#define HEADER_BYTES (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

/* Written by the update task, read by the HTTP server. */
static portMUX_TYPE s_remote_lock = portMUX_INITIALIZER_UNLOCKED;
static auto_update_remote_t s_remote = {.size = -1};

void auto_update_remote(auto_update_remote_t *out)
{
    portENTER_CRITICAL(&s_remote_lock);
    *out = s_remote;
    portEXIT_CRITICAL(&s_remote_lock);
}

static void publish_remote(const auto_update_remote_t *info)
{
    portENTER_CRITICAL(&s_remote_lock);
    s_remote = *info;
    portEXIT_CRITICAL(&s_remote_lock);
}

const char *auto_update_remote_state_name(auto_update_remote_state_t state)
{
    switch (state) {
    case REMOTE_DISABLED: return "disabled";
    case REMOTE_CURRENT: return "current";
    case REMOTE_OLDER: return "older";
    case REMOTE_INSTALLING: return "installing";
    case REMOTE_ROLLED_BACK: return "rolled_back";
    case REMOTE_INCOMPATIBLE: return "incompatible";
    case REMOTE_ERROR: return "error";
    default: return "not_checked";
    }
}

/* Record the server image's identity when its descriptor is well formed,
 * even if it is not for this panel, so the page can say what is there. */
static void describe_image(auto_update_remote_t *info, const esp_app_desc_t *app)
{
    info->has_image = app->magic_word == ESP_APP_DESC_MAGIC_WORD &&
        memchr(app->version, 0, sizeof(app->version)) &&
        memchr(app->project_name, 0, sizeof(app->project_name));
    if (!info->has_image) return;
    strlcpy(info->version, app->version, sizeof(info->version));
    strlcpy(info->project, app->project_name, sizeof(info->project));
    memcpy(info->build, app->app_elf_sha256, sizeof(info->build));
}

void auto_update_read_source(auto_update_source_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->repo, PANEL_RELEASE_REPO_DEFAULT, sizeof(out->repo));
    nvs_handle_t nvs;
    if (nvs_open("panelcfg", NVS_READONLY, &nvs) != ESP_OK) return;
    size_t size = sizeof(out->url);
    if (nvs_get_str(nvs, "ota_url", out->url, &size) != ESP_OK) out->url[0] = 0;
    char repo[RELEASE_REPO_CAP];
    size = sizeof(repo);
    if (nvs_get_str(nvs, "ota_repo", repo, &size) == ESP_OK && release_repo_valid(repo))
        strlcpy(out->repo, repo, sizeof(out->repo));
    uint8_t mode;
    if (nvs_get_u8(nvs, "ota_mode", &mode) == ESP_OK && mode <= UPDATE_SOURCE_GITHUB)
        out->mode = (update_source_mode_t)mode;
    else
        out->mode = out->url[0] ? UPDATE_SOURCE_URL : UPDATE_SOURCE_OFF; /* saved before modes */
    if (out->mode == UPDATE_SOURCE_URL && !out->url[0]) out->mode = UPDATE_SOURCE_OFF;
    nvs_close(nvs);
}

const char *auto_update_source_name(update_source_mode_t mode)
{
    return mode == UPDATE_SOURCE_GITHUB ? "github" : mode == UPDATE_SOURCE_URL ? "url" : "off";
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

static bool authorize_change(httpd_req_t *req)
{
    if (!web_security_authorize(req, true)) return false;
    char token[34];
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Token", token, sizeof(token)) == ESP_OK &&
        web_security_check_token(token)) return true;
    save_error(req, "403 Forbidden", "Reload the firmware page and try again.");
    return false;
}

/* A blank POST removes the override. Store PEM as a blob so NVS can span pages. */
static esp_err_t read_ca(char **pem, size_t *size)
{
    nvs_handle_t nvs;
    *size = 0;
    if (pem) *pem = NULL;
    esp_err_t err = nvs_open("panelcfg", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    err = nvs_get_blob(nvs, "ota_ca", NULL, size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *size = 0;
        err = ESP_OK;
    } else if (err == ESP_OK) {
        if (*size < 2 || *size > CA_PEM_MAX + 2) err = ESP_ERR_INVALID_SIZE;
        else if (pem) {
            *pem = malloc(*size);
            err = *pem ? nvs_get_blob(nvs, "ota_ca", *pem, size) : ESP_ERR_NO_MEM;
            if (err == ESP_OK && (*pem)[*size - 1] != 0) err = ESP_ERR_INVALID_SIZE;
        }
    }
    nvs_close(nvs);
    return err;
}

bool auto_update_has_ca(void)
{
    size_t size;
    return read_ca(NULL, &size) == ESP_OK && size > 0;
}

/*
 * Accept exactly one CA certificate. Text before it (a UTF-8 BOM, or the
 * subject=/issuer=/Bag Attributes lines some tools emit) is ignored;
 * anything but whitespace after it is refused so a chain is never half-used.
 * On success, start and cert_length delimit the certificate block (END line included).
 */
static const char *check_ca(char *pem, size_t length, size_t *start, size_t *cert_length)
{
    static const char begin[] = "-----BEGIN CERTIFICATE-----";
    static const char end[] = "-----END CERTIFICATE-----";
    if (strlen(pem) != length) return "The file contains binary data. Choose a PEM (text) certificate.";
    const char *head = strstr(pem, begin);
    if (!head) return "No PEM certificate found. Choose a file containing -----BEGIN CERTIFICATE-----.";
    const char *tail = strstr(head, end);
    if (!tail) return "The certificate is incomplete: -----END CERTIFICATE----- is missing.";
    tail += sizeof(end) - 1;
    const char *rest = tail;
    while (isspace((unsigned char)*rest)) ++rest;
    if (*rest) return "Upload only the CA certificate, not a chain or bundle.";
    *start = (size_t)(head - pem);
    *cert_length = (size_t)(tail - head);
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    char saved = pem[*start + *cert_length];
    pem[*start + *cert_length] = 0; /* parse only the block */
    const char *problem = NULL;
    if (mbedtls_x509_crt_parse(&crt, (const unsigned char *)head, *cert_length + 1) != 0)
        problem = "The certificate could not be parsed.";
    else if (!mbedtls_x509_crt_get_ca_istrue(&crt))
        problem = "This is not a CA certificate (it lacks basicConstraints CA:TRUE). Upload the issuing CA instead.";
    pem[*start + *cert_length] = saved;
    mbedtls_x509_crt_free(&crt);
    return problem;
}

esp_err_t auto_update_save_ca(httpd_req_t *req)
{
    if (!authorize_change(req)) return ESP_FAIL;
    if (req->content_len > CA_PEM_MAX)
        return save_error(req, "400 Bad Request", "Choose a CA certificate of at most 4 KiB.");
    char *pem = NULL;
    size_t cert_length = 0;
    if (req->content_len) {
        pem = malloc(req->content_len + 2); /* room for an added newline */
        if (!pem) return save_error(req, "503 Service Unavailable", "Not enough memory.");
        size_t received = 0;
        while (received < req->content_len) {
            int n = httpd_req_recv(req, pem + received, req->content_len - received);
            if (n <= 0) break;
            received += n;
        }
        pem[received] = 0;
        if (received != req->content_len) {
            free(pem);
            return save_error(req, "400 Bad Request", "The certificate upload was incomplete.");
        }
        size_t start = 0;
        const char *problem = check_ca(pem, received, &start, &cert_length);
        if (problem) {
            free(pem);
            return save_error(req, "400 Bad Request", problem);
        }
        /* Store only the certificate block, followed by a newline and NUL. */
        memmove(pem, pem + start, cert_length);
        pem[cert_length] = '\n';
        pem[cert_length + 1] = 0;
        cert_length += 2;
    }
    if (!ota_update_acquire()) {
        free(pem);
        return save_error(req, "409 Conflict", "An update is in progress. Try again shortly.");
    }
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("panelcfg", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = pem ? nvs_set_blob(nvs, "ota_ca", pem, cert_length) : nvs_erase_key(nvs, "ota_ca");
        if (!pem && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    free(pem);
    if (err == ESP_OK) atomic_fetch_add(&source_revision, 1);
    ota_update_release();
    if (err != ESP_OK) return save_error(req, "500 Internal Server Error", "Could not save certificate setting.");
    return httpd_resp_sendstr(req, "Saved");
}

/*
 * POST /firmware/source body:
 *   ""                     automatic updates off (saved URL and repository kept)
 *   "github" | "github:owner/name"   latest GitHub release (default: this project)
 *   "https://…"            a direct firmware.bin URL (as before)
 */
esp_err_t auto_update_save(httpd_req_t *req)
{
    if (!authorize_change(req)) return ESP_FAIL;
    char body[UPDATE_URL_CAP];
    if (req->content_len >= sizeof(body))
        return save_error(req, "400 Bad Request", "Update URL is too long.");
    size_t received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n <= 0) return save_error(req, "400 Bad Request", "Incomplete request.");
        received += n;
    }
    body[received] = 0;
    if (strlen(body) != received)
        return save_error(req, "400 Bad Request", "Enter a direct HTTPS application image URL or leave it blank.");

    update_source_mode_t mode = UPDATE_SOURCE_OFF;
    const char *repo = NULL, *url = NULL;
    if (!strcmp(body, "github")) {
        mode = UPDATE_SOURCE_GITHUB;
        repo = PANEL_RELEASE_REPO_DEFAULT;
    } else if (!strncmp(body, "github:", 7)) {
        mode = UPDATE_SOURCE_GITHUB;
        repo = body + 7;
        if (!release_repo_valid(repo))
            return save_error(req, "400 Bad Request", "Enter the GitHub repository as owner/name.");
    } else if (body[0]) {
        if (!valid_url(body))
            return save_error(req, "400 Bad Request", "Enter a direct HTTPS application image URL or leave it blank.");
        mode = UPDATE_SOURCE_URL;
        url = body;
    }

    if (!ota_update_acquire())
        return save_error(req, "409 Conflict", "An update is in progress. Try again shortly.");
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("panelcfg", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        if (url) err = nvs_set_str(nvs, "ota_url", url);
        if (err == ESP_OK && repo) err = nvs_set_str(nvs, "ota_repo", repo);
        if (err == ESP_OK) err = nvs_set_u8(nvs, "ota_mode", (uint8_t)mode);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err == ESP_OK) atomic_fetch_add(&source_revision, 1);
    ota_update_release();
    if (err != ESP_OK) return save_error(req, "500 Internal Server Error", "Could not save the update source.");
    return httpd_resp_sendstr(req, "Saved");
}

static bool rejected_build(const esp_app_desc_t *candidate)
{
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t failed;
    return invalid && esp_ota_get_partition_description(invalid, &failed) == ESP_OK &&
           memcmp(failed.app_elf_sha256, candidate->app_elf_sha256, sizeof(failed.app_elf_sha256)) == 0;
}

/*
 * Read the image header from an open 200 response of "length" bytes, decide,
 * and install when newer. For a GitHub release, "release" also requires the
 * embedded version to match the tag and the whole file to match the size and
 * SHA-256 digest GitHub published, checked before the new slot is selected.
 */
static esp_err_t install_image(esp_http_client_handle_t client, const esp_partition_t *slot,
                               auto_update_remote_t *info, int64_t length,
                               const release_info_t *release)
{
    if (length < (int64_t)HEADER_BYTES || length > slot->size) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), length > slot->size ?
                 "Image is larger than the update slot" : "Missing or invalid Content-Length");
        return ESP_FAIL;
    }
    if (release && length != release->size) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Download size differs from the release asset");
        return ESP_FAIL;
    }

    unsigned char *buf = malloc(4096);
    if (!buf) return ESP_ERR_NO_MEM;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    if (release) (void)mbedtls_sha256_starts(&sha, 0);
    size_t count = 0;
    esp_ota_handle_t handle;
    esp_err_t err = ESP_FAIL;
    while (count < HEADER_BYTES) {
        int n = esp_http_client_read(client, (char *)buf + count, HEADER_BYTES - count);
        if (n <= 0) {
            info->state = REMOTE_ERROR;
            snprintf(info->detail, sizeof(info->detail), "Download ended before the image header");
            goto done;
        }
        count += n;
    }
    esp_app_desc_t candidate;
    memcpy(&candidate, buf + HEADER_BYTES - sizeof(candidate), sizeof(candidate));
    describe_image(info, &candidate);
    if (!ota_image_compatible(buf)) {
        info->state = REMOTE_INCOMPATIBLE;
        snprintf(info->detail, sizeof(info->detail), "Not an ESP32-S3 image for this panel");
        goto done;
    }
    if (release && strcmp(candidate.version, release->version)) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Release v%.12s contains firmware %.12s",
                 release->version, candidate.version);
        goto done;
    }
    const char *installed = esp_app_get_description()->version;
    int order;
    if (!panel_version_compare(candidate.version, installed, &order)) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Cannot compare versions: expected MAJOR.MINOR.PATCH");
        goto done;
    }
    if (order <= 0) {
        info->state = order < 0 ? REMOTE_OLDER : REMOTE_CURRENT;
        err = ESP_OK;
        goto done;
    }
    if (rejected_build(&candidate)) {
        info->state = REMOTE_ROLLED_BACK;
        snprintf(info->detail, sizeof(info->detail), "This build failed startup checks and was rolled back");
        err = ESP_OK;
        goto done;
    }

    info->state = REMOTE_INSTALLING;
    publish_remote(info);
    err = esp_ota_begin(slot, (size_t)length, &handle);
    if (err != ESP_OK) goto install_failed;
    if (release) (void)mbedtls_sha256_update(&sha, buf, count);
    err = esp_ota_write(handle, buf, count);
    int64_t deadline = esp_timer_get_time() + 10LL * 60 * 1000000;
    while (err == ESP_OK && count < (size_t)length) {
        size_t remaining = (size_t)length - count;
        int n = esp_http_client_read(client, (char *)buf, remaining < 4096 ? remaining : 4096);
        if (n <= 0 || esp_timer_get_time() >= deadline) {
            err = ESP_FAIL;
            break;
        }
        if (release) (void)mbedtls_sha256_update(&sha, buf, n);
        err = esp_ota_write(handle, buf, n);
        count += n;
    }
    if (err == ESP_OK && release) {
        unsigned char digest[32];
        (void)mbedtls_sha256_finish(&sha, digest);
        if (memcmp(digest, release->sha256, sizeof(digest))) {
            esp_ota_abort(handle);
            info->state = REMOTE_ERROR;
            snprintf(info->detail, sizeof(info->detail), "Download does not match the release SHA-256");
            err = ESP_ERR_INVALID_CRC;
            goto done;
        }
    }
    if (err != ESP_OK) {
        esp_ota_abort(handle);
        goto install_failed;
    }
    err = esp_ota_end(handle);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(slot);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Restarting into verified firmware %s", candidate.version);
        esp_restart();
        goto done;
    }
install_failed:
    info->state = REMOTE_ERROR;
    snprintf(info->detail, sizeof(info->detail), "Install of %s failed: %s",
             candidate.version, esp_err_to_name(err));
done:
    mbedtls_sha256_free(&sha);
    free(buf);
    return err;
}

/* Direct HTTPS URL: the image header itself says what the server offers. */
static esp_err_t download(esp_http_client_handle_t client, const esp_partition_t *slot,
                          auto_update_remote_t *info)
{
    int64_t length = esp_http_client_fetch_headers(client);
    info->http_status = esp_http_client_get_status_code(client);
    info->size = length;
    if (info->http_status != 200) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Server returned HTTP %d", info->http_status);
        return ESP_FAIL;
    }
    return install_image(client, slot, info, length, NULL);
}

static void check_url(const char *url, const esp_partition_t *slot, auto_update_remote_t *info)
{
    char *pem = NULL;
    size_t pem_size = 0;
    esp_err_t err = read_ca(&pem, &pem_size);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not load update certificate: %s", esp_err_to_name(err));
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Could not load the uploaded CA certificate");
        return;
    }
    esp_http_client_config_t config = {
        .url = url, .cert_pem = pem, .cert_len = pem_size,
        .crt_bundle_attach = pem ? NULL : esp_crt_bundle_attach,
        .timeout_ms = 10000, .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client) {
        err = esp_http_client_open(client, 0);
        if (err == ESP_OK) err = download(client, slot, info);
        else {
            info->state = REMOTE_ERROR;
            snprintf(info->detail, sizeof(info->detail), "Could not connect over HTTPS: %s", esp_err_to_name(err));
        }
        esp_http_client_cleanup(client);
    } else {
        err = ESP_ERR_NO_MEM;
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Not enough memory for HTTPS");
    }
    free(pem);
    if (err != ESP_OK) ESP_LOGW(TAG, "Update check failed: %s", esp_err_to_name(err));
}

#define GITHUB_API_MAX (128 * 1024) /* latest-release JSON, notes included */

/* GET /repos/{repo}/releases/latest into a heap buffer; caller frees. */
static char *fetch_latest_release(const char *repo, size_t *length, auto_update_remote_t *info)
{
    char url[64 + RELEASE_REPO_CAP];
    snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest", repo);
    esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000,
        .disable_auto_redirect = true, .buffer_size = 2048, .buffer_size_tx = 1024,
        .user_agent = "ESP-Home-Panel-Updater",
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Not enough memory for HTTPS");
        return NULL;
    }
    esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
    esp_http_client_set_header(client, "X-GitHub-Api-Version", "2022-11-28");
    char *body = NULL;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Could not reach GitHub: %s", esp_err_to_name(err));
        goto out;
    }
    esp_http_client_fetch_headers(client);
    info->http_status = esp_http_client_get_status_code(client);
    if (info->http_status != 200) {
        info->state = REMOTE_ERROR;
        if (info->http_status == 404)
            snprintf(info->detail, sizeof(info->detail), "No published release in %.38s", repo);
        else if (info->http_status == 403 || info->http_status == 429)
            snprintf(info->detail, sizeof(info->detail), "GitHub rate limit reached; try again later");
        else
            snprintf(info->detail, sizeof(info->detail), "GitHub returned HTTP %d", info->http_status);
        goto out;
    }
    body = malloc(GITHUB_API_MAX + 1);
    if (!body) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Not enough memory for release data");
        goto out;
    }
    size_t used = 0;
    for (;;) {
        int n = esp_http_client_read(client, body + used, GITHUB_API_MAX + 1 - used);
        if (n < 0) { used = 0; break; }
        if (n == 0) break;
        used += n;
        if (used > GITHUB_API_MAX) break;
    }
    if (!used || used > GITHUB_API_MAX || !esp_http_client_is_complete_data_received(client)) {
        free(body);
        body = NULL;
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Release data was incomplete or too large");
        goto out;
    }
    body[used] = 0;
    *length = used;
out:
    esp_http_client_cleanup(client);
    return body;
}

/* Open the asset, following GitHub's redirect to its download host. */
static esp_err_t open_release_asset(esp_http_client_handle_t client, int64_t *length,
                                    auto_update_remote_t *info)
{
    /* Signed redirect URLs run to ~1 KB: keep them off the task stack. */
    const size_t next_size = UPDATE_URL_CAP * 3;
    char *next = malloc(next_size);
    if (!next) return ESP_ERR_NO_MEM;
    esp_err_t result = ESP_FAIL;
    for (unsigned hop = 0; hop < 4; ++hop) {
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            info->state = REMOTE_ERROR;
            snprintf(info->detail, sizeof(info->detail), "Could not download the release: %s", esp_err_to_name(err));
            result = err;
            goto out;
        }
        *length = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        info->http_status = status;
        if (status == 200) {
            result = ESP_OK;
            goto out;
        }
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) break;
        if (esp_http_client_set_redirection(client) != ESP_OK ||
            esp_http_client_get_url(client, next, (int)next_size) != ESP_OK ||
            !release_redirect_allowed(next)) {
            info->state = REMOTE_ERROR;
            snprintf(info->detail, sizeof(info->detail), "Release download redirected outside GitHub");
            goto out;
        }
        esp_http_client_flush_response(client, NULL); /* discard the redirect body */
    }
    info->state = REMOTE_ERROR;
    snprintf(info->detail, sizeof(info->detail), "Release download returned HTTP %d", info->http_status);
out:
    free(next);
    return result;
}

/* GitHub releases: compare the tag first, download only a newer release. */
static void check_github(const char *repo, const esp_partition_t *slot, auto_update_remote_t *info)
{
    size_t length = 0;
    char *json = fetch_latest_release(repo, &length, info);
    if (!json) return;
    release_info_t release;
    const char *problem = release_parse_latest(json, length, repo, &release);
    free(json);
    if (problem) {
        info->state = REMOTE_ERROR;
        strlcpy(info->detail, problem, sizeof(info->detail));
        return;
    }
    strlcpy(info->version, release.version, sizeof(info->version));
    info->size = release.size;

    int order;
    if (!panel_version_compare(release.version, esp_app_get_description()->version, &order)) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Cannot compare versions: expected MAJOR.MINOR.PATCH");
        return;
    }
    if (order <= 0) {
        info->state = order < 0 ? REMOTE_OLDER : REMOTE_CURRENT;
        return;
    }

    /* Signed asset URLs are long: size the request buffer for them. */
    esp_http_client_config_t config = {
        .url = release.asset_url, .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000,
        .disable_auto_redirect = true, .buffer_size = 4096, .buffer_size_tx = 4096,
        .user_agent = "ESP-Home-Panel-Updater",
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        info->state = REMOTE_ERROR;
        snprintf(info->detail, sizeof(info->detail), "Not enough memory for HTTPS");
        return;
    }
    int64_t content_length = 0;
    esp_err_t err = open_release_asset(client, &content_length, info);
    if (err == ESP_OK) err = install_image(client, slot, info, content_length, &release);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) ESP_LOGW(TAG, "GitHub update failed: %s", info->detail);
}

static void check_source(unsigned revision)
{
    auto_update_remote_t info = {.size = -1, .revision = revision};
    auto_update_source_t source;
    auto_update_read_source(&source);
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (source.mode == UPDATE_SOURCE_OFF) {
        info.state = REMOTE_DISABLED;
    } else if (!running || !slot || slot->address == running->address) {
        info.state = REMOTE_ERROR;
        snprintf(info.detail, sizeof(info.detail), "No inactive OTA slot");
    } else if (source.mode == UPDATE_SOURCE_GITHUB) {
        check_github(source.repo, slot, &info);
    } else {
        check_url(source.url, slot, &info);
    }
    if (info.state == REMOTE_NOT_CHECKED) { /* no specific reason recorded */
        info.state = REMOTE_ERROR;
        snprintf(info.detail, sizeof(info.detail), "Update check failed");
    }
    info.checked_us = esp_timer_get_time();
    publish_remote(&info);
}

/* Firmware page "Check now": run a check at the next update-task pass. */
esp_err_t auto_update_check_now(httpd_req_t *req)
{
    if (!authorize_change(req)) return ESP_FAIL;
    unsigned revision = atomic_fetch_add(&source_revision, 1) + 1;
    char reply[48];
    snprintf(reply, sizeof(reply), "{\"revision\":%u}", revision);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, reply);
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
                check_source(revision);
                checked_revision = revision;
                next_check = esp_timer_get_time() + CHECK_INTERVAL_US;
            }
            ota_update_release();
        }
        vTaskDelay(pdMS_TO_TICKS(1000)); /* cheap: only checks when due */
    }
}

void auto_update_start(void)
{
    /* Main-loop priority, not higher: see weather_start(). */
    if (xTaskCreate(update_task, "auto_ota", 10240, NULL, 1, NULL) != pdPASS)
        ESP_LOGE(TAG, "Could not start automatic firmware checks");
}
