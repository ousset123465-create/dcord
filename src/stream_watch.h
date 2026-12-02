// SPDX-License-Identifier: AGPL-3.0-or-later
// Watching someone else's Go Live: when to ask Discord for it, connect, and leave. Pure (no clock,
// no I/O, no lock), header-only C; src/stream.c drives it under its own mutex and
// tests/stream_watch.c checks it.
//
// A Go Live is not in the call's voice connection. The viewer asks the main gateway for it and gets
// a second voice server (docs.discord.food, "Watch Stream"):
//
//   op 20 STREAM_WATCH {stream_key}  -> STREAM_CREATE {rtc_server_id} + STREAM_SERVER_UPDATE
//                                       {endpoint, token}, or STREAM_DELETE {reason}
//   op 19 STREAM_DELETE {stream_key} <- leaving (it ends the stream only for its owner)
//   stream_key = "guild:<guild>:<channel>:<streamer>" or "call:<channel>:<streamer>"
//
// The app needs no new route: it asks GET /api/video_frame for the user id with one 0 in front
// ("0<user>": snowflakes never start with one) while the viewer is up, and that asking is the
// subscription. No ask for SW_VIEW_MS, video_mode Off, or the app off the screen: left at once.
//
//   idle --view--> asked --create + server--> live --view gone / off--> idle (op 19)
//                    '--delete, SW_ASK_MS, connection lost--> failed --SW_RETRY_MS, still viewed--> asked
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SW_PREFIX '0'
#define SW_ID 24
#define SW_VIEW_MS 2500   // the viewer asks every 33-500 ms; this long without: it was closed
#define SW_ASK_MS 10000   // no answer to op 20
#define SW_RETRY_MS 5000  // after a failure, while the viewer is still up

enum { SW_IDLE = 0, SW_ASKED, SW_LIVE, SW_FAILED };
enum {
    SW_DO_LEAVE = 1,   // send op 19 for old_key and close its connection (always before SW_DO_WATCH)
    SW_DO_WATCH = 2,   // send op 20 for key
    SW_DO_CONNECT = 4, // rtc_server, endpoint and token are in: open the connection
    SW_DO_CLOSE = 8,   // close the connection, Discord already ended the stream
};

typedef struct {
    int state;
    char viewed[SW_ID];  // what the app looks at ("" none) and when it last asked
    int64_t viewed_ms;
    char user[SW_ID];    // whose stream is asked for or watched
    char key[160], old_key[160];
    char rtc_server[32], endpoint[256], token[256];
    int64_t at;          // when the state was entered
    char error[96];      // the last failure, for the log and GET /api/voice
    unsigned watches, leaves, connects;
} stream_watch;

static inline const char *sw_state_name(int s)
{
    return s == SW_ASKED ? "asked" : s == SW_LIVE ? "live" : s == SW_FAILED ? "failed" : "idle";
}

// The user whose Go Live a /api/video_frame user id names, or NULL for an ordinary (camera) id.
static inline const char *sw_screen_user(const char *id)
{
    return id && id[0] == SW_PREFIX && id[1] && id[1] != SW_PREFIX && strlen(id) < SW_ID ? id + 1 : NULL;
}

static inline void sw_view(stream_watch *w, const char *user, int64_t now)
{
    snprintf(w->viewed, sizeof w->viewed, "%s", user ? user : "");
    w->viewed_ms = now;
}

static inline void sw_enter_(stream_watch *w, int state, int64_t now)
{
    w->state = state;
    w->at = now;
}

static inline void sw_fail_(stream_watch *w, const char *why, int64_t now)
{
    snprintf(w->error, sizeof w->error, "%s", why);
    w->rtc_server[0] = w->endpoint[0] = w->token[0] = 0;
    sw_enter_(w, SW_FAILED, now);
}

// allowed: video_mode is not Off and the app is on screen. guild ("" in a DM call), channel, self:
// the connected call, channel "" when there is none. Returns SW_DO_* bits.
static inline int sw_tick(stream_watch *w, int allowed, const char *guild, const char *channel, const char *self,
                          int64_t now)
{
    int todo = 0;
    const int viewed = allowed && channel[0] && w->viewed[0] && now - w->viewed_ms <= SW_VIEW_MS &&
                       strcmp(w->viewed, self) != 0; // our own stream is not watched back
    char key[sizeof w->key] = "";
    if (viewed) {
        if (guild[0])
            snprintf(key, sizeof key, "guild:%s:%s:%s", guild, channel, w->viewed);
        else
            snprintf(key, sizeof key, "call:%s:%s", channel, w->viewed);
    }
    if (w->state != SW_IDLE && strcmp(key, w->key) != 0) { // closed, another stream, another call, off
        if (w->state != SW_FAILED) {
            snprintf(w->old_key, sizeof w->old_key, "%s", w->key);
            w->leaves++;
            todo |= SW_DO_LEAVE;
        }
        w->key[0] = w->user[0] = w->rtc_server[0] = w->endpoint[0] = w->token[0] = 0;
        sw_enter_(w, SW_IDLE, now);
    }
    if (w->state == SW_ASKED && now - w->at > SW_ASK_MS) {
        snprintf(w->old_key, sizeof w->old_key, "%s", w->key);
        w->leaves++;
        todo |= SW_DO_LEAVE; // in case it did take and only the answer was lost
        sw_fail_(w, "Discord did not answer the request to watch", now);
    }
    if (viewed && (w->state == SW_IDLE || (w->state == SW_FAILED && now - w->at > SW_RETRY_MS))) {
        snprintf(w->key, sizeof w->key, "%s", key);
        snprintf(w->user, sizeof w->user, "%s", w->viewed);
        w->rtc_server[0] = w->endpoint[0] = w->token[0] = 0;
        w->watches++;
        sw_enter_(w, SW_ASKED, now);
        todo |= SW_DO_WATCH;
    }
    return todo;
}

static inline int sw_mine(const stream_watch *w, const char *key)
{
    return (w->state == SW_ASKED || w->state == SW_LIVE) && key && !strcmp(key, w->key);
}

static inline int sw_complete_(stream_watch *w, int64_t now)
{
    if (!w->rtc_server[0] || !w->endpoint[0] || !w->token[0])
        return 0;
    w->error[0] = 0;
    w->connects++;
    sw_enter_(w, SW_LIVE, now);
    return SW_DO_CONNECT;
}

// STREAM_CREATE and STREAM_SERVER_UPDATE for our key, in either order. A server update while live
// moves the stream to another server: connect again.
static inline int sw_on_create(stream_watch *w, const char *rtc_server, int64_t now)
{
    if (!rtc_server)
        return 0;
    const int again = w->state == SW_LIVE && !strcmp(w->rtc_server, rtc_server);
    snprintf(w->rtc_server, sizeof w->rtc_server, "%s", rtc_server);
    return again ? 0 : sw_complete_(w, now);
}
static inline int sw_on_server(stream_watch *w, const char *endpoint, const char *token, int64_t now)
{
    if (!endpoint || !*endpoint || !token) // no server for now: another update follows
        return 0;
    if (w->state == SW_LIVE && !strcmp(w->endpoint, endpoint) && !strcmp(w->token, token))
        return 0; // a pause or resume repeats it: nothing moved
    snprintf(w->endpoint, sizeof w->endpoint, "%s", endpoint);
    snprintf(w->token, sizeof w->token, "%s", token);
    return sw_complete_(w, now);
}
// STREAM_DELETE for our key: it ended, or Discord refused it (reason: stream_full, unauthorized...).
static inline int sw_on_delete(stream_watch *w, const char *reason, int64_t now)
{
    char why[sizeof w->error];
    snprintf(why, sizeof why, "Discord: %s", reason && *reason ? reason : "stream ended");
    const int live = w->state == SW_LIVE;
    sw_fail_(w, why, now);
    return live ? SW_DO_CLOSE : 0;
}
// Our connection to the stream server ended by itself.
static inline int sw_on_lost(stream_watch *w, const char *why, int64_t now)
{
    if (w->state != SW_LIVE)
        return 0;
    snprintf(w->old_key, sizeof w->old_key, "%s", w->key);
    w->leaves++;
    sw_fail_(w, why, now);
    return SW_DO_LEAVE;
}
