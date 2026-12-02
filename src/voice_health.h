// SPDX-License-Identifier: AGPL-3.0-or-later
// Is the call's media alive? Pure logic with the caller's clock; voice.c feeds it once a second and
// tests/voice_recovery.c checks it. The websocket can stay healthy (heartbeats answered) while no sound
// or picture arrives any more, so the heartbeat alone cannot tell.
#pragma once
#include <stdint.h>
#include <string.h>

// What the engine counted since vau_attach (voice_audio.c vau_media_counts).
typedef struct {
    unsigned datagrams; // everything on the socket, replies to our probe included
    unsigned audio_ok;  // Opus packets opened (the silence frame, which is never DAVE-encrypted, is left out)
    unsigned audio_bad; // Opus packets that did not open: no peer, no key, or refused by DAVE
    unsigned video;     // video datagrams
    unsigned probe_ok;  // answers to vau_probe
    unsigned rtcp;      // the server sends one or two a second even when nobody talks (ovl19 hardware log)
} vh_counts;

enum { VH_OK, VH_PROBE, VH_DEAD };

#define VH_PROBE_AFTER_MS 5000 // nothing at all for this long: ask the server for an answer (IP discovery)
#define VH_PROBE_EVERY_MS 2000
#define VH_DEAD_MS 10000       // and still nothing: the UDP path is dead (once the server is known to send
                               // RTCP or to answer probes, else a quiet call would look dead)
#define VH_OPEN_MS 8000        // audio comes, none of it opens: the DAVE group or the key is broken
#define VH_OPEN_MIN 50         // one second of one speaker
#define VH_STALL_MS 15000      // RTP and RTCP both stopped, after the server had been sending RTCP
#define VH_RTCP_MIN 10
#define VH_CAMERA_MS 20000     // cameras are on and asked for, and neither video nor audio comes
#define VH_CAMERA_MIN 100
#define VH_SETTLED_MS 22000    // this long with nothing wrong counts as recovered even in a quiet call

typedef struct {
    int64_t start, data_at, ok_at, media_at, rtp_at, probe_at;
    vh_counts last;
    unsigned bad_base; // audio_bad when audio last opened
    int armed;         // the server sends something even in a quiet call (kept by vh_start)
    int patience;      // stall and camera rules: each time one fired the next wait is twice as long (kept)
} vh_watch;

static inline void vh_start(vh_watch *w, int64_t now)
{
    const int armed = w->armed, patience = w->patience;
    memset(w, 0, sizeof *w);
    w->armed = armed;
    w->patience = patience;
    w->start = w->data_at = w->ok_at = w->media_at = w->rtp_at = w->probe_at = now;
}

// others: people in the call besides us; cameras: how many the last op 15 asked for. *why names the cause.
static inline int vh_check(vh_watch *w, const vh_counts *c, int others, int cameras, int64_t now, const char **why)
{
    *why = "";
    if (c->datagrams != w->last.datagrams)
        w->data_at = now;
    if (c->audio_ok != w->last.audio_ok)
        w->ok_at = now, w->bad_base = c->audio_bad;
    const int rtp = c->audio_ok != w->last.audio_ok || c->audio_bad != w->last.audio_bad || c->video != w->last.video;
    if (rtp)
        w->rtp_at = now;
    if (rtp || c->rtcp != w->last.rtcp)
        w->media_at = now;
    w->last = *c;
    if (c->probe_ok || c->rtcp >= VH_RTCP_MIN)
        w->armed = 1;
    if (others <= 0) { // alone: nothing has to arrive, and the clocks start when someone comes
        w->data_at = w->ok_at = w->media_at = w->rtp_at = now;
        w->bad_base = c->audio_bad;
        return VH_OK;
    }
    if (c->audio_bad == w->bad_base)
        w->ok_at = now; // nothing has failed since audio last opened: a pause in the talking is not a fault
    if (w->armed && now - w->data_at >= VH_DEAD_MS) {
        *why = "no datagram at all, not even an answer to our probe";
        return VH_DEAD;
    }
    if (now - w->ok_at >= VH_OPEN_MS && c->audio_bad - w->bad_base >= VH_OPEN_MIN) {
        *why = "audio arrives but none of it opens";
        return VH_DEAD;
    }
    if (c->rtcp >= VH_RTCP_MIN && now - w->media_at >= VH_STALL_MS << w->patience) {
        w->patience += w->patience < 4;
        *why = "the server stopped sending RTP and RTCP";
        return VH_DEAD;
    }
    if (cameras > 0 && c->video >= VH_CAMERA_MIN && now - w->rtp_at >= VH_CAMERA_MS << w->patience) {
        w->patience += w->patience < 4;
        *why = "cameras are on but neither video nor audio arrives";
        return VH_DEAD;
    }
    // The first seconds too: learn whether this server answers probes before it matters.
    const int learn = !w->armed && now - w->start <= VH_DEAD_MS;
    if ((learn || now - w->data_at >= VH_PROBE_AFTER_MS) && now - w->probe_at >= VH_PROBE_EVERY_MS) {
        w->probe_at = now;
        return VH_PROBE;
    }
    return VH_OK;
}

// The waits between attempts: 1, 2, 5, 10 s, then 30 s each. After 90 s without success: give up.
#define VH_GIVE_UP_MS 90000
#define VH_FORGET_MS 60000 // healthy this long: the next trouble starts at 1 s again
typedef struct {
    int active, gave_up, attempt; // active: a recovery is under way
    int64_t since, healthy_at;    // first failure; when the last recovery succeeded
    char why[80];
} vh_ladder;

// One more failure. Returns the seconds to wait before the next attempt, or -1 to give up.
static inline int vh_fail(vh_ladder *l, int64_t now)
{
    static const int wait[] = {1, 2, 5, 10, 30};
    if (!l->active) {
        if (!l->healthy_at || now - l->healthy_at >= VH_FORGET_MS)
            l->attempt = 0; // else it is flapping: keep the longer waits
        l->active = 1;
        l->since = now;
    } else if (now - l->since >= VH_GIVE_UP_MS) {
        l->gave_up = 1;
        return -1;
    }
    const int i = l->attempt++;
    const int left = (int)((l->since + VH_GIVE_UP_MS - now) / 1000); // the last attempt is at 90 s, not after
    const int s = wait[i < 5 ? i : 4];
    return s <= left ? s : left > 0 ? left : 1;
}

static inline void vh_recovered(vh_ladder *l, int64_t now)
{
    l->active = l->gave_up = 0;
    l->healthy_at = now;
}

// Op 15 at most once in 2 s on average, ten in a burst: nothing the quality ladder or a busy
// channel's op 12s do can turn into a message storm. 1 when one may go now.
static inline int vh_wants_allowed(int64_t *tat, int64_t now)
{
    const int64_t t = *tat > now ? *tat : now;
    if (t - now > 18000)
        return 0;
    *tat = t + 2000;
    return 1;
}

// 0..10: how many tenths of a table are in use. Each new one is logged once (voice_audio.c limits_note).
static inline int vh_tenth(int used, int cap)
{
    return used <= 0 || cap <= 0 ? 0 : used >= cap ? 10 : used * 10 / cap;
}
