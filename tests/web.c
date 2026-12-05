// SPDX-License-Identifier: AGPL-3.0-or-later
// The control API's request helpers (src/web.c, included for its statics): ids, query
// strings, %-decoding, the image proxy's allowlist, the REST reply wrapper and the core key.
#define vau_routes web_routes
#define usb_headset_devices web_usb_devices
#define usb_headset_rescan web_usb_rescan
#include "../src/web.c"
#undef vau_routes
#undef usb_headset_devices
#undef usb_headset_rescan

#include <assert.h>
#include <sys/stat.h>

static const char *audio_owner = "app";
static int audio_choice, audio_fallback;
static vau_route_status audio_input = {0, "app", 0};
void web_routes(vau_route_status *speaker, vau_route_status *microphone)
{
    *speaker = (vau_route_status){audio_choice, audio_owner, audio_fallback};
    *microphone = audio_input;
}

static usb_headset_device usb_fixture[] = {
    {.vid = 0x1234, .pid = 0x5678, .name = "Desk mic", .can_record = 1, .eligible = 1, .active = 1, .active_in = 1,
     .reason = "In use"},
    {.vid = 0xffff, .pid = 1, .name = "PS5 headset", .can_play = 1, .can_record = 1,
     .kernel_driver_attached = 1, .reason = "PS5 is using it; taken during calls"},
    {.vid = 2, .pid = 3, .name = "USB DAC", .can_play = 1, .reason = "Replug to use again"},
};
static size_t usb_count;
static int usb_rescans;
void web_usb_rescan(void) { usb_rescans++; }
size_t web_usb_devices(usb_headset_device *out, size_t capacity)
{
    for (size_t i = 0; out && i < capacity && i < usb_count; i++) out[i] = usb_fixture[i];
    return usb_count;
}

static void usb_inventory_json(void)
{
    for (usb_count = 0; usb_count <= 3; usb_count += 3) {
        char *json = voice_json();
        cJSON *o = cJSON_Parse(json);
        free(json);
        assert(o);
        cJSON *devices = cJSON_GetObjectItemCaseSensitive(o, "usb_devices");
        assert(cJSON_IsArray(devices) && cJSON_GetArraySize(devices) == (int)usb_count);
        for (size_t i = 0; i < usb_count; i++) {
            cJSON *d = cJSON_GetArrayItem(devices, (int)i);
            assert(cJSON_GetNumberValue(cJSON_GetObjectItem(d, "vid")) == usb_fixture[i].vid);
            assert(cJSON_GetNumberValue(cJSON_GetObjectItem(d, "pid")) == usb_fixture[i].pid);
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "name")), usb_fixture[i].name));
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "play")) == usb_fixture[i].can_play);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "record")) == usb_fixture[i].can_record);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "ps5")) == usb_fixture[i].kernel_driver_attached);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "active")) == usb_fixture[i].active);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "active_out")) == usb_fixture[i].active_out);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "active_in")) == usb_fixture[i].active_in);
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "reason")), usb_fixture[i].reason));
        }
        cJSON_Delete(o);
    }
    usb_count = 0;
}

static void usb_prefs_api(void)
{
    char directory[] = "/tmp/web-usb-prefs-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    const char *bodies[] = {
        "{\"usb_headset\":2,\"usb_headset_vid\":4660,\"usb_headset_pid\":22136}",
        "{\"usb_headset\":3}", "{\"usb_headset\":1}", "{\"usb_headset\":0}",
        "{\"usb_headset\":4}", "{\"usb_headset_vid\":65536}", "{\"usb_headset_pid\":-1}",
        "{\"usb_headset\":1.5}", "{\"usb_headset_vid\":\"4660\"}"
    };
    for (size_t i = 0; i < sizeof bodies / sizeof *bodies; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        api_prefs(sv[0], bodies[i]);
        close(sv[0]);
        char reply[2048];
        ssize_t n = read(sv[1], reply, sizeof reply - 1);
        assert(n > 0);
        reply[n] = 0;
        close(sv[1]);
        assert(strstr(reply, i < 4 ? "202 Accepted" : "400 Bad Request"));
    }
    prefs_load(directory, 1);
    assert(prefs_get("usb_headset") == 0 && prefs_get("usb_headset_vid") == 4660 && prefs_get("usb_headset_pid") == 22136);
    // Inventory survives Off, including the kernel-held device and its explanation.
    usb_inventory_json();
    char path[256];
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0 && rmdir(directory) == 0);
}

static void relay_api(const char *key)
{
    cJSON *ready = cJSON_Parse("{\"user\":{\"id\":\"123\",\"username\":\"Tester\"}}");
    chat_dispatch("READY", ready);
    cJSON_Delete(ready);
    char me[32]; assert(chat_me_id(me, sizeof me));
    char directory[] = "/tmp/web-relay-prefs-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    char *text = voice_json();
    cJSON *json = cJSON_Parse(text); free(text);
    cJSON *overlay = cJSON_GetObjectItemCaseSensitive(json, "overlay");
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(overlay, "relay")));
    assert(!cJSON_GetObjectItemCaseSensitive(overlay, "pick"));
    cJSON_Delete(json);
    const char *bodies[] = {"{}", "{\"dir\":\"both\"}", "{\"dir\":\"input\"}", "{\"dir\":\"output\"}"};
    for (int i = 0; i < 6; i++) {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        const char *body = bodies[i < 2 ? 2 : i - 2];
        char request[1024];
        int length = snprintf(request, sizeof request,
            "POST /api/voice/relay_pick HTTP/1.0\r\nHost: localhost\r\n%sX-Core-Key: %s\r\nContent-Length: %zu\r\n\r\n%s",
            i == 0 ? "" : "X-Discord-Native: 1\r\n", i == 1 ? "wrong" : key, strlen(body), body);
        assert(write(sv[1], request, (size_t)length) == length);
        handle(sv[0], 1); close(sv[0]);
        char response[2048]; ssize_t n = read(sv[1], response, sizeof response - 1); close(sv[1]);
        assert(n > 0); response[n] = 0;
        assert(strstr(response, i < 2 ? "403 Forbidden" : i < 4 ? "400 Bad Request" : "202 Accepted"));
    }
    // A device screen was entered, or Refresh: one request, one scan asked for; not without the key.
    for (int keyed = 0; keyed < 2; keyed++) {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char request[512];
        int length = snprintf(request, sizeof request, "POST /api/voice/usb_scan HTTP/1.0\r\nHost: localhost\r\n"
            "X-Discord-Native: 1\r\nX-Core-Key: %s\r\nContent-Length: 2\r\n\r\n{}", keyed ? key : "wrong");
        assert(write(sv[1], request, (size_t)length) == length);
        handle(sv[0], 1); close(sv[0]);
        char response[2048]; ssize_t n = read(sv[1], response, sizeof response - 1); close(sv[1]);
        assert(n > 0); response[n] = 0;
        assert(strstr(response, keyed ? "202 Accepted" : "403 Forbidden") && usb_rescans == keyed);
    }
    chat_reset();
    text = voice_json(); json = cJSON_Parse(text); free(text);
    overlay = cJSON_GetObjectItemCaseSensitive(json, "overlay");
    cJSON *pick = cJSON_GetObjectItemCaseSensitive(overlay, "pick");
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(pick, "seq")) == 2);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pick, "dir")), "output"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pick, "result")), "failed")); // Host reload refuses.
    assert(prefs_get("overlay") == 1 && prefs_get("speaker") == 0 && prefs_get("microphone") == 0);
    cJSON_Delete(json);
    char path[256]; snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0 && rmdir(directory) == 0);
}

// GET /api/video_frame through handle(): the key is needed, a bad user is refused, decoding off
// is 409, and with decoding on but no decoder for the user (no camera; the host core has no
// FFmpeg) it is 404. The 200 body itself is checked in tests/video_frame.c (vframe_build_reply).
static void video_frame_api(const char *key)
{
    char directory[] = "/tmp/web-video-prefs-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    struct { const char *query; int keyed, decode; const char *want; } cases[] = {
        {"user=42&after=0", 0, 1, "403 Forbidden"},
        {"user=4x2&after=0", 1, 1, "400 Bad Request"},
        {"after=0", 1, 1, "400 Bad Request"},
        {"user=42&after=0", 1, 0, "409 Conflict"},
        {"user=42&after=0&max_w=640&max_h=360", 1, 1, "404 Not Found"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        assert(prefs_set("video_decode", cases[i].decode) == 0);
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char request[512];
        int length = snprintf(request, sizeof request,
                              "GET /api/video_frame?%s HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                              "X-Core-Key: %s\r\nContent-Length: 0\r\n\r\n",
                              cases[i].query, cases[i].keyed ? key : "wrong");
        assert(write(sv[1], request, (size_t)length) == length);
        handle(sv[0], 1);
        close(sv[0]);
        char response[1024];
        ssize_t n = read(sv[1], response, sizeof response - 1);
        close(sv[1]);
        assert(n > 0);
        response[n] = 0;
        if (!strstr(response, cases[i].want))
            printf("video_frame case %zu: %s\n", i, response);
        assert(strstr(response, cases[i].want));
    }
    // The pace table: a user's second frame within the interval waits; another user does not.
    assert(vframe_pace_take("7", 1000, VFRAME_MIN_INTERVAL_MS) &&
           !vframe_pace_take("7", 1000 + VFRAME_MIN_INTERVAL_MS - 1, VFRAME_MIN_INTERVAL_MS));
    assert(vframe_pace_take("8", 1001, VFRAME_MIN_INTERVAL_MS) &&
           vframe_pace_take("7", 1000 + VFRAME_MIN_INTERVAL_MS, VFRAME_MIN_INTERVAL_MS));
    // A tier's own pace (video_policy.h): T0 tiles at 5 fps wait 200 ms, not 67.
    assert(vframe_pace_take("9", 5000, 200) && !vframe_pace_take("9", 5000 + VFRAME_MIN_INTERVAL_MS, 200) &&
           vframe_pace_take("9", 5200, 200));
    assert(prefs_set("video_decode", 0) == 0);
    char path[256];
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0 && rmdir(directory) == 0);
    puts("web: /api/video_frame key, user check, 409 decode off, 404 no stream, per-user pace passed");
}

// GET /api/video_au through handle() (src/video_au.h): key, local only, user check, 409 while
// video_hwdec is 0, 204 when nothing is queued; then the synthetic source (video_hwdec_synth) served
// from a real stream: records that parse, in sequence, the first a keyframe with RESTART and its size.
static size_t video_au_get(const char *key, const char *query, int local, char *response, size_t cap)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    char request[512];
    int length = snprintf(request, sizeof request,
                          "GET /api/video_au?%s HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                          "X-Core-Key: %s\r\nContent-Length: 0\r\n\r\n",
                          query, key);
    assert(write(sv[1], request, (size_t)length) == length);
    handle(sv[0], local);
    close(sv[0]);
    size_t got = 0;
    for (ssize_t n; got < cap - 1 && (n = read(sv[1], response + got, cap - 1 - got)) > 0;)
        got += (size_t)n;
    close(sv[1]);
    response[got] = 0;
    return got;
}

static void video_au_api(const char *key)
{
    char directory[] = "/tmp/web-hwdec-prefs-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    static char response[1 << 20];
    struct { const char *query; const char *key; int local, hwdec; const char *want; } cases[] = {
        {"user=42&after=0", "wrong", 1, 1, "403 Forbidden"},
        {"user=42&after=0", NULL, 0, 1, "403 Forbidden"}, // not from this console
        {"user=4x2&after=0", NULL, 1, 1, "400 Bad Request"},
        {"user=42&after=0", NULL, 1, 0, "409 Conflict"},
        {"user=42&after=0&wait=0", NULL, 1, 1, "204 No Content"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        assert(prefs_set("video_hwdec", cases[i].hwdec) == 0);
        video_au_get(cases[i].key ? cases[i].key : key, cases[i].query, cases[i].local, response, sizeof response);
        if (!strstr(response, cases[i].want))
            printf("video_au case %zu: %.200s\n", i, response);
        assert(strstr(response, cases[i].want));
    }
    // The synthetic stream: the first GET subscribes and starts the source thread.
    setenv("DCORD_HWDEC_SYNTH", "tests/data/video-320x180-cbp.h264", 1);
    assert(prefs_set("video_hwdec", 1) == 0 && prefs_set("video_hwdec_synth", 1) == 0);
    static uint8_t au[VFWD_MAX_AU];
    vfwd_reader rd;
    vfwd_reader_init(&rd, au, sizeof au);
    vfwd_follow fl;
    vfwd_follow_init(&fl);
    uint64_t after = 0;
    unsigned records = 0, keys = 0, decodable = 0, batches = 0;
    vfwd_hdr first = {0};
    for (int tries = 0; tries < 60 && records < 20; tries++) {
        char q[96];
        snprintf(q, sizeof q, "user=%s&after=%llu&wait=200", VFWD_SYNTH_USER, (unsigned long long)after);
        const size_t n = video_au_get(key, q, 1, response, sizeof response);
        const char *body = strstr(response, "\r\n\r\n");
        assert(n && body);
        if (!strstr(response, "200 OK")) {
            assert(strstr(response, "204 No Content"));
            continue;
        }
        batches++;
        const uint8_t *p = (const uint8_t *)body + 4;
        size_t left = n - (size_t)(p - (const uint8_t *)response);
        vfwd_reader_reset(&rd);
        while (left) {
            size_t used = 0;
            vfwd_hdr h = {0};
            const int rc = vfwd_reader_feed(&rd, p, left, &used, &h);
            assert(rc >= 0);
            p += used;
            left -= used;
            if (rc != 1)
                continue;
            if (!records)
                first = h;
            records++;
            keys += (h.flags & VFWD_FLAG_KEY) != 0;
            decodable += (vfwd_follow_next(&fl, &h) & VFWD_DO_DECODE) != 0;
            assert(h.au_len > 0 && h.seq > after && h.at_us > 0);
            after = h.seq;
        }
        assert(vfwd_reader_idle(&rd)); // a batch ends between records
    }
    assert(records >= 20 && keys >= 1 && decodable == records && fl.gaps == 0);
    assert((first.flags & VFWD_FLAG_KEY) && (first.flags & VFWD_FLAG_RESTART) && first.width == 320 && first.height == 180);
    printf("web: /api/video_au synthetic: %u records in %u batches, %u keyframes, first %u B %ux%u flags 0x%x\n", records,
           batches, keys, first.au_len, first.width, first.height, first.flags);
    assert(prefs_set("video_hwdec_synth", 0) == 0 && prefs_set("video_hwdec", 0) == 0);
    unsetenv("DCORD_HWDEC_SYNTH");
    char path[256];
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0 && rmdir(directory) == 0);
    puts("web: /api/video_au key, local only, user check, 409 hwdec off, 204 empty, synthetic stream records passed");
}

static void effective_owner_json(void)
{
    static const char *const owners[] = {"app", "bluetooth", "usb_headset"};
    for (unsigned i = 0; i < sizeof owners / sizeof owners[0]; ++i) {
        audio_owner = owners[i];
        char *json = voice_json();
        assert(json);
        cJSON *o = cJSON_Parse(json);
        free(json);
        assert(o);
        assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(o, "controller_available")));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "controller")), "off"));
        cJSON *owner = cJSON_GetObjectItemCaseSensitive(o, "effective_owner");
        assert(cJSON_IsString(owner) && !strcmp(owner->valuestring, owners[i]));
        cJSON *output = cJSON_GetObjectItemCaseSensitive(o, "output");
        const char *legacy = i == 0 ? "tv" : owners[i];
        assert(cJSON_IsString(output) && !strcmp(output->valuestring, legacy));
        cJSON *speaker = cJSON_GetObjectItemCaseSensitive(o, "speaker");
        cJSON *microphone = cJSON_GetObjectItemCaseSensitive(o, "microphone");
        assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(speaker, "choice")) == 0);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(speaker, "effective")), owners[i]));
        assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(speaker, "fallback")));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(microphone, "effective")), "app"));
        cJSON *preferences = cJSON_GetObjectItemCaseSensitive(o, "prefs");
        cJSON *saved = cJSON_GetObjectItemCaseSensitive(preferences, "controller_audio");
        assert(cJSON_IsNumber(saved) && saved->valueint == prefs_get("controller_audio"));
        cJSON_Delete(o);
    }
    audio_owner = "bluetooth";
    audio_choice = 4;
    audio_fallback = 1;
    audio_input = (vau_route_status){3, "bluetooth", 0};
    char *json = voice_json();
    cJSON *o = cJSON_Parse(json);
    free(json);
    assert(o);
    cJSON *speaker = cJSON_GetObjectItemCaseSensitive(o, "speaker");
    cJSON *microphone = cJSON_GetObjectItemCaseSensitive(o, "microphone");
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(speaker, "choice")) == 4);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(speaker, "effective")), "bluetooth"));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(speaker, "fallback")));
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(microphone, "choice")) == 3);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(microphone, "effective")), "bluetooth"));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(microphone, "fallback")));
    cJSON_Delete(o);
    audio_owner = "app";
    audio_choice = audio_fallback = 0;
    audio_input = (vau_route_status){0, "app", 0};
}

// main.c's, which this test does not link.
int core_sign_out(void)
{
    return -1;
}
static atomic_int quit_calls;
void core_quit(int forget_token)
{
    assert(atomic_load(&quitting)); // published before teardown begins
    atomic_fetch_add(&quit_calls, 1);
    (void)forget_token;
}
void core_end_calls(void)
{
}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

static int allowed(const char *url)
{
    char host[128];
    return image_target(url, host) != NULL;
}

// What reply_rest sends for a Discord reply, read back from a socket pair.
static void rest_reply(int status, const char *body, char *out, size_t cap)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    http_response r = {.status = status, .body = body ? strdup(body) : NULL, .body_len = body ? strlen(body) : 0};
    reply_rest(sv[0], r);
    close(sv[0]);
    size_t n = 0;
    for (ssize_t got; n + 1 < cap && (got = read(sv[1], out + n, cap - n - 1)) > 0;)
        n += (size_t)got;
    out[n] = 0;
    close(sv[1]);
}

static void quitting_api(const char *key)
{
    const char *targets[] = {"/api/quit", "/api/state", "/api/chat", "/api/voice",
                             "/api/events?wait=20", "/api/reconnect", "/api/browser-login",
                             "/api/prefs", "/api/quit"};
    int preference = prefs_get("speaker");
    for (size_t i = 0; i < sizeof targets / sizeof *targets; ++i) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char request[1024], response[2048];
        int n = snprintf(request, sizeof request,
                         "%s %s HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                         "X-Core-Key: %s\r\nContent-Length: 13\r\n\r\n{\"speaker\":4}",
                         i == 0 || i >= 5 ? "POST" : "GET", targets[i], key);
        assert(write(sv[1], request, (size_t)n) == n);
        handle(sv[0], 1);
        if (i != 0) // /api/quit closes its acknowledgement before core_quit
            close(sv[0]);
        size_t used = 0;
        for (ssize_t got; (got = read(sv[1], response + used, sizeof response - used - 1)) > 0;)
            used += (size_t)got;
        response[used] = 0;
        close(sv[1]);
        if (i == 0)
            assert(strstr(response, "200 OK") && strstr(response, "{\"ok\":true}"));
        else
            assert(strstr(response, "503 Service Unavailable") &&
                   strstr(response, "Content-Length: 17\r\n") &&
                   strstr(response, "\r\n\r\n{\"quitting\":true}"));
        assert(quit_calls == 1 && prefs_get("speaker") == preference);
    }
    // A request dispatched before quit cannot send a late normal response.
    char response[512];
    rest_reply(200, "{\"state\":\"ready\"}", response, sizeof response);
    assert(strstr(response, "503 Service Unavailable") && strstr(response, "{\"quitting\":true}"));
    assert(!strstr(response, "ready"));
}

struct quit_racer {
    int fd, forget_token, won;
    pthread_barrier_t *gate;
};

static void *race_quit(void *arg)
{
    struct quit_racer *racer = arg;
    pthread_barrier_wait(racer->gate);
    // These requests already passed handle's initial quitting check. Exercise
    // the same ownership gate used by both /api/quit and /api/signout.
    racer->won = acknowledge_quit(racer->fd);
    if (racer->won)
        core_quit(racer->forget_token);
    return NULL;
}

static void concurrent_quit(void)
{
    enum { COUNT = 3 }; // quit, sign-out, second quit
    pthread_barrier_t gate;
    pthread_t threads[COUNT];
    struct quit_racer racers[COUNT];
    int sockets[COUNT][2];
    assert(pthread_barrier_init(&gate, NULL, COUNT) == 0);
    for (int i = 0; i < COUNT; ++i) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets[i]) == 0);
        racers[i] = (struct quit_racer){sockets[i][0], i == 1, 0, &gate};
        assert(pthread_create(&threads[i], NULL, race_quit, &racers[i]) == 0);
    }
    int winners = 0;
    for (int i = 0; i < COUNT; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
        winners += racers[i].won;
        close(sockets[i][0]);
        char response[512];
        size_t used = 0;
        for (ssize_t got; used + 1 < sizeof response &&
             (got = read(sockets[i][1], response + used, sizeof response - used - 1)) > 0;)
            used += (size_t)got;
        response[used] = 0;
        close(sockets[i][1]);
        if (racers[i].won)
            assert(strstr(response, "200 OK") && strstr(response, "{\"ok\":true}"));
        else
            assert(strstr(response, "503 Service Unavailable") && strstr(response, "{\"quitting\":true}"));
    }
    assert(winners == 1 && atomic_load(&quit_calls) == 1);
    assert(!web_begin_quit()); // the teardown owner cannot be claimed again
    assert(pthread_barrier_destroy(&gate) == 0);
    // Isolate the next fixture; a real core never resets quitting.
    atomic_store(&quit_calls, 0);
    atomic_store(&quitting, 0);
}

int main(void)
{
    effective_owner_json();
    usb_prefs_api();
    assert(is_id("1165665327712063540") && !is_id("") && !is_id("12a") && !is_id("1/../2"));
    assert(!is_id("123456789012345678901234")); // 24 digits: longer than any snowflake

    char v[32];
    assert(query_get("channel=11&guild=22", "guild", v, sizeof v) == 0 && strcmp(v, "22") == 0);
    assert(query_get("channel=11&guild=22", "channel", v, sizeof v) == 0 && strcmp(v, "11") == 0);
    assert(query_get("xchannel=1", "channel", v, sizeof v) == -1); // whole keys only
    assert(query_get("v=", "v", v, sizeof v) == 0 && !v[0]);
    assert(query_get("a=1", "b", v, sizeof v) == -1 && query_get(NULL, "a", v, sizeof v) == -1);
    assert(query_get("a=0123456789", "a", v, 4) == -1); // too long for out: refused, not cut

    char s[64] = "https%3A%2F%2Fcdn.discordapp.com%2Fa+b%25";
    url_decode(s);
    assert(strcmp(s, "https://cdn.discordapp.com/a b%") == 0);
    strcpy(s, "end%4");
    url_decode(s); // a cut escape stays as it is
    assert(strcmp(s, "end%4") == 0);

    assert(allowed("https://cdn.discordapp.com/avatars/1/a.png"));
    assert(allowed("https://media.discordapp.net/attachments/1/2/x.png?format=png"));
    assert(allowed("https://images-ext-1.discordapp.net/external/abc"));
    assert(allowed("https://cdn.jsdelivr.net/gh/jdecked/twemoji@15/assets/72x72/1f600.png"));
    assert(!allowed("https://cdn.jsdelivr.net/gh/someone/else@1/x.png"));       // that project only
    assert(!allowed("https://cdn.jsdelivr.net/gh/jdecked/twemoji@15/../../x")); // no climbing out
    assert(!allowed("https://cdn.discordapp.com.evil.example/x"));
    assert(!allowed("https://evil.example/cdn.discordapp.com/x"));
    assert(!allowed("https://images-ext-1.discordapp.net.evil.example/x"));
    assert(!allowed("http://cdn.discordapp.com/x"));              // TLS only
    assert(!allowed("https://cdn.discordapp.com/x\r\nHost: evil")); // no extra headers
    assert(!allowed("https://cdn.discordapp.com/x y"));
    {
        // An embed picture through images-ext, percent-encoded as the app sends it (about 1.5 KB,
        // an Instagram post's length): read whole, decoded, and allowed.
        char query[IMAGE_URL_MAX + 8], got[IMAGE_URL_MAX];
        int n = snprintf(query, sizeof query, "url=https%%3A%%2F%%2Fimages-ext-1.discordapp.net%%2Fexternal%%2Fh%%2F"
                                              "%%253Fstp%%253Ddst-jpg%%2Fhttps%%2Fscontent.cdninstagram.com%%2Fv");
        while (n < 1500)
            n += snprintf(query + n, sizeof query - (size_t)n, "%%2Fseg");
        assert(query_get(query, "url", got, 1024) != 0); // the old buffer refused it
        assert(query_get(query, "url", got, sizeof got) == 0);
        url_decode(got);
        assert(strncmp(got, "https://images-ext-1.discordapp.net/external/h/%3Fstp%3Ddst-jpg/https/", 70) == 0);
        assert(allowed(got));
    }

    char out[512];
    rest_reply(200, "{\"id\":\"1\"}", out, sizeof out);
    assert(strstr(out, "200 OK") && strstr(out, "{\"status\":200,\"body\":{\"id\":\"1\"}}"));
    rest_reply(502, "<html>Bad gateway</html>", out, sizeof out); // a proxy's page: status kept, body null
    assert(strstr(out, "{\"status\":502,\"body\":null}"));
    rest_reply(-1, NULL, out, sizeof out); // no answer at all
    assert(strstr(out, "{\"status\":-1,\"body\":null}"));

    // The key: none passes before the core made one, then only its 64 characters as a header.
#define REQ_FMT "POST /api/send HTTP/1.0\r\nX-Core-Key: %s\r\nContent-Length: 0\r\n\r\n"
    char req[256];
    snprintf(req, sizeof req, REQ_FMT, "");
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4) && !core_key_ok("", 0));
    unsigned char raw[32];
    for (int i = 0; i < 32; i++)
        raw[i] = (unsigned char)(i * 37 + 5);
    char dir[] = "/tmp/web-test-XXXXXX";
    assert(mkdtemp(dir));
    assert(core_key_make(dir, raw) == 0);
    char path[64], disk[CORE_KEY_LEN + 1] = "";
    snprintf(path, sizeof path, "%s/control.key", dir);
    struct stat st;
    assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0644 && st.st_size == CORE_KEY_LEN);
    FILE *f = fopen(path, "r");
    assert(f && fread(disk, 1, CORE_KEY_LEN, f) == CORE_KEY_LEN);
    fclose(f);
    unlink(path);
    core_key_keep(); // a reinstall took the file: written again
    assert(stat(path, &st) == 0 && st.st_size == CORE_KEY_LEN);
    unlink(path);
    rmdir(dir);
    assert(strncmp(disk, "05", 2) == 0); // hex of raw[0]
    snprintf(req, sizeof req, REQ_FMT, disk);
    assert(key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    char wrong[CORE_KEY_LEN + 1];
    memcpy(wrong, disk, sizeof wrong);
    wrong[CORE_KEY_LEN - 1] ^= 1;
    snprintf(req, sizeof req, REQ_FMT, wrong);
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    wrong[CORE_KEY_LEN - 1] = 0; // one short
    snprintf(req, sizeof req, REQ_FMT, wrong);
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    snprintf(req, sizeof req, "POST /api/send HTTP/1.0\r\nX-Core-Key: %sx\r\n\r\n", disk); // one long
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    snprintf(req, sizeof req, "POST /api/send HTTP/1.0\r\nContent-Length: 77\r\n\r\n\r\nX-Core-Key: %s\r\n", disk);
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4)); // in the body: not a header
    assert(core_key_ok(disk, CORE_KEY_LEN) && !core_key_ok(disk, CORE_KEY_LEN - 1));

    relay_api(disk);
    video_frame_api(disk);
    video_au_api(disk);

    // /api/state is open: the login QR only goes to the key holder.
    status_state("login");
    status_qr("https://discord.com/ra/test");
    char *state = status_json(0, NULL);
    assert(!strstr(state, "\"qr"));
    free(state);
    state = status_json(1, NULL);
    assert(strstr(state, "\"qr_url\":\"https://discord.com/ra/test\""));
    free(state);
    concurrent_quit();
    quitting_api(disk);
    puts("web: ids, queries, decoding, image allowlist, REST replies, core key, USB inventory, integer prefs API, protected relay pick, status, concurrent quit ownership and quitting replies passed");
    return 0;
}
