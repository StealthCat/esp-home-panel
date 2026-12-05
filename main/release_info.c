#include "release_info.h"
#include "version_compare.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"

bool release_repo_valid(const char *repo)
{
    if (!repo) return false;
    const char *slash = strchr(repo, '/');
    if (!slash || strchr(slash + 1, '/')) return false;
    size_t owner = (size_t)(slash - repo), name = strlen(slash + 1);
    if (owner < 1 || owner > 39 || name < 1 || name > 100 || repo[0] == '-') return false;
    for (const char *p = repo; p < slash; ++p)
        if (!isalnum((unsigned char)*p) && *p != '-') return false;
    for (const char *p = slash + 1; *p; ++p)
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' && *p != '.') return false;
    return strcmp(slash + 1, ".") && strcmp(slash + 1, "..");
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool parse_sha256(const char *digest, unsigned char out[32])
{
    if (!digest || strncmp(digest, "sha256:", 7) || strlen(digest) != 7 + 64) return false;
    for (int i = 0; i < 32; ++i) {
        int hi = hex_digit(digest[7 + 2 * i]), lo = hex_digit(digest[8 + 2 * i]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (unsigned char)(hi << 4 | lo);
    }
    return true;
}

static const char *string_of(const cJSON *object, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

const char *release_parse_latest(const char *json, size_t length, const char *repo,
                                 release_info_t *out)
{
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_ParseWithLength(json, length);
    const char *problem = NULL;
    if (!cJSON_IsObject(root)) { problem = "GitHub returned invalid release data"; goto done; }

    const char *tag = string_of(root, "tag_name");
    unsigned parts[3];
    if (!tag || tag[0] != 'v' || strlen(tag + 1) >= sizeof(out->version) ||
        !panel_version_parse(tag + 1, parts)) {
        problem = "Latest release tag is not vMAJOR.MINOR.PATCH";
        goto done;
    }
    strcpy(out->version, tag + 1);

    const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets"), *asset, *found = NULL;
    unsigned matches = 0;
    cJSON_ArrayForEach(asset, assets) {
        const char *name = string_of(asset, "name"), *state = string_of(asset, "state");
        if (name && !strcmp(name, RELEASE_ASSET_NAME) && state && !strcmp(state, "uploaded")) {
            found = asset;
            ++matches;
        }
    }
    if (matches != 1) { problem = "Latest release has no single firmware.bin asset"; goto done; }

    /* The download must come from this repository and this tag. */
    char expected[sizeof(out->asset_url)];
    snprintf(expected, sizeof(expected), "https://github.com/%s/releases/download/%s/%s",
             repo, tag, RELEASE_ASSET_NAME);
    const char *url = string_of(found, "browser_download_url");
    if (!url || strlen(url) >= sizeof(out->asset_url) || strcasecmp(url, expected)) {
        problem = "Release asset URL does not belong to this repository";
        goto done;
    }
    strcpy(out->asset_url, url);

    const cJSON *size = cJSON_GetObjectItemCaseSensitive(found, "size");
    if (!cJSON_IsNumber(size) || size->valuedouble <= 0 || size->valuedouble > 64.0 * 1024 * 1024) {
        problem = "Release asset size is missing";
        goto done;
    }
    out->size = (long long)size->valuedouble;
    if (!parse_sha256(string_of(found, "digest"), out->sha256)) {
        problem = "Release asset has no SHA-256 digest";
        goto done;
    }
done:
    cJSON_Delete(root);
    return problem;
}

bool release_redirect_allowed(const char *url)
{
    static const char https[] = "https://";
    if (!url || strncasecmp(url, https, sizeof(https) - 1)) return false;
    const char *host = url + sizeof(https) - 1;
    size_t length = strcspn(host, "/:?#");
    if (!length || memchr(host, '@', length)) return false;
    static const char github[] = "github.com", assets[] = ".githubusercontent.com";
    if (length == sizeof(github) - 1 && !strncasecmp(host, github, length)) return true;
    size_t suffix = sizeof(assets) - 1;
    return length > suffix && !strncasecmp(host + length - suffix, assets, suffix);
}
