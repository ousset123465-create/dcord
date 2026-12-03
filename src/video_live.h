// SPDX-License-Identifier: AGPL-3.0-or-later
// Which cameras of a call are decoded now. Pure, header-only C (no clock, no lock, no allocation), shared
// by the core (voice_audio.c, voice.c, web.c) and the app (client.cpp, call_grid.hpp, call_pages.hpp);
// tests/video_live.cpp and tests/camera_budget.c check it.
//
// Decoding is software, so a big call cannot run every camera at once. The app knows what is on screen, so
// the app chooses: POST /api/video_focus {"focused":true,"live":"<id>,<id>"} names at most VLIVE_BUDGET
// users. The core then takes, decrypts, reassembles and decodes the cameras of those users only; the others'
// packets are dropped as they come and op 15 asks the server not to send them. Everyone else keeps their last
// picture in the app, and their turn comes (app/src/discord/call_pages.hpp).
// A beat without "live" (an older app) leaves the old rule: the first VLIVE_BUDGET cameras that come.
// A watched Go Live and a posted video have decoders of their own and are not in this list.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Cameras decoded at once, the one open in the viewer included. Every other size follows from it
// (video_decode.h VDEC_*, video_policy.h VTHUMB_MAX, call_grid.hpp kMaxFetch, voice_audio.c VRX_CALL).
// 4 is the most ever seen running on the console. Raise it (6, then 8) only after a call on hardware
// with 4 live shows "overload drops 0" and a low decode time in core.log.
#ifndef VLIVE_BUDGET
#define VLIVE_BUDGET 4
#endif
#define VLIVE_ID 24

typedef struct {
    int known; // the app sent a list (an empty one: no camera at all)
    int n;     // 0..VLIVE_BUDGET
    char user[VLIVE_BUDGET][VLIVE_ID];
} vlive_set;

static inline int vlive_has(const vlive_set *s, const char *user)
{
    for (int i = 0; user && *user && i < s->n; i++)
        if (!strcmp(s->user[i], user))
            return 1;
    return 0;
}

// 1 when this user's camera may be taken. An SSRC nobody announced (user "") is not, once a list is known.
static inline int vlive_allows(const vlive_set *s, const char *user) { return !s->known || vlive_has(s, user); }

// The list as the app sent it, "id,id": the first VLIVE_BUDGET distinct ids; anything that is not a number
// is skipped. NULL: no list (the old rule). Returns 1 when who is live changed (the order does not count).
static inline int vlive_parse(vlive_set *s, const char *list)
{
    vlive_set next;
    memset(&next, 0, sizeof next);
    next.known = list != NULL;
    for (const char *p = list; p && *p && next.n < VLIVE_BUDGET;) {
        const size_t len = strcspn(p, ",");
        char id[VLIVE_ID];
        if (len && len < sizeof id && strspn(p, "0123456789") >= len) {
            memcpy(id, p, len);
            id[len] = 0;
            if (!vlive_has(&next, id))
                memcpy(next.user[next.n++], id, len + 1);
        }
        p += len;
        p += *p == ',';
    }
    int changed = next.known != s->known || next.n != s->n;
    for (int i = 0; !changed && i < next.n; i++)
        changed = !vlive_has(s, next.user[i]);
    *s = next;
    return changed;
}
