// SPDX-License-Identifier: AGPL-3.0-or-later
// The in-game overlay's Voice tab (docs/OVERLAY-CHANNELS.md): lists.bin v1, the join-with-rollback
// state machine and the Discord-only volume gain. Pure C, no dependency on the rest of the core, so
// tests/overlay_lists.c builds it alone. The decoder and the gain are inline here: the overlay panel
// (C++, overlay/src/app/discord_app.inc) and voice_audio.c share them without a new link dependency.
//
// lists.bin v1: tab-separated records, each ended by a newline, at most OVL_LISTS_MAX bytes. Text
// fields have control characters (tab, newline) replaced by spaces and are cut on whole UTF-8
// characters. Unknown record kinds are skipped by the decoder (later versions may add some).
//   L <v=1> <rev> <guild_id> <current_channel_id> <status>         header, first, exactly one
//       status: "ok", "joining", or "error:<why>" (a join failed; shown for a few seconds)
//   V <id> <users> <limit> <bitrate> <name> <who>                  voice channels of guild_id, in order
//       limit 0: no limit; who: the names of the people in it, comma-separated, "" when empty
//   G <id> <icon_hash> <in_voice> <name>                           servers, in the account's order
//   F <user_id> <guild_id|0> <channel_id> <avatar_key> <name> <where>   friends in a call (0: a DM call)
//   U <channel_id> <user_id> <flags> <name>                        ovl35: who is in each V channel, in the
//       channel's join order. flags: m muted, d deafened, - neither; then L Go Live, C camera (optional)
// The encoder writes L, then V, U, G and F records while they fit: when space runs out the friends go
// first, then servers, then the people, never the header. Older panels skip U (unknown kind).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OVL_LISTS_VERSION 1
#define OVL_LISTS_MAX 32768 // bytes of lists.bin; the overlay worker reads no more (12288 before ovl35)
#define OVL_MAX_GUILDS 24
#define OVL_MAX_CHANNELS 48 // the shown server's voice channels, in Discord's order (32 before ovl35)
#define OVL_MAX_MEMBERS 96  // U records: the people in them
#define OVL_MAX_FRIENDS 12
#define OVL_JOIN_TIMEOUT_MS 25000 // voice.c gives up a join after 20 s: its reason normally comes first

typedef struct {
    char id[24], icon[40], name[64];
    int in_voice; // people in its voice channels
} ovl_guild;

typedef struct {
    char id[24], name[64], who[72];
    int users, limit, bitrate;
} ovl_channel;

// One person in one of the shown server's voice channels (U).
typedef struct {
    char channel[24], user[24], name[48];
    char flags[4]; // "m", "d" or "-", then "L" / "C" when streaming / on camera
} ovl_member;

typedef struct {
    char user[24], guild[24], channel[24]; // guild "" (wire "0"): a DM call
    char avatar[64];                       // the overlay's av/ file stem, "" until fetched
    char ahash[40];                        // core only (not on the wire): the avatar hash
    char name[64], where[80];
} ovl_friend;

typedef struct {
    int rev;
    char guild[24], current[24], status[72];
    ovl_guild g[OVL_MAX_GUILDS];
    int ng;
    ovl_channel v[OVL_MAX_CHANNELS];
    int nv;
    ovl_friend f[OVL_MAX_FRIENDS];
    int nf;
    ovl_member m[OVL_MAX_MEMBERS];
    int nm;
} ovl_lists;

#ifdef __cplusplus
extern "C" {
#endif
// The feed for l into out (at most cap-1 and OVL_LISTS_MAX-1 bytes, NUL-terminated); whole records
// only. Returns its length, 0 when not even the header fits.
int ovl_lists_encode(char *out, int cap, const ovl_lists *l);

// Command arguments (cmd.bin, written by the overlay; ids go into gateway ops and URLs, so digits
// only, 1..23 of them). "guild <id>": 1 and the id. "join <guild|0> <channel>": 1, guild "" for 0.
int ovl_parse_guild(const char *args, char *guild, size_t cap);
int ovl_parse_join(const char *args, char *guild, size_t gcap, char *channel, size_t ccap);

// ---- join with rollback ----------------------------------------------------------------------
// The overlay asks to switch call: leave the current one, join the new one. voice_join/voice_leave
// only queue, so the outcome is seen later in voice_state_json (state, channel, error): this machine
// reads that every feed pass and says what to do. On failure (state error, or no connection within
// OVL_JOIN_TIMEOUT_MS) it asks to rejoin the previous channel once; that one failing too ends it.
typedef enum { OVL_JOIN_IDLE, OVL_JOIN_WAIT, OVL_JOIN_ROLLBACK } ovl_join_phase;
typedef enum {
    OVL_ACT_NONE,      // nothing to do (waiting, or idle)
    OVL_ACT_DONE,      // in the new channel
    OVL_ACT_ROLLBACK,  // it failed (why): voice_join(prev_guild or NULL, prev_channel) now
    OVL_ACT_FAILED,    // it failed and there is nothing to go back to (or going back failed too)
    OVL_ACT_RESTORED,  // back in the previous channel after a failure
    OVL_ACT_CANCELLED, // the call changed some other way meanwhile (the app): the overlay stops watching
} ovl_join_action;
typedef struct {
    ovl_join_phase phase;
    char guild[24], channel[24];           // the target ("" guild: a DM call)
    char prev_guild[24], prev_channel[24]; // where we were ("" channel: not in a call)
    uint64_t deadline;
    char why[96]; // the failure's reason, for the log and the panel
} ovl_join;
// Starts a switch. Returns 0 when the caller should now leave (prev_channel set) and join channel,
// 1 when that is the channel we are in already (nothing to do), -1 for a bad channel.
int ovl_join_begin(ovl_join *j, const char *prev_guild, const char *prev_channel, const char *guild,
                   const char *channel, uint64_t now_ms);
// One look at the voice state: state is voice_state_json's "state" (idle, joining, connecting,
// securing, connected, error), channel its "channel", error its "error" (may be NULL or "").
ovl_join_action ovl_join_step(ovl_join *j, const char *state, const char *channel, const char *error,
                              uint64_t now_ms);
#ifdef __cplusplus
}
#endif

// ---- the Discord volume (pref discord_volume, 0..100 %, the panel steps by 5) ------------------------
static inline int ovl_volume_clamp(int v)
{
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

// One mixed sample (the call's int32 accumulator) at volume %; never louder than it came.
static inline int32_t ovl_gain_apply(int32_t sample, int volume)
{
    return (int32_t)((int64_t)sample * ovl_volume_clamp(volume) / 100);
}

static inline void ovl_gain_block(int32_t *acc, int n, int volume)
{
    if (ovl_volume_clamp(volume) == 100)
        return;
    for (int i = 0; i < n; i++)
        acc[i] = ovl_gain_apply(acc[i], volume);
}

// The next value on the 5 % grid in direction dir (+1 / -1), clamped to 0..100.
static inline int ovl_volume_step(int v, int dir)
{
    v = ovl_volume_clamp(v);
    if (dir > 0)
        v = (v / 5 + 1) * 5;
    else if (dir < 0)
        v = ((v + 4) / 5 - 1) * 5;
    return ovl_volume_clamp(v);
}

// ---- the decoder (shared with the panel) -------------------------------------------------------
// The next tab-separated field of *p into out (cut to cap-1 bytes on a whole UTF-8 character); *p
// moves past it. Stops at a tab or the end of the record.
static inline void ovl_field(const char **p, const char *end, char *out, size_t cap)
{
    const char *s = *p, *t = s;
    while (t < end && *t != '\t')
        t++;
    size_t n = (size_t)(t - s);
    if (cap == 0)
        n = 0;
    else if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80)
            n--; // s[n] starts the first character left out
    }
    if (cap) {
        memcpy(out, s, n);
        out[n] = 0;
    }
    *p = t < end ? t + 1 : t;
}

static inline int ovl_number(const char *s)
{
    int v = 0;
    if (!*s)
        return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return 0;
        if (v > 9999999)
            return 0; // nothing here is this large: not a number of ours
        v = v * 10 + (*s - '0');
    }
    return v;
}

// lists.bin into out. Returns 1 when it is a v1 feed (out filled, records past the limits skipped),
// 0 otherwise (out untouched).
static inline int ovl_lists_decode(const char *feed, ovl_lists *out)
{
    static ovl_lists next; // tens of KB: off the small worker stacks (one decoder at a time)
    if (!feed || strncmp(feed, "L\t", 2) != 0)
        return 0;
    memset(&next, 0, sizeof next);
    const char *p = feed;
    int header = 0;
    while (*p) {
        const char *end = strchr(p, '\n');
        if (!end)
            end = p + strlen(p);
        const char *q = p + 2;
        char kind = p[0], f[32];
        const int ok = end - p >= 2 && p[1] == '\t';
        p = *end ? end + 1 : end;
        if (!ok)
            continue;
        if (kind == 'L' && !header) {
            ovl_field(&q, end, f, sizeof f);
            if (ovl_number(f) != OVL_LISTS_VERSION)
                return 0;
            header = 1;
            ovl_field(&q, end, f, sizeof f);
            next.rev = ovl_number(f);
            ovl_field(&q, end, next.guild, sizeof next.guild);
            ovl_field(&q, end, next.current, sizeof next.current);
            ovl_field(&q, end, next.status, sizeof next.status);
        } else if (kind == 'V' && next.nv < OVL_MAX_CHANNELS) {
            ovl_channel *c = &next.v[next.nv++];
            ovl_field(&q, end, c->id, sizeof c->id);
            ovl_field(&q, end, f, sizeof f);
            c->users = ovl_number(f);
            ovl_field(&q, end, f, sizeof f);
            c->limit = ovl_number(f);
            ovl_field(&q, end, f, sizeof f);
            c->bitrate = ovl_number(f);
            ovl_field(&q, end, c->name, sizeof c->name);
            ovl_field(&q, end, c->who, sizeof c->who);
            if (!c->id[0])
                next.nv--; // no id: nothing to join
        } else if (kind == 'G' && next.ng < OVL_MAX_GUILDS) {
            ovl_guild *g = &next.g[next.ng++];
            ovl_field(&q, end, g->id, sizeof g->id);
            ovl_field(&q, end, g->icon, sizeof g->icon);
            ovl_field(&q, end, f, sizeof f);
            g->in_voice = ovl_number(f);
            ovl_field(&q, end, g->name, sizeof g->name);
            if (!g->id[0])
                next.ng--;
        } else if (kind == 'F' && next.nf < OVL_MAX_FRIENDS) {
            ovl_friend *x = &next.f[next.nf++];
            ovl_field(&q, end, x->user, sizeof x->user);
            ovl_field(&q, end, x->guild, sizeof x->guild);
            if (!strcmp(x->guild, "0"))
                x->guild[0] = 0;
            ovl_field(&q, end, x->channel, sizeof x->channel);
            ovl_field(&q, end, x->avatar, sizeof x->avatar);
            ovl_field(&q, end, x->name, sizeof x->name);
            ovl_field(&q, end, x->where, sizeof x->where);
            if (!x->channel[0])
                next.nf--;
        } else if (kind == 'U' && next.nm < OVL_MAX_MEMBERS) {
            ovl_member *m = &next.m[next.nm++];
            ovl_field(&q, end, m->channel, sizeof m->channel);
            ovl_field(&q, end, m->user, sizeof m->user);
            ovl_field(&q, end, m->flags, sizeof m->flags);
            ovl_field(&q, end, m->name, sizeof m->name);
            if (!m->channel[0] || !m->user[0])
                next.nm--;
        }
    }
    if (!header)
        return 0;
    memcpy(out, &next, sizeof next);
    return 1;
}
