// SPDX-License-Identifier: AGPL-3.0-or-later
// The real op 15 sender (src/voice.c video_wants_tick) when the app leaves the screen: no video SSRC
// is forwarded, every speaker's audio still is. ovl19..ovl21 sent {"any":0} here and the call went silent.
#undef NDEBUG
#include <assert.h>
#include "ws.h"
static int wants_ws_send(ws_conn *ws, int opcode, const void *data, size_t len);
#define ws_send wants_ws_send
#define vau_video_get_quality wants_quality // no decoder here: the test says who is watched
#include "../src/voice.c"
#undef ws_send
#undef vau_video_get_quality
#include "sfu_wants.h"

static const char *watched; // this user is open in the viewer: the ladder's top tier (VROLE_WATCH)
int wants_quality(const char *user, vau_video_quality *q)
{
    if (!watched || strcmp(user, watched))
        return 0;
    memset(q, 0, sizeof *q);
    q->role = VROLE_WATCH;
    q->tier = vmode_start_tier(VMODE_FULL, VROLE_WATCH);
    return 1;
}

static char last[8192];
static int sent;
static int wants_ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws, (void)opcode;
    assert(len < sizeof last);
    memcpy(last, data, len);
    last[len] = 0;
    sent++;
    return 0;
}

static void camera(vthread *t, const char *user, unsigned audio, unsigned video, unsigned second)
{
    char j[400];
    int n = snprintf(j, sizeof j,
                     "{\"op\":12,\"d\":{\"user_id\":\"%s\",\"audio_ssrc\":%u,\"video_ssrc\":%u,\"rtx_ssrc\":%u,\"streams\":["
                     "{\"type\":\"video\",\"rid\":\"100\",\"ssrc\":%u,\"rtx_ssrc\":%u,\"active\":true,\"quality\":100}",
                     user, audio, video, video + 1, video, video + 1);
    if (second)
        n += snprintf(j + n, sizeof j - (size_t)n,
                      ",{\"type\":\"video\",\"rid\":\"50\",\"ssrc\":%u,\"rtx_ssrc\":%u,\"active\":true,\"quality\":50}", second,
                      second + 1);
    snprintf(j + n, sizeof j - (size_t)n, "]}}");
    assert(on_text(t, j) == 0);
}

int main(void)
{
    char dir[] = "/tmp/dcord-wants-XXXXXX";
    assert(mkdtemp(dir));
    prefs_load(dir, 1);
    assert(prefs_set("video_mode", VMODE_FULL) == 0);
    static vthread t;
    t.video = 1;
    snprintf(t.user_id, sizeof t.user_id, "900");
    cur = att_owner = &t;
    int64_t now = 1000000;

    // The console's call (ovl21 core.log 14358-14363): three cameras, plus a speaker with no camera (8397).
    vau_video_focus_beat(1);
    camera(&t, "222850712852234240", 8124, 8125, 0);
    camera(&t, "837392954917388330", 8703, 8704, 8706);
    camera(&t, "1263882247040274514", 8709, 8710, 0);
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 1);
    printf("  on screen:     %s\n", last);
    assert(sfu_forwards(last, 8125) && sfu_forwards(last, 8124) && sfu_forwards(last, 8397));

    vau_video_focus_beat(0); // a game comes to the front
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 2);
    printf("  not on screen: %s\n", last);
    const unsigned audio[] = {8124, 8703, 8709, 8397}, video[] = {8125, 8704, 8706, 8710};
    for (int i = 0; i < 4; i++)
        assert(sfu_forwards(last, audio[i]) && !sfu_forwards(last, video[i]));
    assert(!sfu_forwards("{\"op\":15,\"d\":{\"any\":0}}", 8124)); // ovl21's message: the voices stop too
    for (int i = 0; i < 100; i++)
        assert(video_wants_tick(&t, now += 300) == 0);
    assert(sent == 2); // nothing more while away

    camera(&t, "1175534820751851636", 8697, 8698, 0); // a camera starts while we play
    assert(sfu_forwards(last, 8698) && video_wants_tick(&t, now += 300) == 0 && sent == 3);
    assert(!sfu_forwards(last, 8698) && !sfu_forwards(last, 8125) && sfu_forwards(last, 8697) && sfu_forwards(last, 8397));

    vau_video_focus_beat(1); // back: video again, op 15 names every camera that is on
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 4);
    assert(sfu_forwards(last, 8125) && sfu_forwards(last, 8698) && sfu_forwards(last, 8397));

    // One camera open in the viewer at 1080p: its highest layer is asked for and nobody's audio is
    // touched; a game in front then stops it by name like the rest, "any" never 0.
    watched = "837392954917388330";
    t.wants_sent = 0; // what a new tier does (vau_video_quality_gen)
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 5 && strstr(last, "\"8704\":100") && strstr(last, "\"any\":25"));
    printf("  1080p viewer:  %s\n", last);
    for (int i = 0; i < 4; i++)
        assert(sfu_forwards(last, audio[i]));
    vau_video_focus_beat(0);
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 6 && strstr(last, "\"any\":25"));
    for (int i = 0; i < 4; i++)
        assert(sfu_forwards(last, audio[i]) && !sfu_forwards(last, video[i]));
    vau_video_focus_beat(1);
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 7 && strstr(last, "\"8704\":100"));
    watched = NULL;

    assert(prefs_set("video_mode", VMODE_OFF) == 0); // the Settings switch in a call: the same rule
    assert(video_wants_tick(&t, now += 300) == 0 && sent == 8);
    assert(!sfu_forwards(last, 8125) && sfu_forwards(last, 8124) && sfu_forwards(last, 8397));

    // 25 cameras, all seen through op 12, and the app's list (src/video_live.h): only those on it are asked
    // for, every other one is stopped by name (the 17th and later used to come at T0 unasked), and nobody's
    // audio is touched. The same content again is not sent.
    assert(prefs_set("video_mode", VMODE_FULL) == 0);
    n_vpeers = 0;
    for (unsigned i = 0; i < 25; i++) {
        char id[24];
        snprintf(id, sizeof id, "%u", 5000 + i);
        camera(&t, id, 20000 + i, 30000 + 10 * i, i % 2 ? 30005 + 10 * i : 0);
    }
    vau_video_set_live(NULL);
    now += 60000;
    for (int round = 0; round < 3; round++) {
        if (round == 1)
            vau_video_set_live("5024,5017,5003"); // the last to come first
        if (round == 2)
            vau_video_set_live("5000,5001,5002");
        const int before = sent;
        assert(video_wants_tick(&t, now += 2100) == 0 && sent == before + 1);
        int on = 0;
        for (unsigned i = 0; i < 25; i++) {
            const int live = round == 0 ? i < VDEC_CAMERAS : round == 1 ? i == 24 || i == 17 || i == 3 : i < 3;
            const int f = sfu_forwards(last, 30000 + 10 * i);
            on += f;
            assert(f == live || VDEC_CAMERAS < 3);
            assert(sfu_forwards(last, 20000 + i) && (live || !(i % 2) || !sfu_forwards(last, 30005 + 10 * i)));
        }
        assert(on <= VDEC_CAMERAS); // no newer field of vthread: negctl22.sh builds this against ovl21's voice.c
        t.wants_gen--; // a decoder opened at the tier it was asked at
        assert(video_wants_tick(&t, now += 2100) == 0 && sent == before + 1);
    }
    puts("  25 cameras:    only the live ones asked for, all others stopped by name, every voice on");

    uint32_t s[VWANTS_OFF_MAX];
    int q[VWANTS_OFF_MAX], n = 0;
    for (unsigned i = 1; i < 1000; i++)
        n = vwants_off_add(s, q, n, VWANTS_OFF_MAX, i, 7);
    assert(n == VWANTS_OFF_MAX && vwants_off_add(s, q, 3, VWANTS_OFF_MAX, 1, 0) == 3 && s[6] == 8 && vwants_any() > 0);
    puts("voice wants: app away or video Off stops every video SSRC and never an audio one; return restores video. All passed");
    return 0;
}
