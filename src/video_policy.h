// SPDX-License-Identifier: AGPL-3.0-or-later
// Received-video policy, pure and shared: header-only C (static inline) included by the core
// (prefs.c, voice.c, voice_audio.c, web.c) and by the app (client.cpp, settings), and checked by
// tests/video_policy.c. No allocation, no locks, no clock: callers pass steady milliseconds.
//
// 1. video_mode (prefs "video_mode"): the one switch for every video feed.
//      0 Off             no negotiation, no decode, no thumbnails, no frames to the app
//      1 Thumbnails only small live tiles; Watch stream capped at T1   (default)
//      2 Full            tiles, and Watch stream ladders up to T3
//    The legacy prefs video_receive / video_decode are DERIVED from it (vmode_derive), so code
//    that still reads them keeps working; video_decode's stored value only picks the thread count.
//
// 2. The quality ladder (vq_ladder): one per decoded user, a runtime tier, never a constant.
//      T0 160x90 5 fps (thumbnails)  T1 320x180 10 fps  T2 480x270 15 fps  T3 640x360 15 fps
//    Up one tier after >= 3 s of good samples (5 s after any step down); down one tier at once on
//    a bad sample. Good: decode_ms_avg < 40 % of the frame interval, no overload drops, frames
//    decrypted rising, the app consumed frames and dropped none stale. Bad: overload drops,
//    decode_ms_avg over the interval, decode errors rising, or the app dropping stale frames.
//
// 3. The thumbnail scheduler (vthumbs): which participants get a live tile (at most
//    VTHUMB_MAX), and when each may fetch its next frame (5 fps). Starts are staggered and never
//    block: the caller asks vthumbs_next for work on its own thread and repaints per answer.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "video_live.h"

// ---- 1. video_mode ---------------------------------------------------------------------------
enum { VMODE_OFF = 0, VMODE_THUMBS = 1, VMODE_FULL = 2 };
#define VMODE_DEFAULT VMODE_THUMBS
enum { VROLE_THUMB = 0, VROLE_FULL = 1 }; // a small tile, or a large one
#define VROLE_WATCH 2 // the one stream open in the viewer: the sender's highest layer in any mode
                      // but Off (its transport size is src/video_watch.h's, up to 1080p)

typedef struct {
    int receive;        // negotiate video with the voice server (legacy video_receive)
    int decode_threads; // 0 none, else decoder threads (legacy video_decode)
    int thumbnails;     // auto-decoded live tiles
    int watch;          // the Watch stream view may run
    int max_tier;       // the highest tier any role may reach; -1 when off
} vmode_flags;

static inline int vmode_clamp(int mode) { return mode < VMODE_OFF ? VMODE_OFF : mode > VMODE_FULL ? VMODE_FULL : mode; }

// legacy_threads: the stored video_decode (1..4 picks the thread count; 0: the mode's default).
static inline vmode_flags vmode_derive(int mode, int legacy_threads)
{
    vmode_flags f = {0, 0, 0, 0, -1};
    mode = vmode_clamp(mode);
    if (mode == VMODE_OFF)
        return f;
    f.receive = 1;
    f.thumbnails = 1;
    f.watch = 1;
    f.decode_threads = legacy_threads >= 1 && legacy_threads <= 4 ? legacy_threads : mode == VMODE_FULL ? 2 : 1;
    f.max_tier = mode == VMODE_FULL ? 3 : 1;
    return f;
}

// A write through an old key (an older app's Settings row) moves the mode: 0 on either key is
// Off; a nonzero value while Off turns video back on as the default mode; else unchanged.
static inline int vmode_after_legacy_set(int mode, int value)
{
    if (value <= 0)
        return VMODE_OFF;
    return vmode_clamp(mode) == VMODE_OFF ? VMODE_DEFAULT : vmode_clamp(mode);
}

static inline const char *vmode_name(int mode)
{
    switch (vmode_clamp(mode)) {
    case VMODE_OFF: return "Off";
    case VMODE_FULL: return "Full";
    default: return "Thumbnails only";
    }
}

// ---- 2. tiers and the ladder -----------------------------------------------------------------
#define VQ_TIERS 4
typedef struct {
    unsigned w, h, fps;
    int quality; // the op 15 MEDIA_SINK_WANTS value asked for this tier (0..100)
} vq_tier;
static const vq_tier vq_tier_table[VQ_TIERS] = {
    {160, 90, 5, 25},   // T0 thumbnail (NV12: chroma already half resolution)
    {320, 180, 10, 50}, // T1
    {480, 270, 15, 75}, // T2
    {640, 360, 15, 100} // T3: a tile's most (video_frame.h VFRAME_TILE_MAX_*)
};
static inline int vq_clamp_tier(int t) { return t < 0 ? 0 : t >= VQ_TIERS ? VQ_TIERS - 1 : t; }
static inline unsigned vq_interval_ms(int tier) { return 1000u / vq_tier_table[vq_clamp_tier(tier)].fps; }

// The highest tier for a role under a mode; -1 when nothing may run.
static inline int vmode_role_cap(int mode, int role)
{
    const vmode_flags f = vmode_derive(mode, 0);
    if (f.max_tier < 0)
        return -1;
    return role == VROLE_THUMB ? 0 : role == VROLE_WATCH ? VQ_TIERS - 1 : f.max_tier;
}
// Start low so the first picture is quick: T0 for tiles, T1 for a watched stream.
static inline int vmode_start_tier(int mode, int role)
{
    const int cap = vmode_role_cap(mode, role);
    if (cap < 0)
        return -1;
    const int want = role == VROLE_THUMB ? 0 : role == VROLE_WATCH ? VQ_TIERS - 1 : 1;
    return want > cap ? cap : want;
}

// A crowded call (deliverables 1360): with VCROWD_CAMERAS or more cameras on, every camera but the
// watched one is held at T0, so op 15 asks for the sender's lowest simulcast layer (vq_pick_layer:
// the lowest whose quality reaches T0's) and the tiles decode and upload 160x90 at 5 fps. Before,
// a 2x2 page's large tiles laddered up to T1 (Thumbnails only) or T3 (Full) each, and 4 of them at
// T3 with the watched stream did not fit the console's decode or upload time. The watched stream
// keeps its own ladder; under VCROWD_CAMERAS nothing changes.
#define VCROWD_CAMERAS 8
static inline int vmode_role_cap_crowd(int mode, int role, int cameras)
{
    const int cap = vmode_role_cap(mode, role);
    return cap > 0 && role != VROLE_WATCH && cameras >= VCROWD_CAMERAS ? 0 : cap;
}
static inline int vmode_start_tier_crowd(int mode, int role, int cameras)
{
    const int start = vmode_start_tier(mode, role), cap = vmode_role_cap_crowd(mode, role, cameras);
    return start > cap ? cap : start;
}

#define VQ_UP_STABLE_MS 3000         // good this long: one tier up
#define VQ_UP_AFTER_DOWN_MS 5000     // ... this long after any step down (no oscillation)
#define VQ_BUDGET_PERCENT 40         // decode_ms_avg under this share of the frame interval

// Cumulative counters, as GET /api/voice reports them, plus the app's own.
typedef struct {
    unsigned decrypted;        // frames_decrypted
    unsigned decode_errors;
    unsigned dropped_overload; // frames_dropped_overload (queue backlog, no slot, ring full)
    uint64_t decode_us_total;  // summed decode time, and how many calls it sums
    unsigned decode_timed;
    unsigned app_consumed;     // frames the app took and showed
    unsigned app_stale;        // frames the app dropped as stale (replaced before shown, or not newer)
} vq_sample;

typedef struct {
    int tier, cap;
    int have_last;
    vq_sample last;
    int64_t last_ms;
    int64_t good_since;  // -1: no good streak
    int64_t need_ms;     // VQ_UP_STABLE_MS, or VQ_UP_AFTER_DOWN_MS after a step down
    unsigned changes;
    int single_layer;    // the sender offers one simulcast layer: tiers scale the transport only
    // The last evaluation, for the log line and GET /api/voice.
    double decode_ms_avg;
    unsigned drops, errors, stale;
    double stable_s;
    char reason[40];
} vq_ladder;

static inline void vq_ladder_start(vq_ladder *l, int start_tier, int cap)
{
    memset(l, 0, sizeof *l);
    l->cap = cap < 0 ? 0 : vq_clamp_tier(cap);
    l->tier = vq_clamp_tier(start_tier) > l->cap ? l->cap : vq_clamp_tier(start_tier);
    l->good_since = -1;
    l->need_ms = VQ_UP_STABLE_MS;
}

// A new cap (the mode or the role changed): above it, down to it at once (counted).
static inline int vq_ladder_set_cap(vq_ladder *l, int cap)
{
    l->cap = cap < 0 ? 0 : vq_clamp_tier(cap);
    if (l->tier > l->cap) {
        l->tier = l->cap;
        l->changes++;
        l->good_since = -1;
        snprintf(l->reason, sizeof l->reason, "cap");
        return -1;
    }
    return 0;
}

// One sample (about once a second). Returns +1 up a tier, -1 down a tier, 0 unchanged.
static inline int vq_ladder_step(vq_ladder *l, const vq_sample *s, int64_t now)
{
    if (!l->have_last) {
        l->last = *s;
        l->last_ms = now;
        l->have_last = 1;
        return 0;
    }
    const unsigned d_dec = s->decrypted - l->last.decrypted;
    const unsigned d_err = s->decode_errors - l->last.decode_errors;
    const unsigned d_drop = s->dropped_overload - l->last.dropped_overload;
    const unsigned d_timed = s->decode_timed - l->last.decode_timed;
    const uint64_t d_us = s->decode_us_total - l->last.decode_us_total;
    const unsigned d_used = s->app_consumed - l->last.app_consumed;
    const unsigned d_stale = s->app_stale - l->last.app_stale;
    const int64_t window_start = l->last_ms;
    l->last = *s;
    l->last_ms = now;
    l->decode_ms_avg = d_timed ? (double)d_us / d_timed / 1000.0 : 0.0;
    l->drops = d_drop;
    l->errors = d_err;
    l->stale = d_stale;
    const double interval = (double)vq_interval_ms(l->tier);
    const int bad = d_drop > 0 || d_err > 0 || d_stale > 0 || (d_timed && l->decode_ms_avg > interval);
    if (bad) {
        l->stable_s = 0.0;
        l->good_since = -1;
        if (l->tier <= 0)
            return 0;
        l->tier--;
        l->changes++;
        l->need_ms = VQ_UP_AFTER_DOWN_MS;
        snprintf(l->reason, sizeof l->reason, "%s",
                 d_drop ? "overload drops" : d_err ? "decode errors" : d_stale ? "app stale frames" : "decode too slow");
        return -1;
    }
    const int good = d_dec > 0 && d_timed > 0 && d_used > 0 &&
                     l->decode_ms_avg * 100.0 < interval * VQ_BUDGET_PERCENT;
    if (!good) { // nothing flowing, or nobody looking: the streak breaks, nothing moves
        l->good_since = -1;
        l->stable_s = 0.0;
        return 0;
    }
    if (l->good_since < 0)
        l->good_since = window_start;
    l->stable_s = (double)(now - l->good_since) / 1000.0;
    if (now - l->good_since >= l->need_ms && l->tier < l->cap) {
        l->tier++;
        l->changes++;
        l->good_since = now; // the next tier earns its own streak
        l->need_ms = VQ_UP_STABLE_MS;
        snprintf(l->reason, sizeof l->reason, "stable");
        return 1;
    }
    return 0;
}

// 'video quality: ssrc N T1->T2 because decode_ms_avg=4.1 interval=66 drops=0 stable=3.2s'
static inline int vq_ladder_describe(const vq_ladder *l, uint32_t ssrc, int from, char *out, size_t cap)
{
    return snprintf(out, cap,
                    "video quality: ssrc %u T%d->T%d because %s decode_ms_avg=%.1f interval=%u drops=%u errors=%u "
                    "stale=%u stable=%.1fs%s",
                    (unsigned)ssrc, from, l->tier, l->reason, l->decode_ms_avg, vq_interval_ms(from), l->drops,
                    l->errors, l->stale, l->stable_s, l->single_layer ? " (single layer: transport scaled)" : "");
}

// The transport size and pace a tier gets (what GET /api/video_frame sends).
static inline void vq_transport(int tier, unsigned *max_w, unsigned *max_h, unsigned *interval_ms)
{
    const vq_tier *t = &vq_tier_table[vq_clamp_tier(tier)];
    *max_w = t->w;
    *max_h = t->h;
    *interval_ms = 1000u / t->fps;
}

// Which simulcast layer to ask for. quality[i]: the op 12 stream's quality (-1 unknown),
// active[i]: 1/0/-1 (unknown counts as active). The lowest layer whose quality reaches the
// tier's, else the highest; -1 when no layer. *single = 1 when one layer is offered: the tier
// can only scale the transport, not pick another layer.
static inline int vq_pick_layer(const int *quality, const int *active, int n, int tier, int *single)
{
    int usable = 0, best = -1, top = -1;
    const int want = vq_tier_table[vq_clamp_tier(tier)].quality;
    for (int i = 0; i < n; i++) {
        if (active && active[i] == 0)
            continue;
        usable++;
        const int q = quality[i] < 0 ? 100 : quality[i];
        if (top < 0 || q > (quality[top] < 0 ? 100 : quality[top]))
            top = i;
        if (q >= want && (best < 0 || q < (quality[best] < 0 ? 100 : quality[best])))
            best = i;
    }
    if (single)
        *single = usable <= 1;
    return best >= 0 ? best : top;
}

// ---- 4. app focus: no video unless the app is on screen ----------------------------------------
// The core is another process: the app posts POST /api/video_focus {"focused":bool} at most every
// VFOCUS_BEAT_MS and at once on a change (any GET /api/video_frame also counts as a focused
// beat). The core allows video only while the last beat said focused and is younger than
// VFOCUS_TIMEOUT_MS; before any beat (no app yet) it is off. Not allowed = rx drops video, every
// decoder closes, op 15 asks for no VIDEO (vwants below). Audio is never touched by any of this.
#define VFOCUS_BEAT_MS 2000
#define VFOCUS_TIMEOUT_MS 5000
enum { VFOCUS_UNSEEN = 0, VFOCUS_FOCUSED, VFOCUS_BACKGROUND, VFOCUS_LOST };
enum { VFOCUS_EV_NONE = 0, VFOCUS_EV_BACKGROUNDED, VFOCUS_EV_LOST, VFOCUS_EV_RESUMED };
typedef struct {
    int state;
    int64_t last_beat;
    unsigned backgrounded, lost, resumed; // transitions, for the log and tests
} vfocus_core;

static inline int vfocus_core_allowed(const vfocus_core *f) { return f->state == VFOCUS_FOCUSED; }
static inline int vfocus_core_beat(vfocus_core *f, int focused, int64_t now)
{
    const int was = f->state;
    f->last_beat = now;
    f->state = focused ? VFOCUS_FOCUSED : VFOCUS_BACKGROUND;
    if (focused && was != VFOCUS_FOCUSED)
        return f->resumed++, VFOCUS_EV_RESUMED;
    if (!focused && was == VFOCUS_FOCUSED)
        return f->backgrounded++, VFOCUS_EV_BACKGROUNDED;
    return VFOCUS_EV_NONE;
}
static inline int vfocus_core_tick(vfocus_core *f, int64_t now)
{
    if (f->state == VFOCUS_FOCUSED && now - f->last_beat > VFOCUS_TIMEOUT_MS) {
        f->state = VFOCUS_LOST;
        f->lost++;
        return VFOCUS_EV_LOST;
    }
    return VFOCUS_EV_NONE;
}
static inline const char *vfocus_event_text(int ev)
{
    switch (ev) {
    case VFOCUS_EV_BACKGROUNDED: return "app backgrounded";
    case VFOCUS_EV_LOST: return "heartbeat lost 5s";
    case VFOCUS_EV_RESUMED: return "app resumed, restarting at T0";
    default: return "";
    }
}

// The app's side: whether to post a beat now, and the viewer to restore on return.
typedef struct {
    int known, front;
    int64_t posted_at;
    char resume_user[24]; // watched when the app left: re-watched on return if still streaming
} vfocus_app;
// front: the app is on screen (not backgrounded, nothing over it, no game in front).
// Returns 1 when a beat should be posted now; *changed = 1 when front flipped.
static inline int vfocus_app_update(vfocus_app *a, int front, int64_t now, int *changed)
{
    front = front ? 1 : 0;
    *changed = a->known && a->front != front;
    const int due = !a->known || *changed || now - a->posted_at >= VFOCUS_BEAT_MS;
    a->known = 1;
    a->front = front;
    if (due)
        a->posted_at = now;
    return due;
}
static inline void vfocus_app_leave(vfocus_app *a, const char *watched)
{
    snprintf(a->resume_user, sizeof a->resume_user, "%s", watched ? watched : "");
}
// On return: the remembered user if they still stream (in cameras), else NULL. Forgets it.
static inline const char *vfocus_app_resume(vfocus_app *a, const char *const *cameras, int n)
{
    static char out[24]; // single caller (the client's video thread)
    out[0] = 0;
    for (int i = 0; a->resume_user[0] && i < n; i++)
        if (cameras[i] && !strcmp(cameras[i], a->resume_user))
            snprintf(out, sizeof out, "%s", a->resume_user);
    a->resume_user[0] = 0;
    return out[0] ? out : NULL;
}

// ---- 5. op 15 MEDIA_SINK_WANTS: what "any" may be ------------------------------------------------
// "any" is the wish for every SSRC the message does not name, and the speakers' AUDIO SSRCs are
// never named: "any":0 tells the voice server to stop everybody's voice too. ovl19..ovl21 sent
// {"any":0} when the app left the screen; on the console the audio went from ~900 packets per 5 s
// to none until the app came back. So "any" is never 0: video is stopped by naming its SSRCs.
static inline int vwants_any(void) { return vq_tier_table[0].quality; }

// Video off: one more video SSRC at 0. audio: that user's audio SSRC, never listed. Returns n.
#define VWANTS_OFF_MAX 128 // 25 cameras of 4 layers and more; past it video leaks at T0 (rx drops it), audio is safe
static inline int vwants_off_add(uint32_t *ssrcs, int *quality, int n, int cap, uint32_t ssrc, uint32_t audio)
{
    if (!ssrc || ssrc == audio || n >= cap)
        return n;
    for (int i = 0; i < n; i++)
        if (ssrcs[i] == ssrc)
            return n;
    ssrcs[n] = ssrc;
    quality[n] = 0;
    return n + 1;
}

// The core's decoder slot choice (voice_audio.c video_decoder_acquire): one decoder per user,
// at most cap. Returns the free slot, -1 when every slot is used, -2 when the user has one.
static inline int vslot_choose(const int *used, const char *const *users, int cap, const char *who)
{
    int slot = -1;
    for (int i = 0; i < cap; i++) {
        if (used[i] && who && who[0] && users[i] && !strcmp(users[i], who))
            return -2;
        if (!used[i] && slot < 0)
            slot = i;
    }
    return slot;
}

// ---- 3. the thumbnail scheduler --------------------------------------------------------------
#define VTHUMB_MAX VLIVE_BUDGET
#define VTHUMB_ID 24
#define VTHUMB_INTERVAL_MS 200   // 5 fps per tile
#define VTHUMB_RETRY_MS 100      // nothing newer yet
#define VTHUMB_GONE_MS 1000      // no decoder yet for that user (it opens on their next keyframe)
#define VTHUMB_FAIL_MS 1000
#define VTHUMB_OFF_MS 2000       // the core says decoding is off
#define VTHUMB_STAGGER_MS 40     // a join with several cameras: starts spread, never a burst
// Bandwidth bound over the loopback: every tile at T0 and 5 fps (NV12 160x90 = 21,600 B).
#define VTHUMB_BUDGET_BPS ((unsigned)(VTHUMB_MAX * 160 * 90 * 3 / 2 * (1000 / VTHUMB_INTERVAL_MS)))

enum { VTHUMB_FRAME, VTHUMB_NONE, VTHUMB_GONE, VTHUMB_DISABLED, VTHUMB_FAILED };

typedef struct {
    char user[VTHUMB_ID];
    int active, in_flight;
    int64_t next_at;
    uint64_t seq, gen;
    unsigned frames, stale;
} vthumb;
typedef struct {
    vthumb t[VTHUMB_MAX];
    int mode;
    uint64_t gen;
    unsigned skipped; // cameras over the cap at the last sync
} vthumbs;
typedef struct {
    int slot;
    uint64_t gen, after;
} vthumb_ticket;

static inline void vthumbs_init(vthumbs *s)
{
    memset(s, 0, sizeof *s);
    s->mode = VMODE_DEFAULT;
}

// The call's cameras now (in display order), the mode, and the watched user (its picture comes
// from the Watch stream view, not a tile). Never blocks, never fetches: new tiles are only
// scheduled (staggered from now). Returns how many tiles are active.
static inline int vthumbs_sync(vthumbs *s, int mode, const char *const *cameras, int n, const char *watched,
                               int64_t now)
{
    s->mode = vmode_clamp(mode);
    s->skipped = 0;
    const int on = vmode_derive(s->mode, 0).thumbnails;
    for (int i = 0; i < VTHUMB_MAX; i++) { // gone, watched, or everything off: the tile goes
        vthumb *t = &s->t[i];
        if (!t->active)
            continue;
        int keep = on && !(watched && *watched && !strcmp(t->user, watched));
        int listed = 0;
        for (int k = 0; keep && k < n && !listed; k++)
            listed = cameras[k] && !strcmp(cameras[k], t->user);
        if (!keep || !listed) {
            memset(t, 0, sizeof *t);
            t->gen = ++s->gen; // a late answer for that tile is dropped
        }
    }
    int active = 0;
    for (int i = 0; i < VTHUMB_MAX; i++)
        active += s->t[i].active;
    if (!on)
        return 0;
    int added = 0;
    for (int k = 0; k < n; k++) {
        const char *u = cameras[k];
        if (!u || !*u || strlen(u) >= VTHUMB_ID || (watched && !strcmp(u, watched)))
            continue;
        int have = 0;
        for (int i = 0; i < VTHUMB_MAX && !have; i++)
            have = s->t[i].active && !strcmp(s->t[i].user, u);
        if (have)
            continue;
        if (active >= VTHUMB_MAX) {
            s->skipped++;
            continue;
        }
        for (int i = 0; i < VTHUMB_MAX; i++) {
            vthumb *t = &s->t[i];
            if (t->active)
                continue;
            memset(t, 0, sizeof *t);
            snprintf(t->user, sizeof t->user, "%s", u);
            t->active = 1;
            t->gen = ++s->gen;
            t->next_at = now + (int64_t)added * VTHUMB_STAGGER_MS;
            added++;
            active++;
            break;
        }
    }
    return active;
}

// The tile to fetch now (-1 none); *wait_ms: how long until the earliest is due (-1 none active).
static inline int vthumbs_next(const vthumbs *s, int64_t now, int64_t *wait_ms)
{
    int pick = -1;
    int64_t earliest = -1;
    for (int i = 0; i < VTHUMB_MAX; i++) {
        const vthumb *t = &s->t[i];
        if (!t->active || t->in_flight)
            continue;
        if (earliest < 0 || t->next_at < earliest) {
            earliest = t->next_at;
            pick = i;
        }
    }
    if (wait_ms)
        *wait_ms = earliest < 0 ? -1 : earliest > now ? earliest - now : 0;
    return pick >= 0 && earliest <= now ? pick : -1;
}

static inline vthumb_ticket vthumbs_begin(vthumbs *s, int slot)
{
    vthumb_ticket k = {slot, s->t[slot].gen, s->t[slot].seq};
    s->t[slot].in_flight = 1;
    return k;
}

// The answer to a ticket. 1 only for a newer frame of the same tile (show it).
static inline int vthumbs_finish(vthumbs *s, vthumb_ticket k, int result, uint64_t seq, int64_t now)
{
    if (k.slot < 0 || k.slot >= VTHUMB_MAX)
        return 0;
    vthumb *t = &s->t[k.slot];
    if (!t->active || t->gen != k.gen)
        return 0; // the tile went (left, watched, mode off) while the request ran
    t->in_flight = 0;
    switch (result) {
    case VTHUMB_FRAME:
        if (seq <= t->seq) {
            t->stale++;
            t->next_at = now + VTHUMB_RETRY_MS;
            return 0;
        }
        t->seq = seq;
        t->frames++;
        t->next_at = now + VTHUMB_INTERVAL_MS;
        return 1;
    case VTHUMB_NONE: t->next_at = now + VTHUMB_RETRY_MS; return 0;
    case VTHUMB_GONE: t->next_at = now + VTHUMB_GONE_MS; return 0;
    case VTHUMB_DISABLED: t->next_at = now + VTHUMB_OFF_MS; return 0;
    default: t->next_at = now + VTHUMB_FAIL_MS; return 0;
    }
}
