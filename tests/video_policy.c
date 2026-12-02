// SPDX-License-Identifier: AGPL-3.0-or-later
// src/video_policy.h: video_mode derivation, the quality ladder, layer choice, thumbnails.
#include "../src/video_policy.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int checks;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

// A sample stream: each call adds one second of the given behaviour.
typedef struct {
    vq_sample s;
} feed;
static const vq_sample *sec(feed *f, unsigned frames, double decode_ms, unsigned drops, unsigned errors,
                            unsigned consumed, unsigned stale)
{
    f->s.decrypted += frames;
    f->s.decode_timed += frames;
    f->s.decode_us_total += (uint64_t)(decode_ms * 1000.0) * frames;
    f->s.dropped_overload += drops;
    f->s.decode_errors += errors;
    f->s.app_consumed += consumed;
    f->s.app_stale += stale;
    return &f->s;
}

static int test_mode(void)
{
    vmode_flags off = vmode_derive(VMODE_OFF, 3);
    CHECK(!off.receive && !off.decode_threads && !off.thumbnails && !off.watch && off.max_tier == -1);
    vmode_flags th = vmode_derive(VMODE_THUMBS, 0);
    CHECK(th.receive && th.decode_threads == 1 && th.thumbnails && th.watch && th.max_tier == 1);
    vmode_flags full = vmode_derive(VMODE_FULL, 0);
    CHECK(full.receive && full.decode_threads == 2 && full.max_tier == 3);
    CHECK(vmode_derive(VMODE_FULL, 4).decode_threads == 4); // the old video_decode keeps the thread count
    CHECK(vmode_derive(VMODE_THUMBS, 3).decode_threads == 3);
    CHECK(vmode_derive(9, 0).max_tier == 3 && vmode_derive(-4, 2).receive == 0); // clamped
    // Old keys written by an older app move the mode.
    CHECK(vmode_after_legacy_set(VMODE_FULL, 0) == VMODE_OFF);
    CHECK(vmode_after_legacy_set(VMODE_OFF, 2) == VMODE_DEFAULT);
    CHECK(vmode_after_legacy_set(VMODE_FULL, 2) == VMODE_FULL);
    // Caps and starting tiers per role.
    CHECK(vmode_role_cap(VMODE_OFF, VROLE_FULL) == -1 && vmode_start_tier(VMODE_OFF, VROLE_THUMB) == -1);
    CHECK(vmode_role_cap(VMODE_THUMBS, VROLE_THUMB) == 0 && vmode_role_cap(VMODE_THUMBS, VROLE_FULL) == 1);
    CHECK(vmode_role_cap(VMODE_FULL, VROLE_FULL) == 3 && vmode_role_cap(VMODE_FULL, VROLE_THUMB) == 0);
    CHECK(vmode_start_tier(VMODE_FULL, VROLE_THUMB) == 0 && vmode_start_tier(VMODE_FULL, VROLE_FULL) == 1);
    CHECK(vmode_start_tier(VMODE_THUMBS, VROLE_FULL) == 1);
    // The viewer's stream: the highest layer at once, in any mode but Off.
    CHECK(vmode_start_tier(VMODE_THUMBS, VROLE_WATCH) == 3 && vmode_role_cap(VMODE_THUMBS, VROLE_WATCH) == 3);
    CHECK(vmode_start_tier(VMODE_FULL, VROLE_WATCH) == 3 && vq_tier_table[3].quality == 100);
    CHECK(vmode_start_tier(VMODE_OFF, VROLE_WATCH) == -1 && vmode_role_cap(VMODE_OFF, VROLE_WATCH) == -1);
    printf("ok mode: 0/1/2 -> receive/decode/thumbs/watch/max_tier, legacy writes, role caps\n");
    return 0;
}

static int test_ladder_escalate(void)
{
    vq_ladder l;
    feed f = {{0}};
    vq_ladder_start(&l, vmode_start_tier(VMODE_FULL, VROLE_FULL), vmode_role_cap(VMODE_FULL, VROLE_FULL));
    CHECK(l.tier == 1 && l.cap == 3);
    int64_t t = 0;
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 10, 0), t) == 0); // first sample: baseline
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 10, 0), t += 1000) == 0);
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 10, 0), t += 1000) == 0);
    CHECK(l.stable_s > 1.9 && l.stable_s < 2.1);
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 10, 0), t += 1000) == 1); // 3 s good: up
    CHECK(l.tier == 2 && l.changes == 1);
    char line[200];
    vq_ladder_describe(&l, 1234, 1, line, sizeof line);
    printf("  %s\n", line);
    CHECK(strstr(line, "ssrc 1234 T1->T2 because stable decode_ms_avg=4.0 interval=100") != NULL);
    // Not consumed by the app: no escalation even with perfect decode.
    for (int i = 0; i < 5; i++)
        CHECK(vq_ladder_step(&l, sec(&f, 15, 4.0, 0, 0, 0, 0), t += 1000) == 0);
    CHECK(l.tier == 2);
    // Decode over 40 % of the interval (66 ms at T2): good enough to stay, not to climb.
    for (int i = 0; i < 5; i++)
        CHECK(vq_ladder_step(&l, sec(&f, 15, 30.0, 0, 0, 15, 0), t += 1000) == 0);
    CHECK(l.tier == 2);
    // No frames decrypted (sender paused): the streak breaks.
    CHECK(vq_ladder_step(&l, sec(&f, 0, 0, 0, 0, 0, 0), t += 1000) == 0 && l.good_since == -1);
    for (int i = 0; i < 2; i++)
        CHECK(vq_ladder_step(&l, sec(&f, 15, 4.0, 0, 0, 15, 0), t += 1000) == 0);
    CHECK(vq_ladder_step(&l, sec(&f, 15, 4.0, 0, 0, 15, 0), t += 1000) == 1 && l.tier == 3);
    // At the cap: stays.
    for (int i = 0; i < 6; i++)
        CHECK(vq_ladder_step(&l, sec(&f, 15, 4.0, 0, 0, 15, 0), t += 1000) == 0);
    CHECK(l.tier == 3 && l.changes == 2);
    printf("ok ladder: escalates after 3 s stable, one tier at a time, needs app consumption, stops at cap\n");
    return 0;
}

static int test_ladder_down_and_no_oscillation(void)
{
    vq_ladder l;
    feed f = {{0}};
    vq_ladder_start(&l, 3, 3);
    int64_t t = 0;
    vq_ladder_step(&l, sec(&f, 15, 4.0, 0, 0, 15, 0), t);
    // Overload: down ONE tier at once (not to T0).
    CHECK(vq_ladder_step(&l, sec(&f, 15, 4.0, 3, 0, 15, 0), t += 1000) == -1);
    CHECK(l.tier == 2 && l.drops == 3 && !strcmp(l.reason, "overload drops"));
    char line[200];
    vq_ladder_describe(&l, 7, 3, line, sizeof line);
    printf("  %s\n", line);
    // Each bad signal steps once per sample.
    CHECK(vq_ladder_step(&l, sec(&f, 15, 80.0, 0, 0, 15, 0), t += 1000) == -1 && l.tier == 1); // > 66 ms interval
    CHECK(!strcmp(l.reason, "decode too slow"));
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 2, 10, 0), t += 1000) == -1 && l.tier == 0);
    CHECK(!strcmp(l.reason, "decode errors"));
    CHECK(vq_ladder_step(&l, sec(&f, 5, 4.0, 0, 0, 5, 1), t += 1000) == 0 && l.tier == 0); // floor
    // After a step down: 3 s of good is NOT enough, 5 s is (no up/down/up flapping).
    const int64_t good_from = t;
    for (int i = 0; i < 4; i++)
        CHECK(vq_ladder_step(&l, sec(&f, 5, 4.0, 0, 0, 5, 0), t += 1000) == 0);
    CHECK(l.tier == 0 && l.stable_s >= 3.0);
    CHECK(vq_ladder_step(&l, sec(&f, 5, 4.0, 0, 0, 5, 0), t += 1000) == 1 && l.tier == 1);
    CHECK(t - good_from == 5000);
    // Up, then a stale-frame drop by the app: down at once, then 5 s again before up.
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 9, 1), t += 1000) == -1 && l.tier == 0);
    CHECK(!strcmp(l.reason, "app stale frames"));
    int ups = 0;
    for (int i = 0; i < 4; i++)
        ups += vq_ladder_step(&l, sec(&f, 5, 4.0, 0, 0, 5, 0), t += 1000) == 1;
    CHECK(ups == 0);
    CHECK(vq_ladder_step(&l, sec(&f, 5, 4.0, 0, 0, 5, 0), t += 1000) == 1 && l.tier == 1);
    // After an UP the next needs only 3 s again.
    for (int i = 0; i < 2; i++)
        CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 10, 0), t += 1000) == 0);
    CHECK(vq_ladder_step(&l, sec(&f, 10, 4.0, 0, 0, 10, 0), t += 1000) == 1 && l.tier == 2);
    printf("ok ladder: immediate one-tier de-escalation on drops/slow/errors/stale, 5 s hold after a step down\n");
    return 0;
}

static int test_ladder_caps(void)
{
    vq_ladder l;
    feed f = {{0}};
    // Thumbnails only: a watched stream may reach T1, never T2.
    vq_ladder_start(&l, vmode_start_tier(VMODE_THUMBS, VROLE_FULL), vmode_role_cap(VMODE_THUMBS, VROLE_FULL));
    int64_t t = 0;
    vq_ladder_step(&l, sec(&f, 10, 2.0, 0, 0, 10, 0), t);
    for (int i = 0; i < 20; i++)
        vq_ladder_step(&l, sec(&f, 10, 2.0, 0, 0, 10, 0), t += 1000);
    CHECK(l.tier == 1 && l.changes == 0);
    // A tile never climbs above T0 in any mode.
    vq_ladder_start(&l, vmode_start_tier(VMODE_FULL, VROLE_THUMB), vmode_role_cap(VMODE_FULL, VROLE_THUMB));
    memset(&f, 0, sizeof f);
    vq_ladder_step(&l, sec(&f, 5, 1.0, 0, 0, 5, 0), t);
    for (int i = 0; i < 20; i++)
        vq_ladder_step(&l, sec(&f, 5, 1.0, 0, 0, 5, 0), t += 1000);
    CHECK(l.tier == 0);
    // Full to T3, then the user switches to Thumbnails only: down to the cap at once.
    vq_ladder_start(&l, 3, 3);
    CHECK(vq_ladder_set_cap(&l, vmode_role_cap(VMODE_THUMBS, VROLE_FULL)) == -1 && l.tier == 1 && l.changes == 1);
    CHECK(vq_ladder_set_cap(&l, 3) == 0 && l.tier == 1); // raising the cap does not jump
    // Off: the caller stops the ladder entirely (no decode); the cap is -1.
    CHECK(vmode_role_cap(VMODE_OFF, VROLE_FULL) == -1);
    printf("ok ladder: caps per video_mode (Thumbnails <= T1, tiles T0, Full <= T3), cap drop is immediate\n");
    return 0;
}

static int test_layers(void)
{
    int single = -1;
    // Discord-style simulcast: rid "50" (quality 50) and rid "100" (quality 100).
    const int q2[] = {100, 50}, a2[] = {1, 1};
    CHECK(vq_pick_layer(q2, a2, 2, 0, &single) == 1 && single == 0); // T0 wants 25: the low layer
    CHECK(vq_pick_layer(q2, a2, 2, 1, &single) == 1);                // T1 wants 50: the low layer
    CHECK(vq_pick_layer(q2, a2, 2, 2, &single) == 0);                // T2 wants 75: the high one
    CHECK(vq_pick_layer(q2, a2, 2, 3, &single) == 0);
    const int a2off[] = {1, 0};
    CHECK(vq_pick_layer(q2, a2off, 2, 0, &single) == 0 && single == 1); // the low layer inactive
    // One layer offered: the same layer for every tier, and each tier still sizes the transport.
    const int q1[] = {100}, a1[] = {-1};
    unsigned prev_w = 0;
    for (int t = 0; t < VQ_TIERS; t++) {
        CHECK(vq_pick_layer(q1, a1, 1, t, &single) == 0 && single == 1);
        unsigned w, h, iv;
        vq_transport(t, &w, &h, &iv);
        CHECK(w > prev_w && h == w * 9 / 16);
        CHECK(iv == 1000u / vq_tier_table[t].fps);
        prev_w = w;
    }
    unsigned w, h, iv;
    vq_transport(0, &w, &h, &iv);
    CHECK(w == 160 && h == 90 && iv == 200);
    vq_transport(3, &w, &h, &iv);
    CHECK(w == 640 && h == 360 && iv == 66);
    CHECK(vq_pick_layer(q1, a1, 0, 2, &single) == -1 && single == 1); // nothing offered
    vq_ladder l;
    vq_ladder_start(&l, 1, 3);
    l.single_layer = 1;
    l.tier = 2;
    snprintf(l.reason, sizeof l.reason, "stable");
    char line[220];
    vq_ladder_describe(&l, 9, 1, line, sizeof line);
    CHECK(strstr(line, "single layer: transport scaled") != NULL);
    printf("ok layers: tier -> simulcast layer, single layer -> transport size still follows the tier\n");
    return 0;
}

static int test_thumbs(void)
{
    vthumbs s;
    vthumbs_init(&s);
    const char *six[] = {"111", "222", "333", "444", "555", "666"};
    // A join with six cameras: four tiles, scheduled (staggered), nothing fetched by sync itself.
    CHECK(vthumbs_sync(&s, VMODE_THUMBS, six, 6, "", 1000) == VTHUMB_MAX);
    CHECK(s.skipped == 2);
    int64_t wait = -2;
    int first = vthumbs_next(&s, 1000, &wait);
    CHECK(first >= 0 && !strcmp(s.t[first].user, "111") && wait == 0);
    for (int i = 0; i < VTHUMB_MAX; i++)
        CHECK(!s.t[i].in_flight && s.t[i].next_at == 1000 + i * VTHUMB_STAGGER_MS);
    // Async: one request at a time per tile, answers repaint one by one.
    vthumb_ticket k0 = vthumbs_begin(&s, first);
    CHECK(vthumbs_next(&s, 1000, &wait) == -1 && wait == VTHUMB_STAGGER_MS); // the next tile is due 40 ms later
    int second = vthumbs_next(&s, 1040, &wait);
    CHECK(second >= 0 && second != first && !strcmp(s.t[second].user, "222"));
    vthumb_ticket k1 = vthumbs_begin(&s, second);
    CHECK(vthumbs_finish(&s, k1, VTHUMB_FRAME, 5, 1050) == 1); // the second answers first: shown
    CHECK(vthumbs_finish(&s, k0, VTHUMB_FRAME, 3, 1060) == 1);
    // 5 fps pacing: the next request of a tile is 200 ms after its frame.
    CHECK(s.t[first].next_at == 1060 + VTHUMB_INTERVAL_MS && s.t[second].next_at == 1050 + VTHUMB_INTERVAL_MS);
    // A stale frame (not newer) is not shown and is counted.
    k1 = vthumbs_begin(&s, second);
    CHECK(vthumbs_finish(&s, k1, VTHUMB_FRAME, 5, 1300) == 0 && s.t[second].stale == 1);
    // 5 fps over 2 s: never more than 11 frames for one tile even if the core always has one.
    vthumbs_init(&s);
    const char *one[] = {"777"};
    vthumbs_sync(&s, VMODE_FULL, one, 1, NULL, 0);
    unsigned shown = 0;
    uint64_t seq = 0;
    for (int64_t t = 0; t <= 2000; t += 10) {
        const int i = vthumbs_next(&s, t, NULL);
        if (i < 0)
            continue;
        vthumb_ticket k = vthumbs_begin(&s, i);
        shown += (unsigned)vthumbs_finish(&s, k, VTHUMB_FRAME, ++seq, t);
    }
    CHECK(shown == 11); // t = 0, 200, ..., 2000
    // The watched user gets no tile (the big view has it); leaving removes the tile; late answers drop.
    vthumbs_init(&s);
    const char *three[] = {"1", "2", "3"};
    vthumbs_sync(&s, VMODE_FULL, three, 3, "2", 0);
    int n = 0;
    for (int i = 0; i < VTHUMB_MAX; i++)
        n += s.t[i].active && strcmp(s.t[i].user, "2") != 0;
    CHECK(n == 2);
    const int i1 = vthumbs_next(&s, 0, NULL);
    vthumb_ticket late = vthumbs_begin(&s, i1);
    const char *two[] = {"3"};
    vthumbs_sync(&s, VMODE_FULL, two, 1, "", 10); // "1" left the call
    CHECK(vthumbs_finish(&s, late, VTHUMB_FRAME, 9, 20) == 0);
    // Off: every tile goes at once, nothing is due, sync re-adds nothing.
    CHECK(vthumbs_sync(&s, VMODE_OFF, three, 3, "", 30) == 0);
    CHECK(vthumbs_next(&s, 100000, &wait) == -1 && wait == -1);
    for (int i = 0; i < VTHUMB_MAX; i++)
        CHECK(!s.t[i].active);
    // Back on: tiles return without a restart.
    CHECK(vthumbs_sync(&s, VMODE_THUMBS, three, 3, "", 40) == 3);
    // The core says decoding is off (409): backs off 2 s.
    const int j = vthumbs_next(&s, 40, NULL);
    vthumb_ticket kd = vthumbs_begin(&s, j);
    CHECK(vthumbs_finish(&s, kd, VTHUMB_DISABLED, 0, 50) == 0 && s.t[j].next_at == 50 + VTHUMB_OFF_MS);
    CHECK(VTHUMB_BUDGET_BPS == 432000u);
    printf("ok thumbs: cap %d, 5 fps pacing, staggered async start, stale/late dropped, off drops all, budget %u B/s\n",
           VTHUMB_MAX, VTHUMB_BUDGET_BPS);
    return 0;
}

int main(void)
{
    if (test_mode() || test_ladder_escalate() || test_ladder_down_and_no_oscillation() || test_ladder_caps() ||
        test_layers() || test_thumbs())
        return 1;
    printf("video_policy: %d checks passed\n", checks);
    return 0;
}
