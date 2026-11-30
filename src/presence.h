// SPDX-License-Identifier: AGPL-3.0-or-later
// What Discord shows for this console (gateway.c sends it with op 3, PRESENCE_UPDATE):
//   a game in front          -> Playing <its name>, or "a PS5 game" when the console has no name
//   this app in front        -> Playing PS5
//   neither, or sharing off  -> nothing (an empty activities array clears it)
// Only the text, a start time, the project's application id and the game's cover go out:
// never a server, channel, message or account.
//
// Header only (static, included by gateway.c and tests/presence.c), so the core needs no
// new Makefile source.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <cJSON.h>

#define PRESENCE_PS5 "PS5"              // this app in front
#define PRESENCE_UNNAMED "a PS5 game"   // a game whose name the console does not have
#define PRESENCE_OWN_TITLE "PPSA99072"  // this app (playing.c OWN_TITLE)

// The text to show. share: the share_game pref. sony: a linked PlayStation account already
// posts the game (Sony's own integration), so no game from here, but "PS5" still shows.
// title: the running game's title id ("" none: no game, a system app or this app).
// name: its name from the console's metadata ("" unknown). own_front: this app is in front.
static inline void presence_text(int share, int sony, const char *title, const char *name, int own_front, char *out,
                                 size_t cap)
{
    out[0] = 0;
    if (!share)
        return;
    if (title && title[0]) {
        if (!sony)
            snprintf(out, cap, "%s", name && name[0] ? name : PRESENCE_UNNAMED);
        return; // a game in front: never "PS5", even when Sony posts the game
    }
    if (own_front)
        snprintf(out, cap, "%s", PRESENCE_PS5);
}

// Op 3's "d": status "unknown" (the status set elsewhere stays), and one Playing (type 0)
// activity with timestamps.start (ms since 1970) so Discord counts the time up, or none.
// app_id: shown as the icon when there is no cover ("" none). cover: "mp:..." ("" none).
static inline cJSON *presence_update(const char *text, int64_t start_ms, const char *app_id, const char *cover)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "status", "unknown");
    cJSON_AddNumberToObject(d, "since", 0);
    cJSON *acts = cJSON_AddArrayToObject(d, "activities");
    if (text && text[0]) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddNumberToObject(a, "type", 0);
        cJSON_AddStringToObject(a, "name", text);
        cJSON_AddNumberToObject(cJSON_AddObjectToObject(a, "timestamps"), "start", (double)start_ms);
        if (app_id && app_id[0])
            cJSON_AddStringToObject(a, "application_id", app_id);
        if (cover && cover[0]) {
            cJSON *assets = cJSON_AddObjectToObject(a, "assets");
            cJSON_AddStringToObject(assets, "large_image", cover);
            cJSON_AddStringToObject(assets, "large_text", text);
        }
        cJSON_AddItemToArray(acts, a);
    }
    cJSON_AddFalseToObject(d, "afk");
    return d;
}

#ifdef __PROSPERO__
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceGetAppTitleId(int app_id, char *title_id);
#endif

// This app is the big app in front (its own screen, not a game; a game replaces it).
static inline int presence_own_front(void)
{
#ifdef __PROSPERO__
    char title[16] = "";
    int id = sceSystemServiceGetAppIdOfRunningBigApp();
    return id >= 0 && sceSystemServiceGetAppTitleId(id, title) == 0 && strcmp(title, PRESENCE_OWN_TITLE) == 0;
#else
    return 0;
#endif
}
