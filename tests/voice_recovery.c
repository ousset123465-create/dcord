// SPDX-License-Identifier: AGPL-3.0-or-later
// The call's watchdog and recovery (src/voice_health.h, src/voice.c): the real voice thread against a
// scripted voice server, on a simulated clock. Nothing here proves how Discord's own server behaves.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include "ws.h"
#include "tls.h"
#include "voice_audio.h"
#include "voice_video.h"

static int64_t sim_ms = 1000000;
static int sim_clock(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = sim_ms / 1000;
    t->tv_nsec = sim_ms % 1000 * 1000000;
    return 0;
}
static int sim_usleep(unsigned us);
static int sim_ws_open(ws_conn *ws, const char *url);
static int sim_ws_send(ws_conn *ws, int op, const void *data, size_t len);
static int sim_ws_recv(ws_conn *ws, int timeout, int wake);
static void sim_ws_close(ws_conn *ws, uint16_t code);
static void sim_counts(vh_counts *out);
static void sim_probe(void);
static int sim_quality(const char *user, vau_video_quality *q) { (void)user, (void)q; return 0; }
static ssize_t sim_recv(int fd, void *buf, size_t n, int flags);
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags) { (void)fd, (void)buf, (void)flags; return (ssize_t)n; }

#define clock_gettime sim_clock
#define usleep sim_usleep
#define ws_open sim_ws_open
#define ws_send sim_ws_send
#define ws_recv_wake sim_ws_recv
#define ws_close sim_ws_close
#define vau_media_counts sim_counts
#define vau_probe sim_probe
#define vau_video_get_quality sim_quality
#define recv sim_recv
#define send sim_send
#include "../src/voice.c"
#undef clock_gettime
#undef usleep
#undef ws_open
#undef ws_send
#undef ws_recv_wake
#undef ws_close
#undef vau_media_counts
#undef vau_probe
#undef vau_video_get_quality
#undef recv
#undef send

static ssize_t sim_recv(int fd, void *buf, size_t n, int flags) // the IP discovery answer
{
    (void)fd, (void)flags;
    uint8_t *b = buf;
    assert(n >= 74);
    memset(b, 0, 74);
    b[1] = 2, b[3] = 70;
    snprintf((char *)b + 8, 60, "127.0.0.1");
    b[72] = 0x12, b[73] = 0x34;
    return 74;
}

// ---- the scripted server ----
enum { PEOPLE = 14 };
static struct {
    int alive;        // media flows
    int heal_at;      // the media works again from this connection on (0: never)
    int refuse;       // ws_open fails
    int gateway;      // our own gateway connection is up (voice_tick runs)
    int64_t stop_at;  // end of the run
    int64_t dead_from, drop_at, quiet_from;
    int drop_code, acks, broken_dave;
} sv;
static int conn, step, hb_due, n_identify, n_resume, n_wants, n_op12, n_hb, n_probe;
static int64_t opened_at[64], last_open, tick_at, media_at, speak_at;
static vh_counts counts;
static vthread *th;

static void reset(void)
{
    memset(&sv, 0, sizeof sv);
    sv.alive = sv.gateway = sv.acks = 1;
    conn = step = hb_due = n_identify = n_resume = n_wants = n_op12 = n_hb = n_probe = 0;
    memset(&counts, 0, sizeof counts);
}

static int sim_ws_open(ws_conn *ws, const char *url)
{
    (void)url;
    memset(ws, 0, sizeof *ws);
    mbedtls_net_init(&ws->tls.net);
    mbedtls_ssl_init(&ws->tls.ssl);
    assert(conn < 63);
    opened_at[++conn] = last_open = sim_ms;
    step = hb_due = 0;
    if (sim_ms >= sv.stop_at)
        th->stop = 1;
    return sv.refuse ? -1 : 0;
}

static void sim_ws_close(ws_conn *ws, uint16_t code)
{
    assert(code == (th->stop ? 1000 : 4000)); // 1000 would end the session we mean to go on with
    free(ws->msg);
    ws->msg = NULL;
}

static int sim_ws_send(ws_conn *ws, int op, const void *data, size_t len)
{
    (void)ws;
    if (op != WS_TEXT)
        return 0;
    cJSON *m = cJSON_ParseWithLength(data, len);
    switch ((int)json_int(m, "op", -1)) {
    case 0: n_identify++; step = 1; break;
    case 7: n_resume++; step = 100; break;
    case 1: step = 3; break;
    case 3: n_hb++; hb_due = sv.acks; break;
    case 12: n_op12++; break;
    case 15: n_wants++; break;
    }
    cJSON_Delete(m);
    return 0;
}

static int give(ws_conn *ws, const char *json)
{
    free(ws->msg);
    ws->msg = (unsigned char *)strdup(json);
    ws->msg_len = strlen(json);
    return WS_TEXT;
}

static int sim_ws_recv(ws_conn *ws, int timeout, int wake)
{
    (void)wake;
    char j[2048];
    int n;
    switch (step) {
    case 1: step = 2; return give(ws, "{\"op\":8,\"d\":{\"heartbeat_interval\":13750}}");
    case 2: step = 0; return give(ws, "{\"op\":2,\"d\":{\"ssrc\":7,\"ip\":\"127.0.0.1\",\"port\":9,\"modes\":[\"" VOICE_MODE_GCM "\"]}}");
    case 3:
        step = 4;
        n = snprintf(j, sizeof j, "{\"op\":11,\"d\":{\"user_ids\":[\"900\"");
        for (int i = 1; i < PEOPLE; i++)
            n += snprintf(j + n, sizeof j - (size_t)n, ",\"%d\"", 900 + i);
        snprintf(j + n, sizeof j - (size_t)n, "]}}");
        return give(ws, j);
    case 4:
        step = 5;
        memset(&counts, 0, sizeof counts);
        n = snprintf(j, sizeof j, "{\"op\":4,\"d\":{\"mode\":\"" VOICE_MODE_GCM "\",\"dave_protocol_version\":0,\"secret_key\":[0");
        for (int i = 1; i < 32; i++)
            n += snprintf(j + n, sizeof j - (size_t)n, ",%d", i);
        snprintf(j + n, sizeof j - (size_t)n, "]}}");
        return give(ws, j);
    case 5: case 6: // two cameras, as in the owner's call
        snprintf(j, sizeof j, "{\"op\":12,\"d\":{\"user_id\":\"%d\",\"audio_ssrc\":%d,\"video_ssrc\":%d,\"rtx_ssrc\":0,"
                 "\"streams\":[{\"rid\":\"100\",\"ssrc\":%d,\"rtx_ssrc\":0,\"active\":true,\"quality\":100}]}}",
                 896 + step, step * 100, step * 100 + 1, step * 100 + 1);
        step = step == 5 ? 6 : 10;
        return give(ws, j);
    case 100: step = 101; return give(ws, "{\"op\":8,\"d\":{\"heartbeat_interval\":13750}}");
    case 101: step = 10; memset(&counts, 0, sizeof counts); return give(ws, "{\"op\":9,\"d\":null}");
    }
    if (hb_due) {
        hb_due = 0;
        return give(ws, "{\"op\":6,\"d\":{}}");
    }
    if (sv.drop_at && sim_ms >= sv.drop_at) {
        sv.drop_at = 0;
        ws->close_code = sv.drop_code;
        return sv.drop_code ? WS_CLOSE : -1;
    }
    sim_ms += timeout > 0 ? timeout : 1;
    if (sv.gateway && sim_ms - tick_at >= 1000)
        tick_at = sim_ms, voice_tick();
    if (sim_ms >= sv.stop_at)
        th->stop = 1;
    if (sim_ms - media_at >= 100 && step == 10) {
        media_at = sim_ms;
        const int dead = sv.dead_from && sim_ms >= sv.dead_from && !(sv.heal_at && conn >= sv.heal_at);
        const int quiet = sv.quiet_from && sim_ms >= sv.quiet_from;
        if (dead && sv.broken_dave)
            counts.audio_bad += 10, counts.datagrams += 10; // packets come, none opens
        else if (!dead) {
            if (sim_ms - speak_at >= 1000) // RTCP, all the time
                speak_at = sim_ms, counts.rtcp++, counts.datagrams++;
            if (!quiet)
                counts.audio_ok += 10, counts.video += 20, counts.datagrams += 30;
        }
    }
    return 0;
}

static int sim_usleep(unsigned us) // the waits between attempts: the gateway thread goes on
{
    sim_ms += us / 1000;
    if (sv.gateway && sim_ms - tick_at >= 1000)
        tick_at = sim_ms, voice_tick();
    if (sim_ms >= sv.stop_at)
        th->stop = 1;
    return 0;
}
static void sim_counts(vh_counts *out) { *out = counts; }
static void sim_probe(void)
{
    n_probe++;
    if (!(sv.dead_from && sim_ms >= sv.dead_from && !(sv.heal_at && conn >= sv.heal_at)))
        counts.datagrams++, counts.probe_ok++;
}

// Runs the voice thread to its end on this thread, for `seconds` of simulated time.
static enum vstate ended;
static int64_t took_ms;
static void run(const char *name, int seconds)
{
    th = calloc(1, sizeof *th);
    th->udp = -1;
    th->seq_ack = -1;
    copy(th->endpoint, sizeof th->endpoint, "voice.test");
    copy(th->user_id, sizeof th->user_id, "900");
    copy(th->server_id, sizeof th->server_id, "1");
    copy(th->channel_id, sizeof th->channel_id, "2");
    pthread_mutex_lock(&lock);
    cur = th;
    copy(want_channel, sizeof want_channel, "2");
    copy(channel, sizeof channel, "2");
    copy(listed, sizeof listed, "2");
#ifndef OVL22_CONTROL
    gateway_at = sim_ms;
#endif
    op4_due = 0;
    state = V_CONNECTING;
    pthread_mutex_unlock(&lock);
    sv.stop_at = sim_ms + seconds * 1000ll;
    if (sv.dead_from) sv.dead_from += sim_ms;
    if (sv.drop_at) sv.drop_at += sim_ms;
    if (sv.quiet_from) sv.quiet_from += sim_ms;
    printf("== %s\n", name);
    fflush(stdout);
    const int64_t began = sim_ms;
    voice_main(th);
    took_ms = sim_ms - began;
    ended = state;
    printf("   identify %d, resume %d, op 12 %d, op 15 %d, heartbeats %d, probes %d, connections %d, ends %s\n", n_identify,
           n_resume, n_op12, n_wants, n_hb, n_probe, conn, state_names[ended]);
}

static void pure_checks(void)
{
    const char *why;
    // Normal traffic, 10 minutes: never dead, whatever pauses people make (RTCP goes on).
    vh_watch w = {0};
    vh_counts c = {0};
    vh_start(&w, 0);
    for (int64_t t = 1000; t < 600000; t += 1000) {
        c.datagrams++, c.rtcp++;
        if (t / 40000 % 2)
            c.audio_ok += 50, c.datagrams += 50;
        assert(vh_check(&w, &c, 13, 0, t, &why) != VH_DEAD);
    }
    // One sender of 13 that never opens does not condemn the others.
    for (int64_t t = 600000; t < 700000; t += 1000) {
        c.audio_bad += 50, c.audio_ok += 5, c.rtcp++, c.datagrams += 56;
        assert(vh_check(&w, &c, 13, 0, t, &why) != VH_DEAD);
    }
    // A server that neither sends RTCP nor answers probes: a quiet call proves nothing.
    vh_watch q = {0};
    vh_counts none = {0};
    vh_start(&q, 0);
    for (int64_t t = 1000; t < 600000; t += 1000)
        assert(vh_check(&q, &none, 5, 0, t, &why) != VH_DEAD);
    // Alone: nothing has to arrive.
    q.armed = 1;
    for (int64_t t = 600000; t < 700000; t += 1000)
        assert(vh_check(&q, &none, 0, 0, t, &why) == VH_OK);
    // The waits: 1, 2, 5, 10, 30, 30, and nothing after 90 s.
    vh_ladder l = {0};
    int64_t t = 0;
    const int want[] = {1, 2, 5, 10, 30, 30};
    for (int i = 0; i < 6; i++) {
        const int s = vh_fail(&l, t);
        assert(s == want[i]);
        t += s * 1000;
    }
    assert(t == 78000 && vh_fail(&l, t) == 12 && vh_fail(&l, 90000) == -1 && l.gave_up);
    vh_recovered(&l, 100000);
    assert(vh_fail(&l, 110000) == 30); // flapping: no spin
    vh_recovered(&l, 120000);
    assert(vh_fail(&l, 190000) == 1); // a minute of health: from the start again
    // Op 15 asked for every 250 ms for ten minutes: at most 10 at once and 30 a minute.
    int64_t tat = 0;
    int sent = 0;
    for (int64_t k = 0; k < 600000; k += 250)
        sent += vh_wants_allowed(&tat, k);
    assert(sent >= 300 && sent <= 310);
    assert(vh_tenth(0, 99) == 0 && vh_tenth(14, 99) == 1 && vh_tenth(98, 99) == 9 && vh_tenth(99, 99) == 10);
    puts("pure checks: quiet, talking, one bad sender, alone: no false alarm; waits 1 2 5 10 30 30, give up at 90 s;"
         " op 15 bounded");
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[] = "/tmp/dcord-recovery-XXXXXX";
    assert(mkdtemp(dir));
    prefs_load(dir, 1);
    assert(prefs_set("video_mode", VMODE_FULL) == 0);
    vau_video_focus_beat(1);
    pure_checks();
#ifdef OVL22_CONTROL // ovl22's voice.c in this test: what it does about a call that went silent
    (void)sim_counts, (void)sim_probe, (void)took_ms;
    for (int k = 0; k < 2; k++) {
        reset();
        sv.dead_from = 120000;
        sv.broken_dave = k;
        sv.heal_at = 2;
        run(k ? "ovl22: packets come, none opens" : "ovl22: every sender goes silent, the websocket stays up", 900);
        printf("   ovl22 tried %d new connections in 13 minutes of silence\n", conn - 1);
        assert(conn == 1);
    }
    return 0;
#endif

    reset();
    run("normal traffic, 14 people, 2 cameras, 10 minutes", 600);
    assert(conn == 1 && n_identify == 1 && n_resume == 0 && n_hb >= 40 && n_hb <= 45 && n_wants >= 1 && n_wants < 20);
    assert(ended == V_CONNECTED);

    reset();
    sv.quiet_from = 60000;
    run("everyone stops talking and the cameras' video goes on hold, the server keeps sending RTCP, 10 s", 70);
    assert(conn == 1);

    reset();
    sv.dead_from = 120000;
    sv.heal_at = 3;
    run("after 2 minutes every sender goes silent, the websocket stays up; the 2nd new session heals it", 400);
    assert(conn == 3 && n_identify == 3 && n_resume == 0 && n_op12 == 3 && n_wants >= 3 && ended == V_CONNECTED);
    assert(opened_at[2] - opened_at[1] >= 130000 && opened_at[2] - opened_at[1] <= 133000); // 10 s to notice, 1 s wait
    assert(opened_at[3] - opened_at[2] >= 12000 && opened_at[3] - opened_at[2] <= 14000);   // 10 s, 2 s wait

    reset();
    sv.dead_from = 120000;
    sv.broken_dave = 1;
    sv.heal_at = 2;
    run("after 2 minutes packets still come and none opens (a broken DAVE group); one new session heals it", 300);
    assert(conn == 2 && n_identify == 2 && n_op12 == 2 && n_wants >= 2 && ended == V_CONNECTED);
    assert(opened_at[2] - opened_at[1] <= 132000);

    reset();
    sv.dead_from = 30000;
    run("media never comes back: bounded attempts, one give-up line, the call stays joined", 900);
    assert(conn >= 4 && conn <= 8 && ended == V_CONNECTED && !op4_due);
    const int tries = conn;
    for (int i = 2, want[] = {0, 0, 1, 2, 5, 10, 30, 30}; i <= conn; i++)
        printf("   attempt %d opened %lld s after the one before (wait %d s)\n", i - 1,
               (long long)(opened_at[i] - opened_at[i - 1]) / 1000, want[i < 7 ? i : 7]);
    assert(sim_ms - opened_at[tries] > 600000); // and then nothing for the rest of the run

    reset();
    sv.drop_at = 100000;
    run("the websocket drops: a resume, the same session", 200);
    assert(n_resume == 1 && n_identify == 1 && conn == 2 && n_wants >= 2 && ended == V_CONNECTED);

    reset();
    sv.drop_at = 100000;
    sv.drop_code = 4015;
    run("the voice server crashes (4015): a resume", 200);
    assert(n_resume == 1 && ended == V_CONNECTED);

    reset();
    sv.drop_at = 100000;
    sv.drop_code = 4006;
    run("4006, the session is gone: the gateway is asked for a new one, the call stays wanted", 200);
    assert(op4_due && !strcmp(want_channel, "2") && ended == V_JOINING);

    reset();
    sv.drop_at = 100000;
    sv.drop_code = 4022;
    run("4022 (or 4014) while Discord still lists us in the channel: joined again by itself", 200);
    assert(ended == V_JOINING && op4_due && op4.leave_first && !strcmp(want_channel, "2"));

    reset();
    sv.drop_at = 20000;
    sv.drop_code = 4014;
    run("again within a minute: no loop, the call is over", 200);
    assert(ended == V_IDLE && !want_channel[0]);

    reset();
    sv.acks = 0;
    run("heartbeats are never answered: noticed at the next one, resumed, then identified; never a spin", 80);
    assert(n_resume >= 1 && conn <= 6);

    reset();
    sv.refuse = 1;
    run("the voice server cannot be reached while our gateway is up: over after 90 s", 900);
    assert(ended == V_ERROR && took_ms >= VH_GIVE_UP_MS && took_ms <= 92000 && conn <= 8);

    reset();
    sv.refuse = 1;
    sv.gateway = 0;
    run("no network at all (the gateway is gone too): waits up to 10 minutes", 300);
    assert(ended == V_CONNECTING && took_ms >= 300000 && conn <= 14);

    // A voice server taken away with none following (VOICE_SERVER_UPDATE without an endpoint).
    pthread_mutex_lock(&lock);
    cur = NULL;
    copy(want_channel, sizeof want_channel, "2");
    op4_due = 0;
    pthread_mutex_unlock(&lock);
    cJSON *gone = cJSON_Parse("{\"token\":\"t\",\"guild_id\":\"1\",\"endpoint\":null}");
    voice_on_server(gone);
    cJSON_Delete(gone);
    assert(state == V_CONNECTING);
    for (int i = 0; i < 19; i++)
        sim_ms += 1000, voice_tick();
    assert(!op4_due);
    for (int i = 0; i < 3; i++)
        sim_ms += 1000, voice_tick();
    assert(op4_due && state == V_JOINING);
    puts("voice recovery: all passed");
    return 0;
}
