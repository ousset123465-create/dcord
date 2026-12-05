// SPDX-License-Identifier: AGPL-3.0-or-later
// src/overlay_lists.c alone (no core): lists.bin v1 round trip and limits, the command arguments,
// the join-with-rollback machine (error, timeout, cancel, restore) and the Discord volume gain.
// Build: cc -std=gnu11 -Wall -Wextra -Werror tests/overlay_lists.c src/overlay_lists.c
#include "../src/overlay_lists.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static ovl_lists in, out; // ~19 KB each: off the stack
static char feed[OVL_LISTS_MAX + 64];

static void sample(ovl_lists *l)
{
    memset(l, 0, sizeof *l);
    l->rev = 7;
    snprintf(l->guild, sizeof l->guild, "111");
    snprintf(l->current, sizeof l->current, "222");
    snprintf(l->status, sizeof l->status, "ok");
    l->ng = 2;
    snprintf(l->g[0].id, sizeof l->g[0].id, "111");
    snprintf(l->g[0].icon, sizeof l->g[0].icon, "a_abc");
    snprintf(l->g[0].name, sizeof l->g[0].name, "Night Shift");
    l->g[0].in_voice = 3;
    snprintf(l->g[1].id, sizeof l->g[1].id, "112");
    snprintf(l->g[1].name, sizeof l->g[1].name, "Caf\xc3\xa9 \xc2\xb7 Club");
    l->nv = 2;
    snprintf(l->v[0].id, sizeof l->v[0].id, "222");
    snprintf(l->v[0].name, sizeof l->v[0].name, "General");
    snprintf(l->v[0].who, sizeof l->v[0].who, "Mira, Theo");
    l->v[0].users = 2;
    l->v[0].limit = 10;
    l->v[0].bitrate = 64000;
    snprintf(l->v[1].id, sizeof l->v[1].id, "223");
    snprintf(l->v[1].name, sizeof l->v[1].name, "Raid\tnight\nlate"); // separators become spaces
    l->nf = 2;
    snprintf(l->f[0].user, sizeof l->f[0].user, "900");
    snprintf(l->f[0].guild, sizeof l->f[0].guild, "111");
    snprintf(l->f[0].channel, sizeof l->f[0].channel, "222");
    snprintf(l->f[0].avatar, sizeof l->f[0].avatar, "900_hash");
    snprintf(l->f[0].name, sizeof l->f[0].name, "Mira");
    snprintf(l->f[0].where, sizeof l->f[0].where, "Night Shift \xc2\xb7 General");
    snprintf(l->f[1].user, sizeof l->f[1].user, "901");
    snprintf(l->f[1].channel, sizeof l->f[1].channel, "777"); // a DM call: guild ""
    snprintf(l->f[1].name, sizeof l->f[1].name, "Theo");
    snprintf(l->f[1].where, sizeof l->f[1].where, "Direct call");
    l->nm = 2;
    snprintf(l->m[0].channel, sizeof l->m[0].channel, "222");
    snprintf(l->m[0].user, sizeof l->m[0].user, "900");
    snprintf(l->m[0].flags, sizeof l->m[0].flags, "mC");
    snprintf(l->m[0].name, sizeof l->m[0].name, "Mira");
    snprintf(l->m[1].channel, sizeof l->m[1].channel, "222");
    snprintf(l->m[1].user, sizeof l->m[1].user, "902");
    snprintf(l->m[1].name, sizeof l->m[1].name, "Th\xc3\xa9o\tx"); // flags "" goes out as "-"
}

static void round_trip(void)
{
    sample(&in);
    const int n = ovl_lists_encode(feed, sizeof feed, &in);
    assert(n > 0 && n == (int)strlen(feed) && feed[n - 1] == '\n');
    assert(!strncmp(feed, "L\t1\t7\t111\t222\tok\n", 17));
    assert(strstr(feed, "V\t222\t2\t10\t64000\tGeneral\tMira, Theo\n"));
    assert(strstr(feed, "V\t223\t0\t0\t0\tRaid night late\t\n"));
    assert(strstr(feed, "G\t111\ta_abc\t3\tNight Shift\n"));
    assert(strstr(feed, "F\t901\t0\t777\t\tTheo\tDirect call\td\t\t\n")); // ovl35: kind, server, channel name
    assert(strstr(feed, "F\t900\t111\t222\t900_hash\tMira\tNight Shift \xc2\xb7 General\tg\t\t\n"));
    assert(strstr(feed, "U\t222\t900\tmC\tMira\n") && strstr(feed, "U\t222\t902\t-\tTh\xc3\xa9o x\n"));
    // Order: header, channels, their people, servers, friends.
    assert(strstr(feed, "\nV\t") < strstr(feed, "\nU\t") && strstr(feed, "\nU\t") < strstr(feed, "\nG\t") &&
           strstr(feed, "\nG\t") < strstr(feed, "\nF\t"));
    assert(ovl_lists_decode(feed, &out));
    assert(out.rev == 7 && !strcmp(out.guild, "111") && !strcmp(out.current, "222") && !strcmp(out.status, "ok"));
    assert(out.ng == 2 && out.nv == 2 && out.nf == 2);
    assert(!strcmp(out.g[0].name, "Night Shift") && out.g[0].in_voice == 3 && !strcmp(out.g[0].icon, "a_abc"));
    assert(!strcmp(out.g[1].name, "Caf\xc3\xa9 \xc2\xb7 Club"));
    assert(!strcmp(out.v[0].who, "Mira, Theo") && out.v[0].users == 2 && out.v[0].limit == 10 && out.v[0].bitrate == 64000);
    assert(!strcmp(out.v[1].name, "Raid night late") && !out.v[1].who[0]);
    assert(!strcmp(out.f[0].guild, "111") && !strcmp(out.f[0].avatar, "900_hash") && !strcmp(out.f[0].where, "Night Shift \xc2\xb7 General"));
    assert(!out.f[1].guild[0] && !strcmp(out.f[1].channel, "777")); // wire 0: a DM call
    assert(out.nm == 2 && !strcmp(out.m[0].flags, "mC") && !strcmp(out.m[1].flags, "-") && !strcmp(out.m[1].name, "Th\xc3\xa9o x"));
    // Re-encoding the decoded lists gives the same bytes (ahash is core-only and was empty).
    static char again[OVL_LISTS_MAX];
    assert(ovl_lists_encode(again, sizeof again, &out) == n && !strcmp(again, feed));

    // An empty status goes out as ok; error statuses keep their reason.
    snprintf(in.status, sizeof in.status, "error:Channel is full");
    ovl_lists_encode(feed, sizeof feed, &in);
    assert(ovl_lists_decode(feed, &out) && !strcmp(out.status, "error:Channel is full"));
}

// ovl35: the friends in voice with their kind (a hidden channel), the friends list and its total.
static void friends_records(void)
{
    sample(&in);
    in.friends = 3;
    ovl_friend *h = &in.f[in.nf++];
    memset(h, 0, sizeof *h);
    snprintf(h->user, sizeof h->user, "903");
    snprintf(h->guild, sizeof h->guild, "111");
    snprintf(h->channel, sizeof h->channel, "999"); // the core sends none; the encoder never does either
    snprintf(h->name, sizeof h->name, "Sam");
    snprintf(h->where, sizeof h->where, "Night Shift \xc2\xb7 In a voice channel");
    snprintf(h->server, sizeof h->server, "Night Shift");
    snprintf(h->chan_name, sizeof h->chan_name, "secret");
    h->kind = 'h';
    in.f[0].kind = 'g';
    snprintf(in.f[0].server, sizeof in.f[0].server, "Night Shift");
    snprintf(in.f[0].chan_name, sizeof in.f[0].chan_name, "General");
    in.np = 2;
    memset(in.p, 0, sizeof in.p[0] * 2);
    snprintf(in.p[0].user, sizeof in.p[0].user, "900");
    in.p[0].status = 'o';
    snprintf(in.p[0].flags, sizeof in.p[0].flags, "rv");
    snprintf(in.p[0].dm, sizeof in.p[0].dm, "555");
    snprintf(in.p[0].avatar, sizeof in.p[0].avatar, "900_hash");
    snprintf(in.p[0].name, sizeof in.p[0].name, "Mira");
    snprintf(in.p[0].activity, sizeof in.p[0].activity, "Playing Hades");
    snprintf(in.p[0].custom, sizeof in.p[0].custom, "brb\tdinner");
    snprintf(in.p[1].user, sizeof in.p[1].user, "904");
    in.p[1].status = 0; // anything else is offline
    snprintf(in.p[1].name, sizeof in.p[1].name, "\xe5\xb1\xb1\xe7\x94\xb0");
    const int n = ovl_lists_encode(feed, sizeof feed, &in);
    assert(n > 0 && !strncmp(feed, "L\t1\t7\t111\t222\tok\t3\n", 19));
    assert(strstr(feed, "F\t903\t111\t\t\tSam\tNight Shift \xc2\xb7 In a voice channel\th\tNight Shift\t\n")); // no id, no name
    assert(!strstr(feed, "secret") && !strstr(feed, "999"));
    assert(strstr(feed, "F\t900\t111\t222\t900_hash\tMira\tNight Shift \xc2\xb7 General\tg\tNight Shift\tGeneral\n"));
    assert(strstr(feed, "P\t900\to\trv\t555\t900_hash\tMira\tPlaying Hades\tbrb dinner\n"));
    assert(strstr(feed, "P\t904\tf\t\t0\t\t\xe5\xb1\xb1\xe7\x94\xb0\t\t\n"));
    assert(strstr(feed, "\nF\t") < strstr(feed, "\nP\t")); // the friends list last
    assert(ovl_lists_decode(feed, &out) && out.friends == 3 && out.nf == 3 && out.np == 2);
    assert(out.f[2].kind == 'h' && !out.f[2].channel[0] && !strcmp(out.f[2].guild, "111") && !strcmp(out.f[2].server, "Night Shift"));
    assert(out.f[1].kind == 'd' && out.f[0].kind == 'g' && !strcmp(out.f[0].chan_name, "General"));
    assert(out.p[0].status == 'o' && !strcmp(out.p[0].dm, "555") && !strcmp(out.p[0].custom, "brb dinner"));
    assert(out.p[1].status == 'f' && !out.p[1].dm[0] && !strcmp(out.p[1].name, "\xe5\xb1\xb1\xe7\x94\xb0"));
    // An older core's F record (six fields): the kind follows the guild; an h record without a user is dropped,
    // a g record without a channel too; a P record without a user too; a junk status is offline.
    assert(ovl_lists_decode("L\t1\t1\t5\t\tok\nF\t1\t0\t777\t\tTheo\tDirect call\nF\t2\t5\t6\t\tA\tS \xc2\xb7 C\n"
                            "F\t\t5\t\t\tX\tY\th\t\t\nF\t3\t5\t\t\tZ\tW\tg\t\t\nF\t4\t5\t77\t\tH\tW\th\tS\tC\n"
                            "P\t\to\nP\t8\tz\t\t\t\tN\t\t\n", &out));
    assert(out.friends == 0 && out.nf == 3 && out.f[0].kind == 'd' && out.f[1].kind == 'g' && out.f[2].kind == 'h' &&
           !out.f[2].channel[0] && out.np == 1 && out.p[0].status == 'f');
    // A big friends list is cut, never the rest: whole records, under the cap.
    memset(&in, 0, sizeof in);
    in.nv = 1;
    snprintf(in.v[0].id, sizeof in.v[0].id, "1");
    in.np = OVL_MAX_ROSTER;
    in.friends = 900;
    for (int i = 0; i < OVL_MAX_ROSTER; i++) {
        snprintf(in.p[i].user, sizeof in.p[i].user, "%d", 5000 + i);
        memset(in.p[i].name, 'n', 47);
        memset(in.p[i].activity, 'a', 63);
        memset(in.p[i].custom, 'c', 63);
        memset(in.p[i].avatar, 'k', 63);
    }
    const int m = ovl_lists_encode(feed, 9000, &in);
    assert(m > 0 && m < 9000 && ovl_lists_decode(feed, &out) && out.nv == 1 && out.np > 0 && out.np < OVL_MAX_ROSTER && out.friends == 900);
}

static void limits(void)
{
    // Long names are cut on whole characters: 48 bytes at most, no half "é".
    sample(&in);
    in.nv = 1;
    memset(in.v[0].name, 0, sizeof in.v[0].name);
    for (int i = 0; i < 31; i++)
        memcpy(in.v[0].name + 2 * i, "\xc3\xa9", 2); // 62 bytes of é
    ovl_lists_encode(feed, sizeof feed, &in);
    assert(ovl_lists_decode(feed, &out) && strlen(out.v[0].name) == 48);

    // Too many records: the feed stays under the cap, the header and the channels come first.
    memset(&in, 0, sizeof in);
    snprintf(in.guild, sizeof in.guild, "1");
    in.ng = OVL_MAX_GUILDS;
    in.nv = OVL_MAX_CHANNELS;
    in.nf = OVL_MAX_FRIENDS;
    for (int i = 0; i < OVL_MAX_GUILDS; i++) {
        snprintf(in.g[i].id, sizeof in.g[i].id, "%d", 1000 + i);
        memset(in.g[i].name, 'g', 63);
    }
    for (int i = 0; i < OVL_MAX_CHANNELS; i++) {
        snprintf(in.v[i].id, sizeof in.v[i].id, "%d", 2000 + i);
        memset(in.v[i].name, 'v', 63);
        memset(in.v[i].who, 'w', 71);
    }
    for (int i = 0; i < OVL_MAX_FRIENDS; i++) {
        snprintf(in.f[i].channel, sizeof in.f[i].channel, "%d", 3000 + i);
        snprintf(in.f[i].user, sizeof in.f[i].user, "%d", 4000 + i); // ovl35: a friend record needs its user
        memset(in.f[i].name, 'f', 63);
        memset(in.f[i].where, 'x', 79);
    }
    int n = ovl_lists_encode(feed, sizeof feed, &in);
    assert(n > 0 && n < OVL_LISTS_MAX && ovl_lists_decode(feed, &out));
    assert(out.nv == OVL_MAX_CHANNELS && out.ng == OVL_MAX_GUILDS && out.nf == OVL_MAX_FRIENDS); // all fit
    // U records without a channel or a user are dropped; an old panel (no U) skips them all.
    assert(ovl_lists_decode("L\t1\t1\t5\t\tok\nU\t\t9\t-\tX\nU\t8\t\t-\tY\nU\t8\t9\tm\tZ\n", &out) && out.nm == 1 &&
           !strcmp(out.m[0].name, "Z") && !strcmp(out.m[0].flags, "m"));
    n = ovl_lists_encode(feed, sizeof feed, &in); // in is unchanged: the next checks start from it
    // ovl37: 200 channels (~25.4 KB here) and the server's true count, which the panel shows as "N of M".
    in.voice_total = 230;
    n = ovl_lists_encode(feed, sizeof feed, &in);
    assert(ovl_lists_decode(feed, &out) && out.voice_total == 230 && out.nv == OVL_MAX_CHANNELS && out.friends == 0);
    assert(ovl_lists_decode("L\t1\t1\t5\t\tok\t3\n", &out) && out.friends == 3 && out.voice_total == 0); // an older core
    n = ovl_lists_encode(feed, 26000, &in); // a smaller buffer: friends, then servers go
    assert(n > 0 && n < 26000 && ovl_lists_decode(feed, &out) && out.voice_total == 230);
    assert(out.nv == OVL_MAX_CHANNELS && out.ng > 0 && out.ng < OVL_MAX_GUILDS && out.nf == 0);
    n = ovl_lists_encode(feed, 2000, &in); // smaller still: the first channels only
    assert(n > 0 && n < 2000 && ovl_lists_decode(feed, &out) && out.nv > 0 && out.nv < OVL_MAX_CHANNELS && !out.ng);
    assert(ovl_lists_encode(feed, 8, &in) == 0 && feed[0] == 0); // not even the header

    // The decoder: not a feed, wrong version, junk records, overflowing counts.
    assert(!ovl_lists_decode(NULL, &out) && !ovl_lists_decode("", &out) && !ovl_lists_decode("H\tc\n", &out));
    assert(!ovl_lists_decode("L\t2\t1\t\t\tok\n", &out));
    out.rev = 99;
    assert(!ovl_lists_decode("L\tx\n", &out) && out.rev == 99); // untouched
    assert(ovl_lists_decode("L\t1\t3\t5\t\tok\nV\nV\t\t1\nX\t1\nG\t9\t\tnope\tName\nV\t8\t-1\t2\t3\tRoom\n\nF\t1\t0\t\nL\t1\t4\n", &out));
    assert(out.rev == 3 && out.nv == 1 && out.v[0].users == 0 && out.v[0].limit == 2 && out.ng == 1 &&
           out.g[0].in_voice == 0 && out.nf == 0); // second header ignored
    static char many[OVL_LISTS_MAX * 2];
    int at = snprintf(many, sizeof many, "L\t1\t1\t\t\tok\n");
    for (int i = 0; i < OVL_MAX_CHANNELS + 8; i++)
        at += snprintf(many + at, sizeof many - (size_t)at, "V\t%d\t0\t0\t0\tRoom\t\n", i + 1);
    assert(ovl_lists_decode(many, &out) && out.nv == OVL_MAX_CHANNELS);
}

static void commands(void)
{
    char g[24], c[24];
    assert(ovl_parse_guild("123", g, sizeof g) && !strcmp(g, "123"));
    assert(ovl_parse_guild("  42 ", g, sizeof g) && !strcmp(g, "42"));
    assert(!ovl_parse_guild("", g, sizeof g) && !ovl_parse_guild("12a", g, sizeof g) && !ovl_parse_guild("1 2", g, sizeof g));
    assert(!ovl_parse_guild("123456789012345678901234", g, sizeof g)); // 24 digits
    assert(!ovl_parse_guild(NULL, g, sizeof g));
    assert(ovl_parse_join("111 222", g, sizeof g, c, sizeof c) && !strcmp(g, "111") && !strcmp(c, "222"));
    assert(ovl_parse_join("0 777", g, sizeof g, c, sizeof c) && !g[0] && !strcmp(c, "777"));
    assert(!ovl_parse_join("111", g, sizeof g, c, sizeof c) && !ovl_parse_join("111 22x", g, sizeof g, c, sizeof c));
    assert(!ovl_parse_join("111 222 333", g, sizeof g, c, sizeof c) && !ovl_parse_join("-1 2", g, sizeof g, c, sizeof c));
    // The longest command still fits cmd.bin's 47 characters.
    char cmd[64];
    assert(snprintf(cmd, sizeof cmd, "join %s %s", "12345678901234567890", "12345678901234567890") <= 47);
    // ovl37: "umute <user> <0|1>", "uvol <user> <0..200>" (the call page's per-person actions).
    int v = -1;
    assert(ovl_parse_user_value("1234567890 1", g, sizeof g, &v, 1) && !strcmp(g, "1234567890") && v == 1);
    assert(ovl_parse_user_value(" 42  0 ", g, sizeof g, &v, 1) && !strcmp(g, "42") && v == 0);
    assert(ovl_parse_user_value("42 200", g, sizeof g, &v, 200) && v == 200);
    assert(ovl_parse_user_value("42 007", g, sizeof g, &v, 200) && v == 7);
    v = -1;
    assert(!ovl_parse_user_value("42 2", g, sizeof g, &v, 1) && !ovl_parse_user_value("42 201", g, sizeof g, &v, 200));
    assert(!ovl_parse_user_value("42 -1", g, sizeof g, &v, 200) && !ovl_parse_user_value("42 1000", g, sizeof g, &v, 2000));
    assert(!ovl_parse_user_value("42", g, sizeof g, &v, 200) && !ovl_parse_user_value("4x 10", g, sizeof g, &v, 200));
    assert(!ovl_parse_user_value("42 10 3", g, sizeof g, &v, 200) && !ovl_parse_user_value("42 1a", g, sizeof g, &v, 200));
    assert(!ovl_parse_user_value("123456789012345678901234 1", g, sizeof g, &v, 1) && !ovl_parse_user_value(NULL, g, sizeof g, &v, 1));
    assert(v == -1); // refused: untouched
    assert(snprintf(cmd, sizeof cmd, "uvol %s %d", "12345678901234567890", 200) <= 47);
}

// ovl37: the Voice tab's server after a call ends.
static void shown_guild(void)
{
    char last[24] = "";
    assert(ovl_shown_guild("", "", last) == NULL);                      // nothing yet: the first server
    assert(!ovl_last_call_update(last, sizeof last, ""));                // no call
    assert(ovl_last_call_update(last, sizeof last, "900") && !strcmp(last, "900")); // a call in 900
    assert(!strcmp(ovl_shown_guild("", "900", last), "900"));
    assert(!ovl_last_call_update(last, sizeof last, "900"));             // the same server: no save
    assert(!strcmp(ovl_shown_guild("", "", last), "900"));               // left the call: still 900
    assert(!ovl_last_call_update(last, sizeof last, "") && !strcmp(last, "900")); // a DM call keeps it
    assert(!strcmp(ovl_shown_guild("111", "", last), "111"));            // the panel's own pick wins
    assert(!strcmp(ovl_shown_guild("111", "900", last), "111"));
    assert(!ovl_last_call_update(last, sizeof last, "12x") && !ovl_last_call_update(last, sizeof last, "123456789012345678901234"));
    assert(ovl_last_call_update(last, sizeof last, "777") && !strcmp(ovl_shown_guild("", "", last), "777")); // a new call's server
    assert(!ovl_last_call_update(last, sizeof last, NULL) && !strcmp(last, "777"));
}

static void join_machine(void)
{
    ovl_join j;
    memset(&j, 0, sizeof j);
    assert(ovl_join_step(&j, "connected", "1", "", 0) == OVL_ACT_NONE); // idle
    assert(ovl_join_begin(&j, "10", "20", "10", "20", 0) == 1);         // already there
    assert(ovl_join_begin(&j, "", "", "10", "2x", 0) == -1);

    // Success.
    assert(ovl_join_begin(&j, "10", "20", "10", "21", 1000) == 0 && j.phase == OVL_JOIN_WAIT);
    assert(ovl_join_step(&j, "joining", "21", "", 1200) == OVL_ACT_NONE);
    assert(ovl_join_step(&j, "securing", "21", "", 1500) == OVL_ACT_NONE);
    assert(ovl_join_step(&j, "connected", "21", "", 2000) == OVL_ACT_DONE && j.phase == OVL_JOIN_IDLE);

    // Rollback on error: the reason is voice.c's; then back in the previous channel.
    assert(ovl_join_begin(&j, "10", "20", "10", "22", 0) == 0);
    assert(ovl_join_step(&j, "error", "22", "This channel is full.", 500) == OVL_ACT_ROLLBACK);
    assert(j.phase == OVL_JOIN_ROLLBACK && !strcmp(j.why, "This channel is full.") && !strcmp(j.prev_channel, "20"));
    assert(ovl_join_step(&j, "joining", "20", "", 600) == OVL_ACT_NONE);
    assert(ovl_join_step(&j, "connected", "20", "", 900) == OVL_ACT_RESTORED && j.phase == OVL_JOIN_IDLE);
    assert(!strcmp(j.why, "This channel is full.")); // kept for the log

    // Rollback on timeout: never connected within OVL_JOIN_TIMEOUT_MS.
    assert(ovl_join_begin(&j, "10", "20", "11", "30", 0) == 0);
    assert(ovl_join_step(&j, "joining", "30", "", OVL_JOIN_TIMEOUT_MS - 1) == OVL_ACT_NONE);
    assert(ovl_join_step(&j, "connecting", "30", "", OVL_JOIN_TIMEOUT_MS) == OVL_ACT_ROLLBACK && !strcmp(j.why, "timed out"));
    // ...and the rollback itself timing out ends it (no loop).
    assert(ovl_join_step(&j, "joining", "20", "", OVL_JOIN_TIMEOUT_MS + 100) == OVL_ACT_NONE);
    assert(ovl_join_step(&j, "joining", "20", "", 2 * OVL_JOIN_TIMEOUT_MS + 1) == OVL_ACT_FAILED);
    assert(j.phase == OVL_JOIN_IDLE && !strcmp(j.why, "rejoining timed out"));

    // Rollback failing with an error.
    assert(ovl_join_begin(&j, "10", "20", "11", "31", 0) == 0);
    assert(ovl_join_step(&j, "error", "31", NULL, 10) == OVL_ACT_ROLLBACK && !strcmp(j.why, "the join failed"));
    assert(ovl_join_step(&j, "error", "20", "Lost the voice server.", 20) == OVL_ACT_FAILED && !strcmp(j.why, "Lost the voice server."));

    // No previous call: a failure has nothing to go back to.
    assert(ovl_join_begin(&j, "", "", "11", "32", 0) == 0);
    assert(ovl_join_step(&j, "error", "32", "Discord did not confirm the voice channel.", 10) == OVL_ACT_FAILED);
    assert(ovl_join_begin(&j, NULL, NULL, "", "777", 0) == 0 && !j.guild[0]); // a DM call
    assert(ovl_join_step(&j, "joining", "777", "", OVL_JOIN_TIMEOUT_MS) == OVL_ACT_FAILED && !strcmp(j.why, "timed out"));

    // The app moved the call elsewhere, or left: the overlay stops watching.
    assert(ovl_join_begin(&j, "10", "20", "11", "33", 0) == 0);
    assert(ovl_join_step(&j, "joining", "44", "", 10) == OVL_ACT_CANCELLED && j.phase == OVL_JOIN_IDLE);
    assert(ovl_join_begin(&j, "10", "20", "11", "33", 0) == 0);
    assert(ovl_join_step(&j, "idle", "", "", 10) == OVL_ACT_CANCELLED);
    // voice.c kept the old call (an unconfirmed switch): reported as back in it.
    assert(ovl_join_begin(&j, "10", "20", "11", "34", 0) == 0);
    assert(ovl_join_step(&j, "connected", "20", "", 10) == OVL_ACT_RESTORED && j.why[0]);
}

static void gain(void)
{
    // 0 % is silence, 100 % leaves every sample as it is, at the int32 accumulator's extremes too.
    const int32_t edges[] = {0, 1, -1, 32767, -32768, 1 << 20, INT32_MAX, INT32_MIN};
    for (size_t i = 0; i < sizeof edges / sizeof *edges; i++) {
        assert(ovl_gain_apply(edges[i], 0) == 0);
        assert(ovl_gain_apply(edges[i], 100) == edges[i]);
        assert(ovl_gain_apply(edges[i], 150) == edges[i]); // clamped: never a boost
        assert(ovl_gain_apply(edges[i], -5) == 0);
    }
    assert(ovl_gain_apply(INT32_MAX, 50) == INT32_MAX / 2 && ovl_gain_apply(INT32_MIN, 50) == INT32_MIN / 2);
    assert(ovl_gain_apply(30000, 25) == 7500 && ovl_gain_apply(-30000, 5) == -1500);
    int32_t block[4] = {1000, -1000, 65536, -65536};
    ovl_gain_block(block, 4, 100);
    assert(block[0] == 1000 && block[3] == -65536);
    ovl_gain_block(block, 4, 50);
    assert(block[0] == 500 && block[1] == -500 && block[2] == 32768 && block[3] == -32768);
    ovl_gain_block(block, 4, 0);
    for (int i = 0; i < 4; i++)
        assert(block[i] == 0);
    // The panel's 5 % steps.
    assert(ovl_volume_step(100, 1) == 100 && ovl_volume_step(100, -1) == 95);
    assert(ovl_volume_step(0, -1) == 0 && ovl_volume_step(0, 1) == 5);
    assert(ovl_volume_step(37, 1) == 40 && ovl_volume_step(37, -1) == 35);
    assert(ovl_volume_step(40, 1) == 45 && ovl_volume_step(40, -1) == 35 && ovl_volume_step(40, 0) == 40);
    assert(ovl_volume_step(250, -1) == 95 && ovl_volume_step(-9, 1) == 5);
    assert(ovl_volume_clamp(101) == 100 && ovl_volume_clamp(-1) == 0 && ovl_volume_clamp(55) == 55);
}

// ovl35: src/utf8_safe.h, and lists.bin always well-formed whatever the core's buffers did to a name.
static void utf8_rules(void)
{
    // Well-formed text passes byte for byte: accents, Greek, Cyrillic, CJK, Hangul, Arabic, emoji (4 bytes).
    const char *good[] = {"Caf\xc3\xa9 Cr\xc3\xa8me", "\xce\x95\xce\xbb\xce\xbb\xce\xac\xce\xb4\xce\xb1",
                          "\xd0\x9c\xd0\xbe\xd1\x81\xd0\xba\xd0\xb2\xd0\xb0", "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e",
                          "\xed\x95\x9c\xea\xb5\xad", "\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a",
                          "\xf0\x9f\x8e\xae Gamers", "e\xcc\x81 (combining)", "\xef\xbb\xbf\xe2\x80\x8b zero width"};
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) {
        char out[128], copy[128];
        assert(utf8_valid(good[i]));
        assert(utf8_copy(out, sizeof out, good[i], 127, 1) == strlen(good[i]) && !strcmp(out, good[i]));
        snprintf(copy, sizeof copy, "%s", good[i]);
        utf8_sanitize(copy);
        assert(!strcmp(copy, good[i]));
    }
    // Ill-formed: each bad byte becomes '?'; a character cut at the end is dropped.
    struct { const char *in, *out; } bad[] = {
        {"Caf\xc3", "Caf"},                         // cut after the lead byte (snprintf into char[64])
        {"\xe6\x97\xa5\xe6\x9c", "\xe6\x97\xa5"},   // a 3-byte character cut after two
        {"\xf0\x9f\x8e", ""},                       // an emoji cut after three
        {"a\x80z", "a?z"},                          // a stray continuation byte
        {"a\xc3z", "a?z"},                          // a lead byte without its continuation
        {"\xc0\xaf", "??"},                         // an overlong '/'
        {"\xed\xa0\x80x", "???x"},                  // a surrogate (CESU-8)
        {"\xf4\x90\x80\x80", "????"},               // past U+10FFFF
        {"\xff\xfe", "??"},                         // never in UTF-8
        {"Caf\xe9 x", "Caf? x"},                    // a Latin-1 byte: '?', not mojibake
        {"Caf\xe9", "Caf"},                         // ... at the very end it reads as a cut character: dropped
        {"\xc3\xa9\xc3", "\xc3\xa9"},               // good, then cut
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char out[64], copy[64];
        assert(!utf8_valid(bad[i].in));
        utf8_copy(out, sizeof out, bad[i].in, 63, 1);
        assert(!strcmp(out, bad[i].out) && utf8_valid(out));
        snprintf(copy, sizeof copy, "%s", bad[i].in);
        utf8_sanitize(copy);
        assert(!strcmp(copy, bad[i].out));
    }
    // A cap never splits a character: 5 bytes of "ééé" keep two of them.
    char small[6];
    assert(utf8_copy(small, sizeof small, "\xc3\xa9\xc3\xa9\xc3\xa9", 63, 1) == 4 && !strcmp(small, "\xc3\xa9\xc3\xa9"));
    assert(utf8_copy(small, sizeof small, "a\tb\nc\x7f", 63, 1) == 6 - 1 && !strcmp(small, "a b c")); // controls: spaces
    // The encoder: a server name the core cut inside a character (63 bytes of 2-byte Greek) goes out whole
    // characters only; a Latin-1 byte goes out as '?'. The decoder cleans an ill-formed feed the same way.
    sample(&in);
    memset(in.g[0].name, 0, sizeof in.g[0].name);
    for (int i = 0; i < 31; i++)
        memcpy(in.g[0].name + 2 * i, "\xce\xb1", 2);
    in.g[0].name[62] = '\xce'; // the half character snprintf leaves in a char[64]
    snprintf(in.g[1].name, sizeof in.g[1].name, "Caf\xe9 Club");
    in.nm = 1;
    memset(in.m[0].name, 'n', 46); // 46 bytes, then the lead byte of a 3-byte character a char[48] cut
    in.m[0].name[46] = '\xe6';
    in.m[0].name[47] = 0;
    assert(ovl_lists_encode(feed, sizeof feed, &in) > 0 && utf8_valid(feed));
    assert(ovl_lists_decode(feed, &out) && strlen(out.g[0].name) == 48 && utf8_valid(out.g[0].name));
    assert(!strcmp(out.g[1].name, "Caf? Club") && utf8_valid(out.m[0].name) && strlen(out.m[0].name) == 46);
    assert(ovl_lists_decode("L\t1\t1\t5\t\tok\nG\t9\t\t0\tCaf\xe9\xff\nV\t8\t0\t0\t0\t\xe6\x97\xa5\xe6\x9c\t\n", &out));
    assert(!strcmp(out.g[0].name, "Caf??") && !strcmp(out.v[0].name, "\xe6\x97\xa5"));
}

// ovl37: K records, the people of our call. First after the header: a full feed still carries them,
// and a big friends list or channel list cannot push them out.
static void call_records(void)
{
    memset(&in, 0, sizeof in);
    in.nk = OVL_MAX_CALL;
    for (int i = 0; i < OVL_MAX_CALL; i++) {
        ovl_caller *k = &in.k[i];
        snprintf(k->user, sizeof k->user, "%d", 1000000 + i);
        snprintf(k->flags, sizeof k->flags, "%s", i % 3 == 0 ? "mL" : i % 3 == 1 ? "dC" : "-");
        k->volume = i == 1 ? 250 : i * 2; // 250: clamped to 200
        k->muted = i % 2;
        memset(k->avatar, 'a', 63);
        memset(k->name, 'n', 47);
        snprintf(k->ahash, sizeof k->ahash, "secret"); // core only: never on the wire
    }
    in.np = OVL_MAX_ROSTER;
    for (int i = 0; i < OVL_MAX_ROSTER; i++) {
        snprintf(in.p[i].user, sizeof in.p[i].user, "%d", 5000 + i);
        memset(in.p[i].name, 'p', 47);
        memset(in.p[i].activity, 'q', 63);
        memset(in.p[i].custom, 'r', 63);
    }
    int n = ovl_lists_encode(feed, sizeof feed, &in);
    assert(n > 0 && n < OVL_LISTS_MAX && !strstr(feed, "secret") && ovl_lists_decode(feed, &out));
    assert(out.nk == OVL_MAX_CALL && out.np == OVL_MAX_ROSTER); // 99 people and 100 friends fit in 64 KB
    for (int i = 0; i < OVL_MAX_CALL; i++) {
        assert(!strcmp(out.k[i].user, in.k[i].user) && !strcmp(out.k[i].flags, in.k[i].flags));
        assert(out.k[i].volume == (i == 1 ? 200 : i * 2) && out.k[i].muted == i % 2);
        assert(strlen(out.k[i].avatar) == 63 && strlen(out.k[i].name) == 47 && !out.k[i].ahash[0]);
    }
    n = ovl_lists_encode(feed, 16000, &in); // tight (99 people take ~13.4 KB): the call stays whole, the friends list is what goes
    assert(n > 0 && n < 16000 && ovl_lists_decode(feed, &out) && out.nk == OVL_MAX_CALL && out.np < OVL_MAX_ROSTER);
    // Decoder: no user dropped, no volume reads 100 (an older writer), junk muted reads 0, over the cap ignored.
    assert(ovl_lists_decode("L\t1\t1\t\t\tok\nK\t\t-\t50\t1\t\tX\nK\t7\tm\t\tx\tav\tSeven\n", &out) && out.nk == 1 &&
           out.k[0].volume == 100 && !out.k[0].muted && !strcmp(out.k[0].name, "Seven") && !strcmp(out.k[0].avatar, "av"));
    static char many[OVL_LISTS_MAX * 2];
    int at = snprintf(many, sizeof many, "L\t1\t1\t\t\tok\n");
    for (int i = 0; i < OVL_MAX_CALL + 5; i++)
        at += snprintf(many + at, sizeof many - (size_t)at, "K\t%d\t-\t100\t0\t\tP\n", i + 1);
    assert(ovl_lists_decode(many, &out) && out.nk == OVL_MAX_CALL);
    // An older panel's view (no K): the channels and servers after them still decode.
    assert(ovl_lists_decode("L\t1\t1\t5\t\tok\nK\t7\t-\t100\t0\t\tSeven\nV\t8\t0\t0\t0\tRoom\t\n", &out) && out.nv == 1 && out.nk == 1);
}

// ovl38: the line's talk field (everyone heard in the call, with a level).
static void talk_field(void)
{
    // Levels from a frame's peak: 1 heard (silence too), then about one step per 10 dB.
    assert(ovl_talk_level(0) == 1 && ovl_talk_level(255) == 1 && ovl_talk_level(256) == 2 && ovl_talk_level(1024) == 3);
    assert(ovl_talk_level(4096) == 4 && ovl_talk_level(11999) == 4 && ovl_talk_level(12000) == 5 && ovl_talk_level(32768) == 5);
    ovl_talker in[20], out[OVL_TALK_MAX];
    memset(in, 0, sizeof in);
    for (int i = 0; i < 20; i++) {
        snprintf(in[i].user, sizeof in[i].user, "%d", 100000000 + i);
        in[i].level = i % 7; // 0 and 6 are clamped to 1 and 5
    }
    char f[OVL_TALK_MAX * 26];
    const int len = ovl_talk_encode(f, sizeof f, in, 20);
    assert(len == (int)strlen(f) && !strncmp(f, "100000000.1,100000001.1,100000002.2,", 36));
    assert(ovl_talk_decode(f, out, OVL_TALK_MAX) == OVL_TALK_MAX); // at most 16 on the wire
    assert(!strcmp(out[6].user, "100000006") && out[6].level == 5 && out[0].level == 1 && out[3].level == 3);
    // A short buffer: whole entries only.
    char small[24];
    assert(ovl_talk_encode(small, sizeof small, in, 20) == 23 && !strcmp(small, "100000000.1,100000001.1"));
    // Bad ids are not sent; bad entries are skipped on reading.
    ovl_talker bad[2] = {{"12a", 3}, {"77", 2}};
    assert(ovl_talk_encode(f, sizeof f, bad, 2) == 4 && !strcmp(f, "77.2"));
    assert(ovl_talk_decode("5.3,x.2,6.9,7.,8.22,123456789012345678901234.1,,9.5", out, OVL_TALK_MAX) == 2);
    assert(!strcmp(out[0].user, "5") && out[0].level == 3 && !strcmp(out[1].user, "9") && out[1].level == 5);
    assert(ovl_talk_decode("", out, OVL_TALK_MAX) == 0 && ovl_talk_decode(NULL, out, OVL_TALK_MAX) == 0);
    assert(ovl_talk_encode(f, sizeof f, in, 0) == 0 && f[0] == 0);
}

int main(void)
{
    talk_field();
    call_records();
    shown_guild();
    round_trip();
    friends_records();
    utf8_rules();
    limits();
    commands();
    join_machine();
    gain();
    puts("overlay lists: ovl38 talk field (levels, 16 at most, whole entries, bad ones skipped), K records (99 people, volume, muted for me), lists.bin v1 round trip and limits, commands, join rollback (error, timeout, "
         "cancel, restore) and Discord volume gain 0/100 passed");
    return 0;
}
