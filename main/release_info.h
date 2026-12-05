#pragma once
/*
 * GitHub release metadata for automatic updates. Hardware-independent so the
 * parsing and validation can be tested on the host.
 */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Releases published by this repository's CI (see .github/workflows). */
#define PANEL_RELEASE_REPO_DEFAULT "StealthCat/esp-home-panel"
#define RELEASE_REPO_CAP 141       /* owner (39) + '/' + name (100) + NUL */
#define RELEASE_ASSET_NAME "firmware.bin"

typedef struct {
    char version[32];            /* MAJOR.MINOR.PATCH from the tag, no "v" */
    char asset_url[384];         /* browser_download_url of firmware.bin */
    long long size;              /* asset size in bytes */
    unsigned char sha256[32];    /* asset digest published by GitHub */
} release_info_t;

/* "owner/name" as GitHub allows it: owner 1-39 of [A-Za-z0-9-] (no leading
 * hyphen), name 1-100 of [A-Za-z0-9._-], not "." or "..". */
bool release_repo_valid(const char *repo);

/*
 * Parse GET /repos/{repo}/releases/latest. Returns NULL on success or a short
 * reason. Requires a vMAJOR.MINOR.PATCH tag and exactly one uploaded
 * firmware.bin whose download URL belongs to this repository and tag, with a
 * size and a sha256 digest.
 */
const char *release_parse_latest(const char *json, size_t length, const char *repo,
                                 release_info_t *out);

/* Where a release download may be redirected: HTTPS on github.com or a
 * *.githubusercontent.com asset host. */
bool release_redirect_allowed(const char *url);

#ifdef __cplusplus
}
#endif
