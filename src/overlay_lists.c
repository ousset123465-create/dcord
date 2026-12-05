// SPDX-License-Identifier: AGPL-3.0-or-later
// lists.bin v1 (with ovl35's U and P records, ovl37's K records), the overlay's join-with-rollback and its command arguments (overlay_lists.h).
// Pure C: no other part of the core, so tests/overlay_lists.c builds it alone.
#include "overlay_lists.h"
#include "utf8_safe.h"

#include <stdio.h>
#include <string.h>

// At most n bytes of src (whole UTF-8 characters) at out[at]; control characters become spaces.
// Returns the new length, or -1 when it does not fit in cap (one byte kept for the NUL).
// ovl35: always well-formed UTF-8 (src/utf8_safe.h): a character the core's own buffers cut in
// half is dropped, any other ill-formed byte becomes '?'.
static int put_text(char *out, int cap, int at, const char *src, int n)
{
    if (at < 0 || n < 0)
        return -1;
    char field[512]; // n is at most 200 here
    const int len = (int)utf8_copy(field, sizeof field, src, (size_t)n, 1);
    if (at + len >= cap)
        return -1;
    memcpy(out + at, field, (size_t)len);
    at += len;
    out[at] = 0;
    return at;
}

static int put_char(char *out, int cap, int at, char c)
{
    if (at < 0 || at + 1 >= cap)
        return -1;
    out[at++] = c;
    out[at] = 0;
    return at;
}

// A record's kind and its tab at the start of out.
static int put_kind(char *out, int cap, char kind)
{
    return put_char(out, cap, put_char(out, cap, 0, kind), '	');
}

static int put_int(char *out, int cap, int at, int v)
{
    char n[16];
    snprintf(n, sizeof n, "%d", v < 0 ? 0 : v);
    return put_text(out, cap, at, n, 15);
}

// A record built in one[] goes after out[at] when it fits whole (with its newline). Once one does
// not fit, *full stops the rest: the order of the records is their priority.
static int append(char *out, int cap, int at, const char *one, int n, int *full)
{
    if (*full || n < 0 || at + n + 1 >= cap) {
        *full = 1;
        return at; // dropped whole, and everything after it
    }
    memcpy(out + at, one, (size_t)n);
    out[at + n] = '\n';
    out[at + n + 1] = 0;
    return at + n + 1;
}

int ovl_lists_encode(char *out, int cap, const ovl_lists *l)
{
    if (cap > OVL_LISTS_MAX)
        cap = OVL_LISTS_MAX;
    if (cap <= 0)
        return 0;
    out[0] = 0;
    char one[1024]; // ovl37: an F record with long names is ~600 bytes
    const int oc = (int)sizeof one;
    int n = put_kind(one, oc, 'L');
    n = put_int(one, oc, n, OVL_LISTS_VERSION);
    n = put_char(one, oc, n, '\t');
    n = put_int(one, oc, n, l->rev);
    n = put_char(one, oc, n, '\t');
    n = put_text(one, oc, n, l->guild, 23);
    n = put_char(one, oc, n, '\t');
    n = put_text(one, oc, n, l->current, 23);
    n = put_char(one, oc, n, '\t');
    n = put_text(one, oc, n, l->status[0] ? l->status : "ok", 63);
    if (l->friends > 0 || l->voice_total > 0) { // ovl35: how many friends there are (the P records may stop short)
        n = put_char(one, oc, n, '\t');
        n = put_int(one, oc, n, l->friends);
    }
    if (l->voice_total > 0) { // ovl37: how many voice channels the server has (the V records may stop short)
        n = put_char(one, oc, n, '\t');
        n = put_int(one, oc, n, l->voice_total);
    }
    int full = 0;
    int at = append(out, cap, 0, one, n, &full);
    if (full) {
        out[0] = 0;
        return 0; // not even the header
    }
    // ovl37: our call's people, first after the header (what the call page lists).
    for (int i = 0; !full && i < l->nk && i < OVL_MAX_CALL; i++) {
        const ovl_caller *k = &l->k[i];
        n = put_kind(one, oc, 'K');
        n = put_text(one, oc, n, k->user, 23);
        n = put_char(one, oc, n, '	');
        n = put_text(one, oc, n, k->flags[0] ? k->flags : "-", 3);
        n = put_char(one, oc, n, '	');
        n = put_int(one, oc, n, k->volume < 0 ? 0 : k->volume > 200 ? 200 : k->volume);
        n = put_char(one, oc, n, '	');
        n = put_char(one, oc, n, k->muted ? '1' : '0');
        n = put_char(one, oc, n, '	');
        n = put_text(one, oc, n, k->avatar, 63);
        n = put_char(one, oc, n, '	');
        n = put_text(one, oc, n, k->name, 47);
        at = append(out, cap, at, one, n, &full);
    }
    for (int i = 0; !full && i < l->nv && i < OVL_MAX_CHANNELS; i++) {
        const ovl_channel *c = &l->v[i];
        n = put_kind(one, oc, 'V');
        n = put_text(one, oc, n, c->id, 23);
        n = put_char(one, oc, n, '\t');
        n = put_int(one, oc, n, c->users);
        n = put_char(one, oc, n, '\t');
        n = put_int(one, oc, n, c->limit);
        n = put_char(one, oc, n, '\t');
        n = put_int(one, oc, n, c->bitrate);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, c->name, 48);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, c->who, 64);
        at = append(out, cap, at, one, n, &full);
    }
    // The people in them (ovl35): after the channels, before the servers.
    for (int i = 0; !full && i < l->nm && i < OVL_MAX_MEMBERS; i++) {
        const ovl_member *m = &l->m[i];
        n = put_kind(one, oc, 'U');
        n = put_text(one, oc, n, m->channel, 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, m->user, 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, m->flags[0] ? m->flags : "-", 3);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, m->name, 47);
        at = append(out, cap, at, one, n, &full);
    }
    for (int i = 0; !full && i < l->ng && i < OVL_MAX_GUILDS; i++) {
        const ovl_guild *g = &l->g[i];
        n = put_kind(one, oc, 'G');
        n = put_text(one, oc, n, g->id, 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, g->icon, 39);
        n = put_char(one, oc, n, '\t');
        n = put_int(one, oc, n, g->in_voice);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, g->name, 48);
        at = append(out, cap, at, one, n, &full);
    }
    for (int i = 0; !full && i < l->nf && i < OVL_MAX_FRIENDS; i++) {
        const ovl_friend *f = &l->f[i];
        const char kind = f->kind == 'g' || f->kind == 'd' || f->kind == 'h' ? f->kind : f->guild[0] ? 'g' : 'd';
        n = put_kind(one, oc, 'F');
        n = put_text(one, oc, n, f->user, 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, f->guild[0] ? f->guild : "0", 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, kind == 'h' ? "" : f->channel, 23); // a hidden channel's id never goes out
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, f->avatar, 63);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, f->name, 48);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, f->where, 164);
        // ovl35: the kind, the server and the channel's name (older panels stop reading at where).
        const char kinds[2] = {kind, 0};
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, kinds, 1);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, f->server, 200);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, kind == 'h' ? "" : f->chan_name, 200); // a hidden channel's name never goes out
        at = append(out, cap, at, one, n, &full);
    }
    // The friends list (ovl35): last, so a big one is what gets cut, never the rest.
    for (int i = 0; !full && i < l->np && i < OVL_MAX_ROSTER; i++) {
        const ovl_person *p = &l->p[i];
        const char status[2] = {p->status == 'o' || p->status == 'i' || p->status == 'd' ? p->status : 'f', 0};
        n = put_kind(one, oc, 'P');
        n = put_text(one, oc, n, p->user, 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, status, 1);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, p->flags, 7);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, p->dm[0] ? p->dm : "0", 23);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, p->avatar, 63);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, p->name, 47);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, p->activity, 63);
        n = put_char(one, oc, n, '\t');
        n = put_text(one, oc, n, p->custom, 63);
        at = append(out, cap, at, one, n, &full);
    }
    return at;
}

// A Discord id: 1..23 digits.
static int is_id(const char *s, size_t n)
{
    if (n == 0 || n > 23)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

// The next space-separated word of *p: its start and length; *p moves past it.
static size_t word(const char **p, const char **start)
{
    while (**p == ' ')
        (*p)++;
    *start = *p;
    while (**p && **p != ' ')
        (*p)++;
    return (size_t)(*p - *start);
}

int ovl_parse_guild(const char *args, char *guild, size_t cap)
{
    const char *p = args ? args : "", *w, *extra;
    const size_t n = word(&p, &w);
    if (!is_id(w, n) || n >= cap || word(&p, &extra) != 0)
        return 0;
    memcpy(guild, w, n);
    guild[n] = 0;
    return 1;
}

int ovl_parse_join(const char *args, char *guild, size_t gcap, char *channel, size_t ccap)
{
    const char *p = args ? args : "", *g, *c, *extra;
    const size_t gn = word(&p, &g), cn = word(&p, &c);
    if (!is_id(g, gn) || !is_id(c, cn) || gn >= gcap || cn >= ccap || word(&p, &extra) != 0)
        return 0;
    const int dm = gn == 1 && g[0] == '0';
    memcpy(guild, g, dm ? 0 : gn);
    guild[dm ? 0 : gn] = 0;
    memcpy(channel, c, cn);
    channel[cn] = 0;
    return 1;
}

int ovl_parse_user_value(const char *args, char *user, size_t cap, int *value, int max)
{
    const char *p = args ? args : "", *u, *v, *extra;
    const size_t un = word(&p, &u), vn = word(&p, &v);
    if (!is_id(u, un) || un >= cap || vn == 0 || vn > 3 || word(&p, &extra) != 0)
        return 0;
    int n = 0;
    for (size_t i = 0; i < vn; i++) {
        if (v[i] < '0' || v[i] > '9')
            return 0;
        n = n * 10 + (v[i] - '0');
    }
    if (n > max)
        return 0;
    memcpy(user, u, un);
    user[un] = 0;
    *value = n;
    return 1;
}

const char *ovl_shown_guild(const char *picked, const char *call_guild, const char *last_call)
{
    if (picked && picked[0])
        return picked;
    if (call_guild && call_guild[0])
        return call_guild;
    return last_call && last_call[0] ? last_call : NULL;
}

int ovl_last_call_update(char *last_call, size_t cap, const char *call_guild)
{
    if (!call_guild || !call_guild[0] || !is_id(call_guild, strlen(call_guild)) || strlen(call_guild) >= cap ||
        strcmp(last_call, call_guild) == 0)
        return 0; // a DM call, no call, or the same server: it stays
    memcpy(last_call, call_guild, strlen(call_guild) + 1);
    return 1;
}

static void copy(char *out, size_t cap, const char *s)
{
    snprintf(out, cap, "%s", s ? s : "");
}

int ovl_join_begin(ovl_join *j, const char *prev_guild, const char *prev_channel, const char *guild,
                   const char *channel, uint64_t now_ms)
{
    if (!channel || !is_id(channel, strlen(channel)))
        return -1;
    if (prev_channel && strcmp(prev_channel, channel) == 0)
        return 1; // already there (a rollback in flight is left as it is)
    memset(j, 0, sizeof *j);
    copy(j->guild, sizeof j->guild, guild);
    copy(j->channel, sizeof j->channel, channel);
    copy(j->prev_guild, sizeof j->prev_guild, prev_guild);
    copy(j->prev_channel, sizeof j->prev_channel, prev_channel);
    j->deadline = now_ms + OVL_JOIN_TIMEOUT_MS;
    j->phase = OVL_JOIN_WAIT;
    return 0;
}

ovl_join_action ovl_join_step(ovl_join *j, const char *state, const char *channel, const char *error,
                              uint64_t now_ms)
{
    if (j->phase == OVL_JOIN_IDLE)
        return OVL_ACT_NONE;
    state = state ? state : "";
    channel = channel ? channel : "";
    const char *want = j->phase == OVL_JOIN_WAIT ? j->channel : j->prev_channel;
    const int there = strcmp(channel, want) == 0;
    if (there && strcmp(state, "connected") == 0) {
        const ovl_join_action done = j->phase == OVL_JOIN_WAIT ? OVL_ACT_DONE : OVL_ACT_RESTORED;
        j->phase = OVL_JOIN_IDLE;
        return done;
    }
    const int failed = strcmp(state, "error") == 0;
    // voice.c's own fallback for a switch Discord never confirmed: still in the previous call.
    if (j->phase == OVL_JOIN_WAIT && j->prev_channel[0] && strcmp(channel, j->prev_channel) == 0 &&
        strcmp(state, "connected") == 0) {
        copy(j->why, sizeof j->why, "Discord did not confirm the switch");
        j->phase = OVL_JOIN_IDLE;
        return OVL_ACT_RESTORED;
    }
    // Another call (the app joined elsewhere), or left meanwhile (voice_leave clears the channel):
    // no longer ours to watch. An error is ours whatever channel it names.
    if (!failed && !there) {
        j->phase = OVL_JOIN_IDLE;
        return OVL_ACT_CANCELLED;
    }
    if (!failed && now_ms < j->deadline)
        return OVL_ACT_NONE; // joining, connecting, securing
    if (j->phase == OVL_JOIN_WAIT) {
        copy(j->why, sizeof j->why, failed ? (error && error[0] ? error : "the join failed") : "timed out");
        if (j->prev_channel[0]) {
            j->phase = OVL_JOIN_ROLLBACK;
            j->deadline = now_ms + OVL_JOIN_TIMEOUT_MS;
            return OVL_ACT_ROLLBACK;
        }
    } else
        copy(j->why, sizeof j->why,
             failed ? (error && error[0] ? error : "rejoining failed") : "rejoining timed out");
    j->phase = OVL_JOIN_IDLE;
    return OVL_ACT_FAILED;
}
