#pragma once
#include <stdbool.h>

/* Match the release format accepted by the build. */
static inline bool panel_version_parse(const char *s, unsigned parts[3])
{
    for (unsigned i = 0; i < 3; ++i) {
        if (*s < '0' || *s > '9' || (*s == '0' && s[1] >= '0' && s[1] <= '9')) return false;
        unsigned value = 0;
        do {
            value = value * 10 + (unsigned)(*s++ - '0');
            if (value > 65535) return false;
        } while (*s >= '0' && *s <= '9');
        parts[i] = value;
        if (i < 2 && *s++ != '.') return false;
    }
    return *s == '\0';
}

/* Validate both descriptors before deciding whether an update is available. */
static inline bool panel_version_compare(const char *candidate, const char *installed, int *order)
{
    unsigned a[3], b[3];
    if (!panel_version_parse(candidate, a) || !panel_version_parse(installed, b)) return false;
    *order = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (a[i] != b[i]) {
            *order = a[i] > b[i] ? 1 : -1;
            break;
        }
    }
    return true;
}
