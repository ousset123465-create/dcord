// SPDX-License-Identifier: AGPL-3.0-or-later
// The in-game overlay's Voice tab (docs/OVERLAY-CHANNELS.md): lists.bin v1, the join-with-rollback
// state machine and the Discord-only volume gain. Pure C, no dependency on the rest of the core, so
// tests/overlay_lists.c builds it alone. The decoder and the gain are inline here: the overlay panel
// (C++, overlay/src/app/discord_app.inc) and voice_audio.c share them without a new link dependency.
//
// lists.bin v1: tab-separated records, each ended by a newline, at most OVL_LISTS_MAX bytes. Text
// fields have control characters (tab, newline) replaced by spaces and are cut on whole UTF-8
// characters. Unknown record kinds are skipped by the decoder (later versions may add some).
//   L <v=1> <rev> <guild_id> <current_channel_id> <status> <friends> <voice_total>   header, first, one
//       status: "ok", "joining", or "error:<why>" (a join failed; shown for a few seconds)
//       friends (ovl35, optional): how many friends the account has (the P records may be fewer)
//       voice_total (ovl37, optional): how many voice channels guild_id has; when the V records are
//       fewer (over OVL_MAX_CHANNELS, or cut for space) the panel says "N of M", never a silent cut
//   V <id> <users> <limit> <bitrate> <name> <who>                  voice channels of guild_id, in order
//       limit 0: no limit; who: the names of the people in it, comma-separated, "" when empty
//   G <id> <icon_hash> <in_voice> <name>                           servers, in the account's order
//   F <user_id> <guild_id|0> <channel_id> <avatar_key> <name> <where> <kind> <server> <channel_name>
//       friends in voice. kind (ovl35, optional): g a server channel we can see, d a DM call (guild 0),
//       h a channel this account cannot see: channel "" and where "In a voice channel" (or
//       "<server> · In a voice channel"), not joinable. Older panels drop h (no channel) and read the
//       first six fields only.
//   U <channel_id> <user_id> <flags> <name>                        ovl35: who is in each V channel, in the
//       channel's join order. flags: m muted, d deafened, - neither; then L Go Live, C camera (optional)
//   K <user_id> <flags> <volume> <muted_for_me> <avatar_key> <name>   ovl37: everyone in our call but us,
//       in the call's join order (the core's text line carries eight at most). flags as U; volume 0..200
//       (this console's playback of them, user_audio.h; 100 as received), muted_for_me 0 or 1. Only while
//       in a call. Talking is not here (it changes several times a second): the text line has it (ovl38: its
//       talk field, below, for everyone in the call).
//   P <user_id> <status> <flags> <dm_channel|0> <avatar_key> <name> <activity> <custom>   ovl35: every
//       friend, in the Friends tab's order (the core sorts: online and recently messaged first, then the
//       rest online, then offline). status: o online, i idle, d do not disturb, f offline. flags: r a
//       recent DM, c a call going on in our DM, v in voice somewhere (an F record says where).
// The encoder writes L, then K, V, U, G, F and P records while they fit: when space runs out the
// friends list goes first, then the friends in voice, the servers, the people, the channels, never the
// header or our own call. Older panels skip U, K and P (unknown kinds).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "utf8_safe.h" // ovl35: every decoded field is well-formed UTF-8

#define OVL_LISTS_VERSION 1
// Bytes of lists.bin. The overlay worker's read limit IS this constant (worker.cpp lists_limit), so the
// writer and the reader cannot disagree (12288 before ovl35, 32768 before ovl37).
#define OVL_LISTS_MAX 65536
#define OVL_MAX_GUILDS 24
#define OVL_MAX_CHANNELS 200 // the shown server's voice channels, in Discord's order (32 before ovl35, 48 in ovl35-36)
#define OVL_MAX_MEMBERS 160  // U records: the people in them (96 before ovl37)
#define OVL_MAX_FRIENDS 32  // F records: friends in voice (12 before ovl35)
#define OVL_MAX_ROSTER 100  // P records: the friends list
#define OVL_MAX_CALL 99     // K records: the people in our call (ovl37; the text line has eight)
#define OVL_RECENT_DAYS 14  // a DM with a message this recent is "recently contacted"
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
    char name[64], where[168];             // ovl37: where 168 (was 80): "<server> · <channel>" whole
    char kind;                             // 'g', 'd' or 'h' (0 from an older core: g or d by guild)
    // "" when not known (a DM call, a hidden channel). ovl37: 208 bytes (was 64, 48 on the wire), so
    // Discord's longest names (100 characters) reach the Activity tab whole, unless 3- or 4-byte ones.
    char server[208], chan_name[208];
} ovl_friend;

// One person in our call (K, ovl37).
typedef struct {
    char user[24];
    char flags[4];  // as ovl_member's
    int volume;     // 0..200 %, this console's playback of them
    int muted;      // muted for me
    char avatar[64];
    char ahash[40]; // core only (not on the wire): the avatar hash
    char name[48];
} ovl_caller;

// One friend in the friends list (P).
typedef struct {
    char user[24];
    char status;    // 'o', 'i', 'd' or 'f'
    char flags[8];  // any of r, c, v
    char dm[24];    // the one-to-one DM's channel, "" when there is none yet
    char avatar[64];
    char ahash[40]; // core only (not on the wire): the avatar hash
    char name[48], activity[64], custom[64];
} ovl_person;

typedef struct {
    int rev;
    char guild[24], current[24], status[72];
    int friends; // every friend of the account (the roster below may hold fewer)
    int voice_total; // ovl37: every voice channel of guild (the V records may hold fewer); 0 unknown
    ovl_guild g[OVL_MAX_GUILDS];
    int ng;
    ovl_channel v[OVL_MAX_CHANNELS];
    int nv;
    ovl_friend f[OVL_MAX_FRIENDS];
    int nf;
    ovl_member m[OVL_MAX_MEMBERS];
    int nm;
    ovl_person p[OVL_MAX_ROSTER];
    int np;
    ovl_caller k[OVL_MAX_CALL]; // ovl37: our call (empty when not in one)
    int nk;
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
// ovl37, the call page's per-person actions: "umute <user> <0|1>" and "uvol <user> <0..200>" (this
// console's playback of that person, user_audio.h). args is what follows the word: 1 and the user and the
// value when it is one id and one number in 0..max, 0 otherwise.
int ovl_parse_user_value(const char *args, char *user, size_t cap, int *value, int max);

// ---- ovl37: the server the Voice tab shows ----------------------------------------------------------
// The one the panel picked ("guild <id>"), else the call's, else the server of the last call we were
// in (kept across leaving the call and across a restart of the core), else NULL (the first server).
const char *ovl_shown_guild(const char *picked, const char *call_guild, const char *last_call);
// A call's server seen (call_guild, "" for a DM call or no call): last_call follows it. Returns 1 when
// it changed (save it, and the panel's own pick gives way to the new call's server), else 0.
int ovl_last_call_update(char *last_call, size_t cap, const char *call_guild);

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

// ---- ovl38: who is speaking, per user (the text line's optional 14th field, "talk") ------------------
// The line's people field carries eight people with a t flag; this field carries EVERYONE heard in the
// call in the last 300 ms (voice_audio.c vau_speaking_levels: a decoded frame from them, SPEAK_MS), with a
// loudness level, so the call page can mark any row (all of them come from lists.bin K records):
//   <user_id>.<level>,<user_id>.<level>,...   at most OVL_TALK_MAX, in the engine's order; "" nobody.
//   level 1..OVL_TALK_LEVELS from the peak of their last decoded 20 ms frame (ovl_talk_level): 1 heard
//   (silence frames too), up to 5 loud. Older panels ignore the field (they read 13 fields).
// Us (self) is not in it: the line's me field and the talking card already cover our own mic.
#define OVL_TALK_MAX 16
#define OVL_TALK_LEVELS 5
typedef struct {
    char user[24];
    int level; // 1..OVL_TALK_LEVELS
} ovl_talker;

// The level of a decoded frame's peak (0..32768): about one step per 10 dB above -42 dBFS.
static inline int ovl_talk_level(int peak)
{
    static const int steps[OVL_TALK_LEVELS - 1] = {256, 1024, 4096, 12000}; // -42, -30, -18, -8.7 dBFS
    int level = 1;
    for (int i = 0; i < OVL_TALK_LEVELS - 1; i++)
        level += peak >= steps[i];
    return level;
}

static inline int ovl_talk_id(const char *s, size_t n)
{
    if (n == 0 || n > 23)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

// The field for n talkers into out (cap bytes, NUL-terminated); whole entries only. Returns its length.
static inline int ovl_talk_encode(char *out, int cap, const ovl_talker *t, int n)
{
    int at = 0;
    if (cap <= 0)
        return 0;
    out[0] = 0;
    for (int i = 0, kept = 0; i < n && kept < OVL_TALK_MAX; i++) {
        const size_t un = strlen(t[i].user);
        if (!ovl_talk_id(t[i].user, un))
            continue;
        const int level = t[i].level < 1 ? 1 : t[i].level > OVL_TALK_LEVELS ? OVL_TALK_LEVELS : t[i].level;
        const int need = (kept ? 1 : 0) + (int)un + 2;
        if (at + need >= cap)
            break;
        if (kept)
            out[at++] = ',';
        memcpy(out + at, t[i].user, un);
        at += (int)un;
        out[at++] = '.';
        out[at++] = (char)('0' + level);
        out[at] = 0;
        kept++;
    }
    return at;
}

// The field into out (at most max); malformed entries are skipped. Returns how many.
static inline int ovl_talk_decode(const char *field, ovl_talker *out, int max)
{
    int n = 0;
    const char *p = field ? field : "";
    while (*p && n < max) {
        const char *e = strchr(p, ',');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        const char *dot = (const char *)memchr(p, '.', len);
        if (dot && ovl_talk_id(p, (size_t)(dot - p)) && (size_t)(dot - p) + 2 == len && dot[1] >= '1' &&
            dot[1] <= '0' + OVL_TALK_LEVELS) {
            memcpy(out[n].user, p, (size_t)(dot - p));
            out[n].user[dot - p] = 0;
            out[n].level = dot[1] - '0';
            n++;
        }
        p += len;
        if (*p == ',')
            p++;
    }
    return n;
}

// ---- the decoder (shared with the panel)-------------------------------------------------------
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
        utf8_sanitize(out); // ovl35: a damaged or older feed never reaches a label ill-formed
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
            ovl_field(&q, end, f, sizeof f);
            next.friends = ovl_number(f); // 0 from an older core
            ovl_field(&q, end, f, sizeof f);
            next.voice_total = ovl_number(f); // ovl37; 0 from an older core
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
            ovl_field(&q, end, f, sizeof f);
            x->kind = f[0] == 'g' || f[0] == 'd' || f[0] == 'h' ? f[0] : x->guild[0] ? 'g' : 'd';
            ovl_field(&q, end, x->server, sizeof x->server);
            ovl_field(&q, end, x->chan_name, sizeof x->chan_name);
            if (x->kind == 'h')
                x->channel[0] = 0; // never joinable, whatever came
            if (!x->user[0] || (!x->channel[0] && x->kind != 'h'))
                next.nf--;
        } else if (kind == 'U' && next.nm < OVL_MAX_MEMBERS) {
            ovl_member *m = &next.m[next.nm++];
            ovl_field(&q, end, m->channel, sizeof m->channel);
            ovl_field(&q, end, m->user, sizeof m->user);
            ovl_field(&q, end, m->flags, sizeof m->flags);
            ovl_field(&q, end, m->name, sizeof m->name);
            if (!m->channel[0] || !m->user[0])
                next.nm--;
        } else if (kind == 'K' && next.nk < OVL_MAX_CALL) {
            ovl_caller *x = &next.k[next.nk++];
            ovl_field(&q, end, x->user, sizeof x->user);
            ovl_field(&q, end, x->flags, sizeof x->flags);
            ovl_field(&q, end, f, sizeof f);
            x->volume = f[0] ? ovl_number(f) : 100;
            if (x->volume > 200)
                x->volume = 200;
            ovl_field(&q, end, f, sizeof f);
            x->muted = f[0] == '1';
            ovl_field(&q, end, x->avatar, sizeof x->avatar);
            ovl_field(&q, end, x->name, sizeof x->name);
            if (!x->user[0])
                next.nk--;
        } else if (kind == 'P' && next.np < OVL_MAX_ROSTER) {
            ovl_person *x = &next.p[next.np++];
            ovl_field(&q, end, x->user, sizeof x->user);
            ovl_field(&q, end, f, sizeof f);
            x->status = f[0] == 'o' || f[0] == 'i' || f[0] == 'd' ? f[0] : 'f';
            ovl_field(&q, end, x->flags, sizeof x->flags);
            ovl_field(&q, end, x->dm, sizeof x->dm);
            if (!strcmp(x->dm, "0"))
                x->dm[0] = 0;
            ovl_field(&q, end, x->avatar, sizeof x->avatar);
            ovl_field(&q, end, x->name, sizeof x->name);
            ovl_field(&q, end, x->activity, sizeof x->activity);
            ovl_field(&q, end, x->custom, sizeof x->custom);
            if (!x->user[0])
                next.np--;
        }
    }
    if (!header)
        return 0;
    memcpy(out, &next, sizeof next);
    return 1;
}
