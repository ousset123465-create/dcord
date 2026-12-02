// SPDX-License-Identifier: AGPL-3.0-or-later
// A commit or welcome libdave refused, in the log: its size and first 64 bytes, so the next one can be read
// without a new build (tools/dave/NOTES.md, "A refused commit in the console log"). These are the MLS
// message's public header, or a welcome's key package references and ciphertext: no secret is in them.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "log.h"

// who: "voice" or "stream"; p, n: what libdave was given (without the transition id).
static inline void dave_log_refused(const char *who, const char *what, const uint8_t *p, size_t n)
{
    char hex[2 * 64 + 1] = "";
    for (size_t i = 0; i < n && i < 64; i++)
        snprintf(hex + 2 * i, 3, "%02x", p[i]);
    LOG("%s: DAVE refused %s: %zu bytes, starts %s", who, what, n, hex);
}
