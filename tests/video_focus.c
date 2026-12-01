// SPDX-License-Identifier: AGPL-3.0-or-later
// App focus gating (src/video_policy.h vfocus): no video work while the app is not on screen.
// A host simulation driven by the same pure functions the core (voice_audio.c video_focus_tick,
// video_decoder_acquire -> vslot_choose, video_ladder_tick) and the app (client.cpp run_video)
// call. The audio path is a counter the focus code has no way to reach; it must not move.
#include "../src/video_policy.h"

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

#define CAP 4 // VDEC_MAX_DECODERS
typedef struct {
    // core
    vfocus_core focus;
    int used[CAP];
    const char *users[CAP];
    vq_ladder ladder[CAP];
    unsigned opened, closed, dropped_packets, decoded_frames;
    // audio: frames mixed and played; only sim_audio touches them
    unsigned audio_frames, audio_api_calls;
    // app
    vfocus_app app;
    vthumbs thumbs;
    char watched[24];
    unsigned requests, beats_posted;
} sim;

static void sim_audio(sim *s) { s->audio_frames++, s->audio_api_calls++; } // 20 ms of call audio

static int sim_allowed(const sim *s) { return vfocus_core_allowed(&s->focus); }

// The core's teardown on a focus event (video_focus_tick): every decoder closes.
static int sim_close_all(sim *s)
{
    int n = 0;
    for (int i = 0; i < CAP; i++)
        if (s->used[i])
            s->used[i] = 0, s->users[i] = NULL, s->closed++, n++;
    return n;
}

// A keyframe from `who` reaching the core: decoded only while allowed, one decoder per user, cap.
static int sim_video_keyframe(sim *s, const char *who, int role)
{
    if (!sim_allowed(s)) {
        s->dropped_packets++; // rx drops it: nothing decrypted or decoded
        return -1;
    }
    for (int i = 0; i < CAP; i++)
        if (s->used[i] && !strcmp(s->users[i], who))
            return i; // has one: decodes into it
    const int slot = vslot_choose(s->used, s->users, CAP, who);
    if (slot < 0)
        return slot;
    s->used[slot] = 1;
    s->users[slot] = who;
    s->opened++;
    vq_ladder_start(&s->ladder[slot], vmode_start_tier(VMODE_FULL, role), vmode_role_cap(VMODE_FULL, role));
    return slot;
}

static void sim_beat(sim *s, int front, int64_t now, int *ev)
{
    int changed = 0;
    if (vfocus_app_update(&s->app, front, now, &changed)) {
        s->beats_posted++;
        *ev = vfocus_core_beat(&s->focus, front, now);
    } else
        *ev = VFOCUS_EV_NONE;
    if (changed && !front) {
        vfocus_app_leave(&s->app, s->watched);
        s->watched[0] = 0; // the viewer closes
    }
}

// The app's video thread for one pass: tiles follow the mode (Off when not on screen).
static void sim_app_pass(sim *s, int front, const char *const *cams, int n, int64_t now)
{
    vthumbs_sync(&s->thumbs, front ? VMODE_FULL : VMODE_OFF, cams, n, s->watched, now);
    const int i = vthumbs_next(&s->thumbs, now, NULL);
    if (i >= 0) {
        vthumb_ticket k = vthumbs_begin(&s->thumbs, i);
        s->requests++;
        vthumbs_finish(&s->thumbs, k, VTHUMB_NONE, 0, now);
    }
    if (front && s->watched[0])
        s->requests++;
}

int main(void)
{
    static sim s;
    memset(&s, 0, sizeof s);
    vthumbs_init(&s.thumbs);
    const char *cams[] = {"11", "22", "33"};
    int64_t t = 0;
    int ev;
    // Before any beat (no app yet): nothing is decoded.
    CHECK(sim_video_keyframe(&s, "11", VROLE_THUMB) == -1 && s.opened == 0);
    // The app comes up in front: beat, video allowed, three tiles, three decoders.
    sim_beat(&s, 1, t, &ev);
    CHECK(ev == VFOCUS_EV_RESUMED && sim_allowed(&s));
    for (int i = 0; i < 3; i++)
        CHECK(sim_video_keyframe(&s, cams[i], VROLE_THUMB) >= 0);
    snprintf(s.watched, sizeof s.watched, "22");
    CHECK(s.opened == 3);
    for (; t < 3000; t += 20) {
        sim_audio(&s);
        sim_app_pass(&s, 1, cams, 3, t);
        if (t % 1000 == 0)
            sim_beat(&s, 1, t, &ev);
    }
    CHECK(s.requests > 0);
    const unsigned audio_before = s.audio_api_calls;
    // 1. Focus lost (a game comes to the front): beat false -> every decoder closes, the viewer
    //    closes (remembered), no tile and no frame is requested while away.
    sim_beat(&s, 0, t, &ev);
    CHECK(ev == VFOCUS_EV_BACKGROUNDED && !sim_allowed(&s));
    const int closed = sim_close_all(&s);
    printf("  video focus: %s, decoders closed (%d)\n", vfocus_event_text(ev), closed);
    CHECK(closed == 3 && s.app.resume_user[0] && !strcmp(s.app.resume_user, "22") && !s.watched[0]);
    const unsigned req_before = s.requests;
    for (int64_t end = t + 60000; t < end; t += 20) {
        sim_audio(&s);
        sim_app_pass(&s, 0, cams, 3, t);
        sim_beat(&s, 0, t, &ev);
        CHECK(sim_video_keyframe(&s, "11", VROLE_THUMB) == -1); // packets keep coming: dropped
    }
    CHECK(s.requests == req_before && s.opened == 3);
    CHECK(s.beats_posted >= 30 && s.beats_posted <= 32); // one every 2 s, never per frame
    CHECK(s.audio_api_calls == audio_before + 3000 && s.audio_frames == s.audio_api_calls);
    printf("ok focus lost: decoders closed, 0 frame requests in 60 s, rx dropped %u, audio frames %u untouched\n",
           s.dropped_packets, s.audio_api_calls - audio_before);
    // 2. Return: the remembered viewer comes back (still streaming), decoders reopen at T0 (tiles)
    //    and T1 (watched), and climb only through the ladder.
    sim_beat(&s, 1, t, &ev);
    CHECK(ev == VFOCUS_EV_RESUMED && sim_allowed(&s));
    printf("  video focus: %s\n", vfocus_event_text(ev));
    const char *again = vfocus_app_resume(&s.app, cams, 3);
    CHECK(again && !strcmp(again, "22"));
    snprintf(s.watched, sizeof s.watched, "%s", again);
    const int w = sim_video_keyframe(&s, "22", VROLE_FULL);
    const int a = sim_video_keyframe(&s, "11", VROLE_THUMB);
    CHECK(w >= 0 && a >= 0 && s.ladder[w].tier == 1 && s.ladder[a].tier == 0);
    vq_sample smp;
    memset(&smp, 0, sizeof smp);
    int ups = 0;
    for (int sec = 0; sec <= 3; sec++) {
        smp.decrypted += 10, smp.decode_timed += 10, smp.decode_us_total += 40000, smp.app_consumed += 10;
        ups += vq_ladder_step(&s.ladder[w], &smp, (int64_t)sec * 1000) == 1;
        if (sec < 3)
            CHECK(s.ladder[w].tier == 1); // no jump back to where it was before the background
    }
    CHECK(ups == 1 && s.ladder[w].tier == 2);
    printf("ok resume: viewer restored for %s, restarted at T1 (tiles T0), T2 only after 3 s via the ladder\n", again);
    // 3. Heartbeat lost (the app crashed or was closed): 5 s of silence closes everything.
    int64_t last = t;
    for (t += 20; t - last <= VFOCUS_TIMEOUT_MS; t += 20) {
        sim_audio(&s);
        CHECK(vfocus_core_tick(&s.focus, t) == VFOCUS_EV_NONE || t - last > VFOCUS_TIMEOUT_MS);
    }
    ev = vfocus_core_tick(&s.focus, t);
    CHECK(ev == VFOCUS_EV_LOST && !sim_allowed(&s) && t - last > VFOCUS_TIMEOUT_MS && t - last <= VFOCUS_TIMEOUT_MS + 20);
    const int closed2 = sim_close_all(&s);
    printf("  video focus: %s, decoders closed (%d)\n", vfocus_event_text(ev), closed2);
    CHECK(closed2 == 2 && vfocus_core_tick(&s.focus, t + 1000) == VFOCUS_EV_NONE); // once
    printf("ok heartbeat lost: closed after %lld ms of silence, logged once\n", (long long)(t - last));
    // 4. A long background, then the viewer reopened many times: never more decoders than the
    //    cap, never two for one user.
    sim_beat(&s, 0, t, &ev);
    t += 10 * 60 * 1000;
    sim_beat(&s, 1, t, &ev);
    CHECK(ev == VFOCUS_EV_RESUMED);
    const char *many[] = {"11", "22", "33", "44", "55", "66"};
    for (int round = 0; round < 50; round++) {
        sim_video_keyframe(&s, "22", VROLE_FULL); // the reopened viewer, again and again
        for (int k = 0; k < 6; k++)
            sim_video_keyframe(&s, many[k], VROLE_THUMB);
        int n = 0, twenty_two = 0;
        for (int i = 0; i < CAP; i++)
            n += s.used[i], twenty_two += s.used[i] && !strcmp(s.users[i], "22");
        CHECK(n <= CAP && twenty_two == 1);
    }
    CHECK(vslot_choose(s.used, s.users, CAP, "77") == -1 && vslot_choose(s.used, s.users, CAP, "22") == -2);
    printf("ok reopen after 10 min background: %d decoders max, one per user, cap respected\n", CAP);
    CHECK(s.audio_frames == s.audio_api_calls);
    printf("video_focus: %d checks passed\n", checks);
    return 0;
}
