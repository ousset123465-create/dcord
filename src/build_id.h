// SPDX-License-Identifier: AGPL-3.0-or-later
// The custom-build marker (docs/CUSTOM-BUILD.md). app/tools/build.sh copies the repository's
// BUILD-ID file into the app as assets/BUILD-ID; a stock build has none. Shared by the core
// (src/update.c) and the app (client.cpp, settings.cpp), so both read it the same way.
//
//     BUILD_ID=20261130-ovl11
//     CUSTOM=1
//
// Lines in any order, "\n" or "\r\n", unknown keys and '#' comments skipped.
#pragma once
#include <stddef.h>
#include <string.h>

#define BUILD_ID_FILE "assets/BUILD-ID" // under the app folder (/app0 for the app)
#define BUILD_ID_MAX 48

// id (cap bytes) gets BUILD_ID's value ("" when missing or not [A-Za-z0-9._+-], at most
// BUILD_ID_MAX - 1). Returns 1 when the text says CUSTOM=1, else 0. text may be NULL.
static inline int build_id_parse(const char *text, char *id, size_t cap)
{
    int custom = 0;
    if (id && cap)
        id[0] = 0;
    for (const char *line = text; line && *line;) {
        const char *end = line + strcspn(line, "\r\n");
        size_t len = (size_t)(end - line);
        if (len == 8 && strncmp(line, "CUSTOM=1", 8) == 0)
            custom = 1;
        else if (len > 9 && strncmp(line, "BUILD_ID=", 9) == 0 && id && len - 9 < cap && len - 9 < BUILD_ID_MAX) {
            size_t n = len - 9, ok = 1;
            for (size_t i = 0; i < n; i++) {
                char c = line[9 + i];
                ok = ok && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                            c == '_' || c == '+' || c == '-');
            }
            if (ok) {
                memcpy(id, line + 9, n);
                id[n] = 0;
            }
        }
        line = end + strspn(end, "\r\n");
    }
    return custom;
}
