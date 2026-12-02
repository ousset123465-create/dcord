// SPDX-License-Identifier: AGPL-3.0-or-later
// Which SSRCs Discord's voice server forwards after an op 15, for the tests: a named SSRC by its own
// value, every other one (the speakers' audio is never named) by "any"; 0 stops it. Documented by
// docs.discord.food ("any applies to otherwise unspecified streams", "0 disables a stream") and seen
// on the console: ovl19 and ovl21 sent {"any":0} and the audio packets stopped.
#pragma once
#include "cJSON.h"
#include <stdio.h>

static inline int sfu_forwards(const char *op15, unsigned ssrc)
{
    cJSON *m = cJSON_Parse(op15), *d = cJSON_GetObjectItem(m, "d");
    char name[16];
    snprintf(name, sizeof name, "%u", ssrc);
    cJSON *q = cJSON_GetObjectItem(d, name);
    if (!q)
        q = cJSON_GetObjectItem(d, "any");
    const int yes = cJSON_IsNumber(q) && q->valuedouble > 0;
    cJSON_Delete(m);
    return yes;
}
