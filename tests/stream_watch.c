// SPDX-License-Identifier: AGPL-3.0-or-later
// Watching a Go Live (src/stream_watch.h): create / watch / unsubscribe, and nothing received with
// video_mode 0 or the app off the screen. gcc -std=gnu11 -Isrc tests/stream_watch.c
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "stream_watch.h"
#include "video_policy.h"

#define G "111"
#define C "222"
#define ME "900"
#define THEM "333333333333333333"
static const char key[] = "guild:" G ":" C ":" THEM;

static int tick(stream_watch *w, int allowed, int64_t now) { return sw_tick(w, allowed, G, C, ME, now); }

int main(void)
{
    assert(!sw_screen_user(THEM) && !strcmp(sw_screen_user("0" THEM), THEM));
    assert(!sw_screen_user("0") && !sw_screen_user("001") && !sw_screen_user("") && !sw_screen_user(NULL));

    stream_watch w = {0};
    assert(tick(&w, 1, 0) == 0 && w.state == SW_IDLE); // nobody looks: nothing asked

    // The viewer opens: op 20, then both halves of the answer (either order) open the connection.
    sw_view(&w, THEM, 1000);
    assert(tick(&w, 1, 1000) == SW_DO_WATCH && w.state == SW_ASKED && !strcmp(w.key, key));
    assert(tick(&w, 1, 1100) == 0); // asked once
    assert(sw_mine(&w, key) && !sw_mine(&w, "guild:1:2:3"));
    assert(sw_on_server(&w, NULL, "t", 1200) == 0); // no server yet
    assert(sw_on_server(&w, "eu.discord.media:443", "tok", 1200) == 0 && w.state == SW_ASKED);
    assert(sw_on_create(&w, "777", 1300) == SW_DO_CONNECT && w.state == SW_LIVE);
    assert(sw_on_create(&w, "777", 1310) == 0); // the same create again: no second connection
    puts("stream watch: idle -> op 20 -> create + server in either order -> one connection passed");

    // Kept while looked at; moved to another server; left 2.5 s after the last look, once.
    for (int64_t t = 1400; t < 9000; t += 200) {
        sw_view(&w, THEM, t);
        assert(tick(&w, 1, t) == 0);
    }
    assert(sw_on_server(&w, "us.discord.media:443", "tok2", 9000) == SW_DO_CONNECT && w.state == SW_LIVE);
    assert(sw_on_server(&w, "us.discord.media:443", "tok2", 9001) == 0); // repeated (the streamer paused)
    assert(tick(&w, 1, 8800 + SW_VIEW_MS) == 0);
    assert(tick(&w, 1, 8801 + SW_VIEW_MS + 200) == SW_DO_LEAVE && w.state == SW_IDLE && !strcmp(w.old_key, key));
    assert(!w.endpoint[0] && !w.token[0] && tick(&w, 1, 20000) == 0);
    puts("stream watch: kept while viewed, server move reconnects, closed viewer unsubscribes once (op 19) passed");

    // video_mode 0 or the app not on screen: never asked for, and dropped at once when it happens.
    for (int bg = 0; bg < 2; bg++) {
        vfocus_core focus = {0};
        int mode = VMODE_FULL;
        memset(&w, 0, sizeof w);
#define ALLOWED (mode != VMODE_OFF && vfocus_core_allowed(&focus))
        int64_t t = 100000;
        sw_view(&w, THEM, t);
        assert(tick(&w, ALLOWED, t) == 0 && w.watches == 0); // before any focus beat
        vfocus_core_beat(&focus, 1, t);
        assert(tick(&w, ALLOWED, t) == SW_DO_WATCH);
        sw_on_create(&w, "777", t);
        assert(sw_on_server(&w, "e", "t", t) == SW_DO_CONNECT);
        if (bg)
            vfocus_core_beat(&focus, 0, t + 10);
        else
            mode = VMODE_OFF;
        sw_view(&w, THEM, t + 20);
        assert(tick(&w, ALLOWED, t + 20) == SW_DO_LEAVE && w.state == SW_IDLE);
        for (int i = 0; i < 50; i++) {
            sw_view(&w, THEM, t + 100 + i * 100);
            assert(tick(&w, ALLOWED, t + 100 + i * 100) == 0);
        }
        assert(w.watches == 1);
        if (bg)
            vfocus_core_beat(&focus, 1, t + 6000);
        else
            mode = VMODE_THUMBS;
        sw_view(&w, THEM, t + 6000);
        assert(tick(&w, ALLOWED, t + 6000) == (bg ? SW_DO_WATCH : vfocus_core_allowed(&focus) ? SW_DO_WATCH : 0));
    }
    puts("stream watch: no receive with video_mode 0 or the app unfocused, resumes after passed");

    // Refused: the reason is kept, no hammering, another try after 5 s while still viewed.
    memset(&w, 0, sizeof w);
    sw_view(&w, THEM, 1000);
    assert(tick(&w, 1, 1000) == SW_DO_WATCH);
    assert(sw_on_delete(&w, "unauthorized", 1100) == 0 && w.state == SW_FAILED);
    assert(!strcmp(w.error, "Discord: unauthorized"));
    sw_view(&w, THEM, 6000);
    assert(tick(&w, 1, 6000) == 0);
    sw_view(&w, THEM, 6200);
    assert(tick(&w, 1, 6200) == SW_DO_WATCH && w.state == SW_ASKED);
    // No answer at all.
    sw_view(&w, THEM, 16300);
    assert(tick(&w, 1, 16300) == SW_DO_LEAVE && w.state == SW_FAILED);
    sw_view(&w, THEM, 22000);
    assert(tick(&w, 1, 22000) == SW_DO_WATCH);
    sw_on_create(&w, "777", 22001);
    assert(sw_on_server(&w, "e", "t", 22002) == SW_DO_CONNECT);
    assert(sw_on_lost(&w, "Lost Discord's stream server", 23000) == SW_DO_LEAVE && w.state == SW_FAILED);
    // Ended while live: the connection closes, nothing to leave.
    memset(&w, 0, sizeof w);
    sw_view(&w, THEM, 1);
    tick(&w, 1, 1);
    sw_on_create(&w, "777", 1), sw_on_server(&w, "e", "t", 1);
    assert(sw_on_delete(&w, NULL, 2) == SW_DO_CLOSE && w.state == SW_FAILED);
    sw_view(&w, NULL, 3);
    assert(tick(&w, 1, 3) == 0 && w.state == SW_IDLE);
    puts("stream watch: refusal, timeout, lost server and stream end, retry only after 5 s passed");

    // Another stream: the old one is left before the new one is asked for. A DM call's key.
    memset(&w, 0, sizeof w);
    sw_view(&w, THEM, 1);
    tick(&w, 1, 1);
    sw_view(&w, "444", 2);
    assert(tick(&w, 1, 2) == (SW_DO_LEAVE | SW_DO_WATCH) && !strcmp(w.old_key, key) && !strcmp(w.user, "444"));
    assert(sw_tick(&w, 1, "", "", ME, 3) == SW_DO_LEAVE); // the call ended
    assert(sw_tick(&w, 1, "", C, ME, 4) == SW_DO_WATCH && !strcmp(w.key, "call:" C ":444"));
    memset(&w, 0, sizeof w);
    sw_view(&w, ME, 1);
    assert(tick(&w, 1, 1) == 0); // not our own
    puts("stream watch: switching, leaving the call, DM key, own stream refused passed");
    puts("stream watch: all passed");
    return 0;
}
