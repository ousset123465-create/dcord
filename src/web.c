#include "web.h"
#include "json_num.h"

#include <sys/time.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <errno.h>
#include <unistd.h>

#include <cJSON.h>

#include "chat.h"
#include "core_key.h"
#include "gateway.h"
#include "http.h"
#include "log.h"
#include "ratelimit.h"
#include "status.h"
#include "update.h"
#include "voice.h"
#include "voice_audio.h"
#include "user_audio.h"
#include "controller_voice.h"
#include "broadcast.h"
#include "prefs.h"
#include "usb_headset.h"
#include "build_config.h"
#include "headset.h"
#include "game_audio.h"
#include "overlay.h"
#include "rp_pair.h"
#include "stream.h"
#include "browser_auth.h"
#include "voice_note.h"
#include "voice_video.h"
#include "video_frame.h"
#include "video_au.h"
#include "video_watch.h"
#include "video_policy.h"

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#endif


static atomic_int quitting;

int web_begin_quit(void)
{
    return !atomic_exchange(&quitting, 1);
}

static void reply_raw(int c, const char *status, const char *type, const void *body, size_t len)
{
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     status, type, len);
    send(c, head, (size_t)n, 0);
    for (const char *p = body; len > 0;) {
        ssize_t w = send(c, p, len, 0);
        if (w <= 0)
            break;
        p += w;
        len -= (size_t)w;
    }
}

static void reply(int c, const char *status, const char *type, const void *body, size_t len)
{
    // This also covers replies from requests already in flight when quit began.
    if (atomic_load(&quitting)) {
        static const char marker[] = "{\"quitting\":true}";
        reply_raw(c, "503 Service Unavailable", "application/json", marker, sizeof marker - 1);
        return;
    }
    reply_raw(c, status, type, body, len);
}

static int acknowledge_quit(int c)
{
    // Publish before acknowledging: the next app can start as soon as this reply
    // reaches it. The listener stays bound until teardown releases all resources.
    if (!web_begin_quit()) {
        reply(c, "503 Service Unavailable", "application/json", "", 0);
        return 0;
    }
    reply_raw(c, "200 OK", "application/json", "{\"ok\":true}", 11);
    return 1; // only the winner may run core_quit
}

// Snowflake check: IDs go into Discord API paths, so digits only.
static int is_id(const char *s)
{
    size_t n = strspn(s, "0123456789");
    return n > 0 && n < 24 && s[n] == 0;
}

// Value of key in a query string ("a=1&b=2") into out; 0 when found.
static int query_get(const char *q, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t n = strcspn(p + klen + 1, "&");
            if (n >= cap)
                return -1;
            memcpy(out, p + klen + 1, n);
            out[n] = 0;
            return 0;
        }
    }
    return -1;
}

static void reply_json(int c, char *j)
{
    reply(c, j ? "200 OK" : "503 Service Unavailable", "application/json", j ? j : "null", j ? strlen(j) : 4);
    free(j);
}

// Proxy a Discord REST call; the UI gets {"status":N,"body":<Discord JSON>}.
// One REST call; a 429 is retried once after the wait Discord names, if short.
static http_response rest(const char *method, const char *path, const char *json)
{
    char token[256];
    chat_token(token, sizeof token);
    http_response res = http_request(method, path, json, token);
    const double wait = ratelimit_retry_after(&res, 5.0);
    if (wait > 0) {
        LOG("rate limited on %s %.*s, retrying in %.2f s", method, (int)strcspn(path, "?#"), path, wait);
        free(res.body);
        usleep((useconds_t)(wait * 1e6) + 50000);
        res = http_request(method, path, json, token);
    }
    return res;
}

static void reply_rest(int c, http_response res)
{
    // Discord's reply goes in as JSON only when it is JSON: a proxy's HTML error page would
    // make the whole reply unreadable, and the app would lose the status with it.
    cJSON *parsed = res.body ? cJSON_Parse(res.body) : NULL;
    const char *body = parsed ? res.body : "null";
    cJSON_Delete(parsed);
    size_t cap = strlen(body) + 48;
    char *out = malloc(cap);
    if (out)
        snprintf(out, cap, "{\"status\":%d,\"body\":%s}", res.status, body);
    free(res.body);
    reply_json(c, out);
}

static void api_messages(int c, const char *query)
{
    char channel[32], guild[32], before[32], path[128];
    if (query_get(query, "channel", channel, sizeof channel) != 0 || !is_id(channel)) {
        reply(c, "400 Bad Request", "text/plain", "channel", 7);
        return;
    }
    if (query_get(query, "guild", guild, sizeof guild) == 0 && is_id(guild))
        gateway_subscribe(guild);
    overlay_note_channel(channel); // the in-game overlay's Chat tab follows the app
    if (query_get(query, "before", before, sizeof before) == 0 && is_id(before))
        snprintf(path, sizeof path, "/channels/%s/messages?limit=50&before=%s", channel, before);
    else
        snprintf(path, sizeof path, "/channels/%s/messages?limit=50", channel);
    reply_rest(c, rest("GET", path, NULL));
}

// %XX and + decoding for query values.
static void url_decode(char *s)
{
    char *out = s;
    for (; *s; s++) {
        if (*s == '%' && s[1] && s[2]) {
            char hex[3] = {s[1], s[2], 0};
            *out++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *out++ = *s == '+' ? ' ' : *s;
        }
    }
    *out = 0;
}

// Recent mentions of the account (Discord's inbox endpoint).
static void api_mentions(int c)
{
    reply_rest(c, rest("GET", "/users/@me/mentions?limit=25&roles=true&everyone=true", NULL));
}

// Avatars, icons and attachments for the app, which speaks no TLS. Only
// Discord's CDN hosts: the console must not become a general web proxy. The path to fetch
// from host (written there), or NULL when the URL is not one of them.
static const char *image_target(const char *url, char host[128])
{
    // Decoded CR, LF or space would end the CDN request line early and add headers.
    const char *rest = strncmp(url, "https://", 8) == 0 && !strpbrk(url, "\r\n ") ? url + 8 : NULL;
    size_t hlen = rest ? strcspn(rest, "/") : 0;
    if (!rest || hlen == 0 || hlen >= 128)
        return NULL;
    memcpy(host, rest, hlen);
    host[hlen] = 0;
    int allowed = strcmp(host, "cdn.discordapp.com") == 0 || strcmp(host, "media.discordapp.net") == 0 ||
                  (strncmp(host, "images-ext-", 11) == 0 && hlen > 26 &&
                   strcmp(host + hlen - 15, ".discordapp.net") == 0) ||
                  // Colour emoji pictures (Twemoji, as Discord draws them), that project only.
                  (strcmp(host, "cdn.jsdelivr.net") == 0 &&
                   strncmp(rest + hlen, "/gh/jdecked/twemoji@", 20) == 0 && !strstr(rest + hlen, ".."));
    return allowed ? rest + hlen : NULL;
}

// The picture's URL, percent-encoded as the app sends it: as long as the request target the
// server reads (2048). Embed pictures through images-ext carry the original URL in their path
// (an Instagram one runs past 1 KB encoded), so 1024 refused them with 400.
#define IMAGE_URL_MAX 2048

static void api_image(int c, const char *query)
{
    char url[IMAGE_URL_MAX];
    if (query_get(query, "url", url, sizeof url) != 0) {
        reply(c, "400 Bad Request", "text/plain", "url", 3);
        return;
    }
    url_decode(url);
    char host[128];
    const char *path = image_target(url, host);
    if (!path) {
        reply(c, "403 Forbidden", "text/plain", "host", 4);
        return;
    }
    http_response res = http_get(host, path);
    if (res.status != 200 || !res.body)
        reply(c, "502 Bad Gateway", "text/plain", "fetch", 5);
    else
        reply(c, "200 OK", "application/octet-stream", res.body, res.body_len);
    free(res.body);
}

// ---- voice messages (voice_note.h) ----
// The app records on the console and sends the PCM here in pieces (a request is at most 16 KB:
// handle()'s buffer), then asks for it to be sent: encoded to Ogg Opus, uploaded the way
// Discord's clients do (POST attachments -> PUT the file -> POST the message with flag 8192).
// One recording at a time; a new piece 0 starts over.
static pthread_mutex_t note_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t *note_pcm;
static size_t note_n, note_cap;
static char note_channel[32];

// The body's length from Content-Length (the body may hold zero bytes, so no strlen).
static size_t body_length(const char *req, const char *body)
{
    const char *cl = strstr(req, "Content-Length:");
    return cl && cl < body ? strtoul(cl + 15, NULL, 10) : 0;
}

static void api_voice_note_chunk(int c, const char *query, const char *req, const char *body)
{
    char channel[32], seq[16];
    const size_t len = body ? body_length(req, body) : 0;
    if (query_get(query, "channel", channel, sizeof channel) != 0 || !is_id(channel) ||
        query_get(query, "seq", seq, sizeof seq) != 0 || len % 2) {
        reply(c, "400 Bad Request", "text/plain", "chunk", 5);
        return;
    }
    pthread_mutex_lock(&note_lock);
    if (strtol(seq, NULL, 10) == 0 || strcmp(channel, note_channel) != 0) { // a new recording
        note_n = 0;
        snprintf(note_channel, sizeof note_channel, "%s", channel);
    }
    const size_t add = len / 2, max = (size_t)VN_MAX_SECONDS * VN_RATE;
    int ok = note_n + add <= max;
    if (ok && note_n + add > note_cap) {
        size_t cap = note_cap ? note_cap : VN_RATE * 8;
        while (cap < note_n + add)
            cap *= 2;
        int16_t *p = realloc(note_pcm, cap * sizeof *p);
        ok = p != NULL;
        if (p) {
            note_pcm = p;
            note_cap = cap;
        }
    }
    if (ok) {
        memcpy(note_pcm + note_n, body, add * 2); // S16LE, as the console's mic gives it
        note_n += add;
    }
    pthread_mutex_unlock(&note_lock);
    if (ok)
        reply(c, "200 OK", "application/json", "{\"ok\":true}", 11);
    else
        reply(c, "413 Payload Too Large", "text/plain", "too long", 8);
}

// {"channel", "nonce"?}: sends what was recorded for that channel. The answer is the final
// message POST's, as /api/send answers ({"status", "body"}), or a 4xx/5xx with a reason.
static void api_voice_note_send(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    const char *nonce = cJSON_GetStringValue(cJSON_GetObjectItem(in, "nonce"));
    char ch[24] = "", nc[24] = "";
    if (channel && is_id(channel))
        snprintf(ch, sizeof ch, "%s", channel);
    if (nonce && is_id(nonce))
        snprintf(nc, sizeof nc, "%s", nonce);
    cJSON_Delete(in);
    vn_file f;
    pthread_mutex_lock(&note_lock);
    const int have = ch[0] && strcmp(ch, note_channel) == 0 && note_n > 0;
    const int enc = have ? vn_encode(note_pcm, note_n, &f) : -1;
    note_n = 0;
    note_channel[0] = 0;
    pthread_mutex_unlock(&note_lock);
    if (!have || enc != 0) {
        reply(c, "400 Bad Request", "text/plain", have ? "encode" : "nothing recorded", have ? 6 : 16);
        return;
    }
    LOG("voice note: %.1f s, %zu bytes for channel %s", f.duration_s, f.ogg_len, ch);
    // 1. Where to put the file.
    char path[96], json[512];
    snprintf(path, sizeof path, "/channels/%s/attachments", ch);
    snprintf(json, sizeof json,
             "{\"files\":[{\"filename\":\"voice-message.ogg\",\"file_size\":%zu,\"id\":\"0\",\"is_clip\":false}]}",
             f.ogg_len);
    http_response r = rest("POST", path, json);
    cJSON *a = r.status == 200 ? cJSON_Parse(r.body) : NULL;
    cJSON *slot = cJSON_GetArrayItem(cJSON_GetObjectItem(a, "attachments"), 0);
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(slot, "upload_url"));
    const char *uploaded = cJSON_GetStringValue(cJSON_GetObjectItem(slot, "upload_filename"));
    char host[256], upath[3072];
    // Only Discord's own upload storage: the file goes nowhere else.
    const int host_ok = url && http_split_url(url, host, upath) == 0 &&
                        (strcmp(host, "discord-attachments-uploads-prd.storage.googleapis.com") == 0 ||
                         (strlen(host) > 23 && strcmp(host + strlen(host) - 23, ".storage.googleapis.com") == 0));
    if (!host_ok || !uploaded) {
        LOG("voice note: attachments answered %d", r.status);
        free(r.body);
        cJSON_Delete(a);
        vn_free(&f);
        reply(c, "502 Bad Gateway", "text/plain", "upload slot", 11);
        return;
    }
    free(r.body);
    // 2. The file itself.
    http_response put = http_put(host, upath, "audio/ogg", f.ogg, f.ogg_len);
    free(put.body);
    if (put.status < 200 || put.status > 299) {
        LOG("voice note: upload answered %d", put.status);
        cJSON_Delete(a);
        vn_free(&f);
        reply(c, "502 Bad Gateway", "text/plain", "upload", 6);
        return;
    }
    // 3. The message: no text, flag 8192 (IS_VOICE_MESSAGE), the attachment with its length and waveform.
    cJSON *m = cJSON_CreateObject(), *atts = cJSON_AddArrayToObject(m, "attachments"), *att = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "content", "");
    cJSON_AddNumberToObject(m, "flags", 8192);
    cJSON_AddStringToObject(m, "channel_id", ch);
    cJSON_AddNumberToObject(m, "type", 0);
    cJSON_AddArrayToObject(m, "sticker_ids");
    if (nc[0])
        cJSON_AddStringToObject(m, "nonce", nc);
    cJSON_AddStringToObject(att, "id", "0");
    cJSON_AddStringToObject(att, "filename", "voice-message.ogg");
    cJSON_AddStringToObject(att, "uploaded_filename", uploaded);
    cJSON_AddNumberToObject(att, "duration_secs", f.duration_s);
    cJSON_AddStringToObject(att, "waveform", f.waveform_b64);
    cJSON_AddItemToArray(atts, att);
    cJSON_Delete(a);
    vn_free(&f);
    char *out = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    snprintf(path, sizeof path, "/channels/%s/messages", ch);
    reply_rest(c, rest("POST", path, out));
    free(out);
}

// ?url=: a received voice message (Discord's CDN only), decoded to mono S16LE 48 kHz PCM for the
// app's player (the app has no Opus decoder of its own).
static void api_voice_note_pcm(int c, const char *query)
{
    char url[1024], host[128];
    if (query_get(query, "url", url, sizeof url) != 0) {
        reply(c, "400 Bad Request", "text/plain", "url", 3);
        return;
    }
    url_decode(url);
    const char *path = image_target(url, host);
    if (!path) {
        reply(c, "403 Forbidden", "text/plain", "host", 4);
        return;
    }
    http_response res = http_get(host, path);
    int16_t *pcm = NULL;
    size_t n = 0;
    if (res.status != 200 || !res.body || vn_decode((const uint8_t *)res.body, res.body_len, &pcm, &n) != 0)
        reply(c, "502 Bad Gateway", "text/plain", "decode", 6);
    else
        reply(c, "200 OK", "application/octet-stream", pcm, n * 2);
    free(pcm);
    free(res.body);
}

// ---- GET /api/video_frame (src/video_frame.h: the format, the sizes, the codes) ------------
// The newest decoded picture of one user, downscaled for the app's viewer. The app asks only
// for the user it shows, one request at a time; the pace table is the core's backstop of the
// 15 fps cap (a second request within VFRAME_MIN_INTERVAL_MS gets 204).
#define VFRAME_PACE_USERS (VLIVE_BUDGET + 12) // more than are ever asked for at once (a rotation brings new ones)
static struct {
    char user[24];
    int64_t last_ms;
} vframe_pace[VFRAME_PACE_USERS];
static pthread_mutex_t vframe_pace_mu = PTHREAD_MUTEX_INITIALIZER;

static int64_t web_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// 1 when user may have a frame now (and records it as sent: the caller sends one), 0 paced.
static int vframe_pace_take(const char *user, int64_t now, int interval_ms)
{
    pthread_mutex_lock(&vframe_pace_mu);
    int slot = -1, oldest = 0;
    for (int i = 0; i < VFRAME_PACE_USERS; i++) {
        if (strcmp(vframe_pace[i].user, user) == 0)
            slot = i;
        if (vframe_pace[i].last_ms < vframe_pace[oldest].last_ms)
            oldest = i;
    }
    if (slot < 0) { // a new user takes the least recent entry
        slot = oldest;
        snprintf(vframe_pace[slot].user, sizeof vframe_pace[slot].user, "%s", user);
        vframe_pace[slot].last_ms = -1;
    }
    const int ok = vframe_pace_ok(vframe_pace[slot].last_ms, now, interval_ms);
    if (ok)
        vframe_pace[slot].last_ms = now;
    pthread_mutex_unlock(&vframe_pace_mu);
    return ok;
}

// The one stream open in the viewer (video_watch.h): what it is sent at, above the tiles' ladder.
static vwatch watch_now; // vframe_pace_mu
#ifndef VROLE_WATCH // video_policy.h without the viewer's own role: as any full view
#define VROLE_WATCH VROLE_FULL
#endif

static void api_video_frame(int c, const char *query)
{
    char user[24], after[24] = "0", mw[8] = "0", mh[8] = "0", choice[8] = "0";
    if (query_get(query, "user", user, sizeof user) != 0 || !is_id(user)) {
        reply(c, "400 Bad Request", "text/plain", "user", 4);
        return;
    }
    query_get(query, "after", after, sizeof after);
    query_get(query, "max_w", mw, sizeof mw);
    query_get(query, "max_h", mh, sizeof mh);
    query_get(query, "q", choice, sizeof choice); // the viewer's 720 / 1080; absent: Auto
    unsigned max_w = (unsigned)strtoul(mw, NULL, 10), max_h = (unsigned)strtoul(mh, NULL, 10);
    if (prefs_get("video_decode") <= 0) { // derived from video_mode (prefs.c): Off sends no frames
        reply(c, "409 Conflict", "text/plain", "decode off", 10);
        return;
    }
    // The app's view (video_policy.h): view=thumb|full, and its own shown/stale counters for this
    // user, which the quality ladder needs to see (it never climbs on frames nobody shows).
    char view[8] = "full", used[16] = "0", stale[16] = "0";
    query_get(query, "view", view, sizeof view);
    query_get(query, "consumed", used, sizeof used);
    query_get(query, "stale", stale, sizeof stale);
    const int viewer = strcmp(view, "thumb") != 0 && (max_w > VFRAME_TILE_MAX_W || max_h > VFRAME_TILE_MAX_H);
    const int role = strcmp(view, "thumb") == 0 ? VROLE_THUMB : viewer ? VROLE_WATCH : VROLE_FULL;
    vau_video_note_view(user, role, (unsigned)strtoul(used, NULL, 10), (unsigned)strtoul(stale, NULL, 10));
    // The tier sizes and paces what is sent: never more than the ladder reached.
    unsigned tier_w = VFRAME_TILE_MAX_W, tier_h = VFRAME_TILE_MAX_H, tier_iv = VFRAME_MIN_INTERVAL_MS;
    vau_video_quality q;
    const int laddered = vau_video_get_quality(user, &q);
    if (viewer) { // the watched stream: up to the source, at the 15 fps cap
        pthread_mutex_lock(&vframe_pace_mu);
        const int moved = vwatch_ask(&watch_now, user, atoi(choice), (unsigned)strtoul(used, NULL, 10),
                                     (unsigned)strtoul(stale, NULL, 10), laddered ? q.tier : -1, web_mono_ms());
        const int step = watch_now.step;
        const char *why = watch_now.reason;
        pthread_mutex_unlock(&vframe_pace_mu);
        tier_w = vwatch_steps[step].w, tier_h = vwatch_steps[step].h;
        if (moved)
            LOG("video watch: user %s %s to %ux%u because %s", user, moved > 0 ? "up" : "down", tier_w, tier_h, why);
    } else if (laddered)
        tier_w = q.max_w, tier_h = q.max_h, tier_iv = q.interval_ms;
    else if (role == VROLE_THUMB) // no decoder yet: a tile never asks for more than T0
        vq_transport(0, &tier_w, &tier_h, &tier_iv);
    if (tier_iv < VFRAME_MIN_INTERVAL_MS)
        tier_iv = VFRAME_MIN_INTERVAL_MS;
    const uint64_t after_seq = strtoull(after, NULL, 10);
    vau_video_frame_info info;
    memset(&info, 0, sizeof info);
    // The size first (NULL: -1 with info filled), then the copy; a resize in between asks again.
    int got = vau_video_latest_frame(user, after_seq, NULL, 0, &info);
    if (got == 0) {
        vau_video_counters k;
        const int decoding = vau_video_user_counters(user, &k) && k.decoding;
        if (decoding)
            reply(c, "204 No Content", "application/octet-stream", "", 0);
        else
            reply(c, "404 Not Found", "text/plain", "no stream", 9);
        return;
    }
    if (!vframe_pace_take(user, web_mono_ms(), (int)tier_iv)) {
        reply(c, "204 No Content", "application/octet-stream", "", 0);
        return;
    }
    uint8_t *nv12 = NULL;
    for (int tries = 0; tries < 2 && got == -1; tries++) {
        if (!info.size || info.size > vdec_nv12_size(VFRAME_MAX_W, VFRAME_MAX_H))
            break;
        uint8_t *grown = realloc(nv12, info.size);
        if (!grown)
            break;
        nv12 = grown;
        got = vau_video_latest_frame(user, after_seq, nv12, info.size, &info);
    }
    if (got != 1) {
        free(nv12);
        reply(c, "204 No Content", "application/octet-stream", "", 0);
        return;
    }
    if (!max_w || max_w > tier_w)
        max_w = tier_w;
    if (!max_h || max_h > tier_h)
        max_h = tier_h;
    const size_t cap = vframe_reply_bound(info.width, info.height, max_w, max_h);
    uint8_t *out = cap ? malloc(cap) : NULL;
    const size_t n = out ? vframe_build_reply(nv12, info.width, info.height, info.keyframe, info.seq, info.at_ms,
                                              max_w, max_h, out, cap)
                         : 0;
    free(nv12);
    if (n) {
        reply(c, "200 OK", "application/octet-stream", out, n);
        if (viewer) {
            pthread_mutex_lock(&vframe_pace_mu);
            vwatch_sent(&watch_now, user, web_mono_ms());
            pthread_mutex_unlock(&vframe_pace_mu);
        }
    } else
        reply(c, "500 Internal Server Error", "text/plain", "frame", 5);
    free(out);
}

// ---- GET /api/video_au (src/video_au.h: the records, the codes) ----------------------------
// The decrypted units of one user for the app's hardware decoder (prefs video_hwdec). A long poll:
// up to wait ms for the first record newer than after. Local only (the generic check above).
static void api_video_au(int c, const char *query)
{
    char user[24], after[24] = "0", wait[8] = "0", need_key[4] = "0";
    if (query_get(query, "user", user, sizeof user) != 0 || !is_id(user)) {
        reply(c, "400 Bad Request", "text/plain", "user", 4);
        return;
    }
    if (prefs_get("video_hwdec") <= 0) {
        reply(c, "409 Conflict", "text/plain", "hwdec off", 9);
        return;
    }
    query_get(query, "after", after, sizeof after);
    query_get(query, "wait", wait, sizeof wait);
    query_get(query, "need_key", need_key, sizeof need_key);
    const size_t cap = VFWD_HEADER + VFWD_MAX_AU; // the largest unit always fits; usually many do
    uint8_t *buf = malloc(cap);
    if (!buf) {
        reply(c, "500 Internal Server Error", "text/plain", "memory", 6);
        return;
    }
    unsigned records = 0;
    const size_t n = vau_video_au_read(user, strtoull(after, NULL, 10), atoi(wait), atoi(need_key) > 0, buf, cap,
                                       &records);
    if (n)
        reply(c, "200 OK", "application/octet-stream", buf, n);
    else
        reply(c, "204 No Content", "application/octet-stream", "", 0);
    free(buf);
}

// Marks a channel read up to a message.
static void api_ack(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    const char *message = cJSON_GetStringValue(cJSON_GetObjectItem(in, "message"));
    if (!channel || !is_id(channel) || !message || !is_id(message)) {
        cJSON_Delete(in);
        reply(c, "400 Bad Request", "text/plain", "ack", 3);
        return;
    }
    char path[96];
    snprintf(path, sizeof path, "/channels/%s/messages/%s/ack", channel, message);
    cJSON_Delete(in);
    reply_rest(c, rest("POST", path, "{\"token\":null}"));
}

static void api_send(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(in, "content"));
    const char *nonce = cJSON_GetStringValue(cJSON_GetObjectItem(in, "nonce"));
    const char *sticker = cJSON_GetStringValue(cJSON_GetObjectItem(in, "sticker")); // sent on its own
    if (!content)
        content = "";
    // Byte cap only; Discord enforces its 2000 character limit itself.
    if (!channel || !is_id(channel) || (!*content && !(sticker && is_id(sticker))) || strlen(content) > 8000) {
        cJSON_Delete(in);
        reply(c, "400 Bad Request", "text/plain", "message", 7);
        return;
    }
    const char *reply_to = cJSON_GetStringValue(cJSON_GetObjectItem(in, "reply_to"));
    char *json = chat_message_json(channel, content, nonce && is_id(nonce) ? nonce : NULL,
                                   sticker && is_id(sticker) ? sticker : NULL,
                                   reply_to && is_id(reply_to) ? reply_to : NULL),
         path[64];
    snprintf(path, sizeof path, "/channels/%s/messages", channel);
    cJSON_Delete(in);
    reply_rest(c, rest("POST", path, json));
    free(json);
}

// Discord's own sticker packs (Wumpus and friends), trimmed to what the picker shows:
// {"packs": [{"id", "name", "stickers": [{"id", "name", "format_type"}]}]}. Fetched once.
static void api_sticker_packs(int c)
{
    static char *cached;
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&once);
    if (!cached) {
        char token[256];
        chat_token(token, sizeof token);
        http_response r = http_request("GET", "/sticker-packs", NULL, token);
        cJSON *in = r.status == 200 ? cJSON_Parse(r.body) : NULL, *p, *s;
        free(r.body);
        cJSON *out = cJSON_CreateObject(), *packs = cJSON_AddArrayToObject(out, "packs");
        cJSON_ArrayForEach(p, cJSON_GetObjectItem(in, "sticker_packs"))
        {
            cJSON *op = cJSON_CreateObject(), *list = NULL;
            cJSON_AddStringToObject(op, "id", cJSON_GetStringValue(cJSON_GetObjectItem(p, "id")) ?: "");
            cJSON_AddStringToObject(op, "name", cJSON_GetStringValue(cJSON_GetObjectItem(p, "name")) ?: "");
            list = cJSON_AddArrayToObject(op, "stickers");
            cJSON_ArrayForEach(s, cJSON_GetObjectItem(p, "stickers"))
            {
                cJSON *os = cJSON_CreateObject();
                cJSON_AddStringToObject(os, "id", cJSON_GetStringValue(cJSON_GetObjectItem(s, "id")) ?: "");
                cJSON_AddStringToObject(os, "name", cJSON_GetStringValue(cJSON_GetObjectItem(s, "name")) ?: "");
                cJSON_AddNumberToObject(os, "format_type", (double)json_int(s, "format_type", 1));
                cJSON_AddItemToArray(list, os);
            }
            cJSON_AddItemToArray(packs, op);
        }
        if (in) // a failed fetch is tried again next time
            cached = cJSON_PrintUnformatted(out);
        cJSON_Delete(in);
        cJSON_Delete(out);
    }
    const char *body = cached ? cached : "{\"packs\":[]}";
    reply(c, "200 OK", "application/json", body, strlen(body));
    pthread_mutex_unlock(&once);
}

// Adds the account's reaction: {channel, message, emoji} (a Unicode emoji).
static void api_react(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    const char *message = cJSON_GetStringValue(cJSON_GetObjectItem(in, "message"));
    const char *emoji = cJSON_GetStringValue(cJSON_GetObjectItem(in, "emoji")); // Unicode, or a server's name:id
    const int remove = cJSON_IsTrue(cJSON_GetObjectItem(in, "remove"));
    if (!channel || !is_id(channel) || !message || !is_id(message) || !emoji || !*emoji || strlen(emoji) > 80) {
        cJSON_Delete(in);
        reply(c, "400 Bad Request", "text/plain", "react", 5);
        return;
    }
    char path[512];
    int n = snprintf(path, sizeof path, "/channels/%s/messages/%s/reactions/", channel, message);
    for (const unsigned char *e = (const unsigned char *)emoji; *e && n < (int)sizeof path - 16; e++)
        n += snprintf(path + n, sizeof path - n, "%%%02X", *e);
    snprintf(path + n, sizeof path - n, "/@me?location=Message");
    cJSON_Delete(in);
    reply_rest(c, rest(remove ? "DELETE" : "PUT", path, NULL));
}

// Edits or deletes one of the account's messages: {channel, message[, content]}.
static void api_change(int c, const char *body, int remove)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    const char *message = cJSON_GetStringValue(cJSON_GetObjectItem(in, "message"));
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(in, "content"));
    if (!channel || !is_id(channel) || !message || !is_id(message) ||
        (!remove && (!content || !*content || strlen(content) > 8000))) {
        cJSON_Delete(in);
        reply(c, "400 Bad Request", "text/plain", "message", 7);
        return;
    }
    char path[96];
    snprintf(path, sizeof path, "/channels/%s/messages/%s", channel, message);
    char *json = NULL;
    if (!remove) {
        cJSON *out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "content", content);
        json = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
    }
    cJSON_Delete(in);
    reply_rest(c, rest(remove ? "DELETE" : "PATCH", path, json));
    free(json);
}

// Opens (or finds) the DM with a user: {user}; Discord answers with the channel.
static void api_dm(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *user = cJSON_GetStringValue(cJSON_GetObjectItem(in, "user"));
    if (!user || !is_id(user)) {
        cJSON_Delete(in);
        reply(c, "400 Bad Request", "text/plain", "user", 4);
        return;
    }
    char json[96];
    snprintf(json, sizeof json, "{\"recipients\":[\"%s\"]}", user);
    cJSON_Delete(in);
    reply_rest(c, rest("POST", "/users/@me/channels", json));
}

// Voice (docs/voice-api.md). Each refusal is kept for GET /api/voice ("refused") and
// the next accepted command clears it.
static void reply_ok(int c)
{
    voice_refuse("");
    reply(c, "202 Accepted", "application/json", "{\"ok\":true}", 11);
}

// 400/409 with a short reason the app can show.
static void refuse(int c, const char *status, const char *why)
{
    voice_refuse(why);
    reply(c, status, "text/plain", why, strlen(why));
}

// The routes need a signed-in account: 409 until READY.
static int signed_in(int c)
{
    char me[32];
    if (chat_me_id(me, sizeof me))
        return 1;
    refuse(c, "409 Conflict", "Sign in first.");
    return 0;
}

// The body's "channel" (a snowflake), or NULL after a 400.
static const char *body_channel(int c, cJSON *in)
{
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    if (channel && is_id(channel))
        return channel;
    refuse(c, "400 Bad Request", "That channel id is not valid.");
    return NULL;
}

// Join a server voice channel: {channel, guild}. The gateway thread sends op 4.
static void api_voice_join(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *guild = cJSON_GetStringValue(cJSON_GetObjectItem(in, "guild"));
    const char *channel = body_channel(c, in);
    if (channel && (!guild || !is_id(guild))) {
        refuse(c, "400 Bad Request", "That server id is not valid.");
        channel = NULL;
    }
    if (channel) {
        voice_join(guild, channel);
        reply_ok(c);
    }
    cJSON_Delete(in);
}

// Join a DM call: {channel}. With no call running, rings the other side first (answer is the
// same: the ring is already on, so no new ring is sent).
// Rings the others once we are in the call (arg: the channel, freed here). Discord rings
// only for a call its caller is in: rung before the join, nobody saw it (the official
// client joins, then rings).
static void *ring_when_joined(void *arg)
{
    char *channel = arg, g[32], ch[32], me[32], sess[64];
    for (int i = 0; i < 150 && voice_wanted(); i++) { // 15 s, while the call is still wanted
        if (voice_current(g, ch, me, sess) && strcmp(ch, channel) == 0) {
            char path[96];
            snprintf(path, sizeof path, "/channels/%s/call/ring", channel);
            http_response res = rest("POST", path, "{\"recipients\":null}");
            LOG("voice: ringing the call in %s: Discord answered %d", channel, res.status);
            free(res.body);
            break;
        }
        usleep(100000);
    }
    free(channel);
    return NULL;
}

static void api_voice_call(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = body_channel(c, in);
    if (channel) {
        const int ring = !chat_call_active(channel); // a call already there (they rang us): join it
        voice_join(NULL, channel);
        pthread_t t;
        char *arg = ring ? strdup(channel) : NULL;
        if (arg && pthread_create(&t, NULL, ring_when_joined, arg) == 0)
            pthread_detach(t);
        else
            free(arg);
        reply_ok(c);
    }
    cJSON_Delete(in);
}

// Stop ringing us on a DM call: {channel}. We do not join it.
static void api_voice_decline(int c, const char *body)
{
    char me[32], path[96], json[96];
    if (!chat_me_id(me, sizeof me))
        return;
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *channel = body_channel(c, in);
    cJSON_Delete(in);
    if (!channel)
        return;
    snprintf(path, sizeof path, "/channels/%s/call/stop-ringing", channel);
    snprintf(json, sizeof json, "{\"recipients\":[\"%s\"]}", me);
    http_response res = rest("POST", path, json);
    free(res.body);
    if (res.status >= 200 && res.status <= 299)
        reply_ok(c);
    else
        refuse(c, "409 Conflict", "Discord would not stop the ring.");
}

// Leave whatever we are in: no body.
static void api_voice_leave(int c)
{
    voice_leave();
    reply_ok(c);
}

// Self mute and deafen: {mute, deaf}, each optional. 409 when not in a call.
static void api_voice_set(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    cJSON *m = cJSON_GetObjectItem(in, "mute"), *d = cJSON_GetObjectItem(in, "deaf");
    if ((m && !cJSON_IsBool(m)) || (d && !cJSON_IsBool(d))) {
        cJSON_Delete(in);
        refuse(c, "400 Bad Request", "mute and deaf must be true or false.");
        return;
    }
    int r = voice_set_flags(m ? cJSON_IsTrue(m) : -1, d ? cJSON_IsTrue(d) : -1);
    cJSON_Delete(in);
    if (r == 0)
        reply_ok(c);
    else
        refuse(c, "409 Conflict", "Not in a call.");
}

// One participant, for this console only (user_audio.h): {user, volume?: 0..200, muted?: bool}.
// Discord is not told; the engine mixes that user's decoded stream at the new gain from the
// next 20 ms frame. Works in or out of a call (the setting is kept for the next one).
static void api_voice_user(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *user = cJSON_GetStringValue(cJSON_GetObjectItem(in, "user"));
    cJSON *v = cJSON_GetObjectItem(in, "volume"), *m = cJSON_GetObjectItem(in, "muted");
    const int ok_user = user && is_id(user);
    const int ok_volume = !v || (cJSON_IsNumber(v) && v->valuedouble == v->valueint && v->valueint >= 0 &&
                                 v->valueint <= UA_VOLUME_MAX);
    const int ok_muted = !m || cJSON_IsBool(m);
    if (!ok_user || !ok_volume || !ok_muted || (!v && !m))
        refuse(c, "400 Bad Request", "Expected user, and volume 0-200 or muted true/false.");
    else if (ua_set(user, v ? v->valueint : -1, m ? cJSON_IsTrue(m) : -1) != 0)
        refuse(c, "409 Conflict", "Too many people with their own volume.");
    else
        reply_ok(c);
    cJSON_Delete(in);
}

// Sends a friend request: {user} (an id, as in a call) or {username} (as typed). Discord answers
// 204; RELATIONSHIP_ADD (type 4, outgoing) then lands in the tree's requests_out. Discord may
// demand a captcha for this route from a fresh session: its 400 reaches the app as is.
static void api_friend(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *user = cJSON_GetStringValue(cJSON_GetObjectItem(in, "user"));
    const char *username = cJSON_GetStringValue(cJSON_GetObjectItem(in, "username"));
    char me[32];
    if (user && is_id(user) && cJSON_IsTrue(cJSON_GetObjectItem(in, "remove"))) {
        // {"user", "remove": true}: ignore a request to us, cancel ours (or unfriend). Discord answers
        // 204; RELATIONSHIP_REMOVE then takes the id out of the tree's lists.
        char path[96];
        snprintf(path, sizeof path, "/users/@me/relationships/%s", user);
        reply_rest(c, rest("DELETE", path, NULL));
    } else if (user && is_id(user)) {
        if (chat_me_id(me, sizeof me) && strcmp(me, user) == 0) {
            refuse(c, "400 Bad Request", "That is you.");
        } else {
            char path[96];
            snprintf(path, sizeof path, "/users/@me/relationships/%s", user);
            reply_rest(c, rest("PUT", path, "{}"));
        }
    } else if (username && *username && strlen(username) <= 32 && !strpbrk(username, "\"\\/")) {
        cJSON *out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "username", username);
        cJSON_AddNullToObject(out, "discriminator");
        char *json = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        reply_rest(c, rest("POST", "/users/@me/relationships", json));
        free(json);
    } else {
        refuse(c, "400 Bad Request", "Expected user (an id) or username.");
    }
    cJSON_Delete(in);
}

// Moderator actions (app/src/discord/mod_actions.hpp): {"guild", "user", "action": "mute" | "deafen" |
// "move" | "kick", "on": bool (mute, deafen), "channel": id (move)}. The app offers them only from the
// guild's own permission bits (the tree's "_base"); Discord still checks rights and role order, and
// its answer (403 Missing Permissions, 400 not in voice) reaches the app as is.
static void api_mod(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *guild = cJSON_GetStringValue(cJSON_GetObjectItem(in, "guild"));
    const char *user = cJSON_GetStringValue(cJSON_GetObjectItem(in, "user"));
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(in, "action"));
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(in, "channel"));
    const cJSON *on = cJSON_GetObjectItem(in, "on");
    char path[128], json[64];
    if (!guild || !is_id(guild) || !user || !is_id(user) || !action) {
        refuse(c, "400 Bad Request", "Expected guild, user (ids) and action.");
    } else {
        snprintf(path, sizeof path, "/guilds/%s/members/%s", guild, user);
        if (strcmp(action, "kick") == 0) {
            reply_rest(c, rest("DELETE", path, NULL));
        } else if ((strcmp(action, "mute") == 0 || strcmp(action, "deafen") == 0) && cJSON_IsBool(on)) {
            snprintf(json, sizeof json, "{\"%s\":%s}", action[0] == 'm' ? "mute" : "deaf",
                     cJSON_IsTrue(on) ? "true" : "false");
            reply_rest(c, rest("PATCH", path, json));
        } else if (strcmp(action, "move") == 0 && channel && is_id(channel)) {
            snprintf(json, sizeof json, "{\"channel_id\":\"%s\"}", channel);
            reply_rest(c, rest("PATCH", path, json));
        } else {
            refuse(c, "400 Bad Request", "Expected mute or deafen with on, move with channel, or kick.");
        }
    }
    cJSON_Delete(in);
}

// The account's own profile, for the app's Settings > Account (app/src/discord/profile_settings.hpp),
// one key a call: {"global_name": text, "" clears} -> PATCH /users/@me; {"status": online | idle | dnd
// | invisible} and {"custom_status": text, "" clears} -> PATCH /users/@me/settings (the JSON
// settings route; the gateway's own presence keeps status "unknown", so this one rules).
static void api_profile(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const cJSON *name = cJSON_GetObjectItem(in, "global_name");
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(in, "status"));
    const cJSON *custom = cJSON_GetObjectItem(in, "custom_status");
    cJSON *out = cJSON_CreateObject();
    const char *path = NULL;
    if (cJSON_IsString(name) && strlen(name->valuestring) <= 128) {
        path = "/users/@me";
        if (*name->valuestring)
            cJSON_AddStringToObject(out, "global_name", name->valuestring);
        else
            cJSON_AddNullToObject(out, "global_name");
    } else if (status && (!strcmp(status, "online") || !strcmp(status, "idle") || !strcmp(status, "dnd") ||
                          !strcmp(status, "invisible"))) {
        path = "/users/@me/settings";
        cJSON_AddStringToObject(out, "status", status);
    } else if (cJSON_IsString(custom) && strlen(custom->valuestring) <= 512) {
        path = "/users/@me/settings";
        if (*custom->valuestring)
            cJSON_AddStringToObject(cJSON_AddObjectToObject(out, "custom_status"), "text", custom->valuestring);
        else
            cJSON_AddNullToObject(out, "custom_status");
    }
    if (!path) {
        refuse(c, "400 Bad Request", "Expected global_name, status or custom_status.");
    } else {
        char *json = cJSON_PrintUnformatted(out);
        reply_rest(c, rest("PATCH", path, json ? json : "{}"));
        free(json);
    }
    cJSON_Delete(out);
    cJSON_Delete(in);
}

// The account's own status and custom status as Discord has them, for the self-profile sheet:
// {"status": N, "body": {"status": "online"|"idle"|"dnd"|"invisible", "custom_status": "text"}}.
// Only these two of the settings leave the core.
static void api_profile_now(int c)
{
    http_response res = rest("GET", "/users/@me/settings", NULL);
    cJSON *in = res.body ? cJSON_Parse(res.body) : NULL, *body = cJSON_CreateObject();
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(in, "status"));
    const char *custom = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(in, "custom_status"), "text"));
    cJSON_AddStringToObject(body, "status", status ? status : "");
    cJSON_AddStringToObject(body, "custom_status", custom ? custom : "");
    free(res.body);
    res.body = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    cJSON_Delete(in);
    reply_rest(c, res);
}

// Where the call's audio is while the app is on screen: {"tv": true} the app (TV and the
// console's own mic), false the USB controller. With the app covered it is always the
// controller, when one is plugged in (controller_voice.h).
static void api_voice_output(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    cJSON *tv = cJSON_GetObjectItem(in, "tv");
    int ok = cJSON_IsBool(tv);
    if (ok)
        cv_set_tv(cJSON_IsTrue(tv));
    cJSON_Delete(in);
    if (ok)
        reply_ok(c);
    else
        refuse(c, "400 Bad Request", "tv must be true or false.");
}

// Go Live on or off: {"on": true|false} (broadcast.h). Remote Play also needs USB + pairing.
static void api_voice_broadcast(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    cJSON *on = cJSON_GetObjectItem(in, "on");
    int ok = cJSON_IsBool(on), start = cJSON_IsTrue(on);
    cJSON_Delete(in);
    const char *why = "";
    if (!ok)
        refuse(c, "400 Bad Request", "on must be true or false.");
    else if (stream_golive(start, &why) != 0)
        refuse(c, "409 Conflict", why);
    else
        reply_ok(c);
}

// Remote Play pairing for Go Live, per console user (rp_pair.h). Users are hex ids.
//   pair   {"user": "15c5b66e"?, "pin": "12345678"?}  no pin: the core gets one itself
//   unpair {"user": ...}    use {"user": ...} (the user Go Live runs as)
static int32_t body_user(cJSON *in)
{
    const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(in, "user"));
    return u && *u ? (int32_t)strtoul(u, NULL, 16) : -1;
}

static void api_remoteplay(int c, const char *path, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    int32_t user = body_user(in);
    int r;
    if (strcmp(path, "/api/remoteplay/pair") == 0)
        r = rp_pair(user, cJSON_GetStringValue(cJSON_GetObjectItem(in, "pin")));
    else if (user < 0)
        r = -1;
    else if (strcmp(path, "/api/remoteplay/unpair") == 0)
        r = rp_unpair(user);
    else
        r = rp_use(user);
    cJSON_Delete(in);
    if (r == 0)
        reply_ok(c);
    else
        refuse(c, "400 Bad Request", strcmp(path, "/api/remoteplay/pair") == 0 ? rp_pair_error() : "No such pairing.");
}

// The Bluetooth headset (headset.h): power {"on": true}, scan, connect and forget
// {"addr": "AA:BB:CC:DD:EE:FF"}, disconnect. The radio thread acts on them in order.
static void api_bt(int c, const char *path, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    const char *addr = cJSON_GetStringValue(cJSON_GetObjectItem(in, "addr"));
    int r = -1;
    if (strcmp(path, "/api/bt/power") == 0)
        r = hs_power(cJSON_IsTrue(cJSON_GetObjectItem(in, "on")));
    else if (strcmp(path, "/api/bt/scan") == 0)
        r = hs_scan();
    else if (strcmp(path, "/api/bt/connect") == 0)
        r = hs_connect(addr);
    else if (strcmp(path, "/api/bt/disconnect") == 0)
        r = hs_disconnect();
    else if (strcmp(path, "/api/bt/forget") == 0)
        r = hs_forget(addr);
    cJSON_Delete(in);
    if (r == 0)
        reply_ok(c);
    else
        refuse(c, "400 Bad Request", "Bluetooth is not available.");
}

// The console-side settings (prefs.h): {"golive_quality": 2, ...}, any of them.
static void api_prefs(int c, const char *body)
{
    cJSON *in = cJSON_Parse(body ? body : "");
    int ok = cJSON_IsObject(in) && in->child;
    for (cJSON *k = in ? in->child : NULL; ok && k; k = k->next)
        ok = cJSON_IsNumber(k) && k->valuedouble == k->valueint && prefs_set(k->string, k->valueint) == 0;
    cJSON_Delete(in);
    if (ok)
        reply_ok(c);
    else
        refuse(c, "400 Bad Request", "Unknown setting or value out of range.");
}

// GET /api/voice: the call, plus the controller audio, the pick and the broadcast.
static char *voice_json(void)
{
    char *s = voice_state_json();
    cJSON *o = cJSON_Parse(s ? s : "");
    free(s);
    if (!o)
        return NULL;
    vau_route_status speaker, microphone;
    vau_routes(&speaker, &microphone);
    const char *owner = speaker.effective;
    cJSON_AddStringToObject(o, "effective_owner", owner);
    const vau_route_status *routes[] = {&speaker, &microphone};
    const char *names[] = {"speaker", "microphone"};
    for (int i = 0; i < 2; ++i) {
        cJSON *route = cJSON_AddObjectToObject(o, names[i]);
        cJSON_AddNumberToObject(route, "choice", routes[i]->choice);
        cJSON_AddStringToObject(route, "effective", routes[i]->effective);
        cJSON_AddBoolToObject(route, "fallback", routes[i]->fallback);
    }
    cJSON_AddStringToObject(o, "controller", cv_state());
    cJSON_AddBoolToObject(o, "controller_available", cv_available());
    // Per-participant playback kept on this console: {"<user id>": {"volume": 0..200, "muted": bool}},
    // only the people moved off the defaults (100 %, not muted).
    {
        static ua_entry list[UA_MAX_USERS]; // too large for a request thread's stack frame; filled under ua's lock
        static pthread_mutex_t list_mu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&list_mu);
        const int n = ua_list(list, UA_MAX_USERS);
        cJSON *ua = cJSON_AddObjectToObject(o, "user_audio");
        for (int i = 0; i < n; i++) {
            cJSON *e = cJSON_AddObjectToObject(ua, list[i].user);
            cJSON_AddNumberToObject(e, "volume", list[i].volume);
            cJSON_AddBoolToObject(e, "muted", list[i].muted);
        }
        pthread_mutex_unlock(&list_mu);
    }
    // Legacy output remains a projection of the effective speaker route.
    cJSON_AddStringToObject(o, "output", !strcmp(owner, "remote_play") || !strcmp(owner, "controller")
                                           ? "controller" : !strcmp(owner, "usb_headset") ? "usb_headset"
                                           : !strcmp(owner, "bluetooth") ? "bluetooth" : "tv");
    // One state for the app: the picture (broadcast.c) and Discord's side (stream.c).
    const char *b = bc_state(), *st = stream_state();
    int failed = strcmp(st, "error") == 0 || strcmp(b, "error") == 0;
    cJSON *bc = cJSON_AddObjectToObject(o, "broadcast");
    cJSON_AddStringToObject(bc, "state", failed ? "error"
                                         : strcmp(b, "live") == 0 && strcmp(st, "live") == 0 ? "live"
                                         : strcmp(b, "off") == 0 && strcmp(st, "off") == 0   ? "off"
                                                                                           : "starting");
    cJSON_AddStringToObject(bc, "error", strcmp(st, "error") == 0 ? stream_error() : bc_error());
    cJSON_AddNumberToObject(bc, "viewers", stream_viewers());
    // Pairings: every console user, the one Go Live runs as, and the last pairing's state.
    rp_user users[RP_MAX_USERS];
    int n = rp_users(users, RP_MAX_USERS);
    int32_t used = rp_used(), fg = rp_foreground();
    char id[12];
    cJSON *list = cJSON_AddArrayToObject(bc, "users");
    for (int i = 0; i < n; i++) {
        cJSON *u = cJSON_CreateObject();
        snprintf(id, sizeof id, "%08x", (unsigned)users[i].id);
        cJSON_AddStringToObject(u, "id", id);
        cJSON_AddStringToObject(u, "name", users[i].name);
        cJSON_AddBoolToObject(u, "account", users[i].has_account);
        cJSON_AddBoolToObject(u, "paired", users[i].paired);
        cJSON_AddBoolToObject(u, "on_screen", users[i].id == fg);
        cJSON_AddStringToObject(u, "console", users[i].console);
        cJSON_AddNumberToObject(u, "since", (double)users[i].since);
        cJSON_AddItemToArray(list, u);
        if (users[i].id == used) {
            cJSON_AddStringToObject(bc, "pair_console", users[i].console);
            cJSON_AddStringToObject(bc, "pair_user", users[i].name);
            cJSON_AddNumberToObject(bc, "pair_since", (double)users[i].since);
        }
    }
    snprintf(id, sizeof id, "%08x", (unsigned)used);
    cJSON_AddStringToObject(bc, "use", used >= 0 ? id : "");
    // The wireless capture needs no pairing: the app asks for one only when Remote Play would run.
    cJSON_AddBoolToObject(bc, "paired", used >= 0 || !bc_needs_pairing());
    cJSON_AddStringToObject(bc, "backend", bc_needs_pairing() ? "remote_play" : "wireless");
    cJSON_AddStringToObject(bc, "pair_state", rp_pair_state());
    cJSON_AddStringToObject(bc, "pair_error", rp_pair_error());
    cJSON_AddStringToObject(bc, "controller", bc_controller());
    cJSON_AddItemToObject(o, "prefs", prefs_json());
    cJSON_AddItemToObject(o, "bt", hs_state_json());
    cJSON_AddBoolToObject(o, "usb_scanning", usb_headset_scanning());
    cJSON *usb = cJSON_AddArrayToObject(o, "usb_devices");
    size_t capacity = usb_headset_devices(NULL, 0);
    usb_headset_device *devices = capacity ? calloc(capacity, sizeof *devices) : NULL;
    if (devices) {
        size_t count = usb_headset_devices(devices, capacity);
        for (size_t i = 0; i < count && i < capacity; i++) {
            cJSON *d = cJSON_CreateObject();
            cJSON_AddNumberToObject(d, "vid", devices[i].vid);
            cJSON_AddNumberToObject(d, "pid", devices[i].pid);
            cJSON_AddStringToObject(d, "name", devices[i].name);
            cJSON_AddBoolToObject(d, "play", devices[i].can_play);
            cJSON_AddBoolToObject(d, "record", devices[i].can_record);
            cJSON_AddBoolToObject(d, "ps5", devices[i].kernel_driver_attached);
            cJSON_AddBoolToObject(d, "active", devices[i].active);
            cJSON_AddBoolToObject(d, "active_out", devices[i].active_out);
            cJSON_AddBoolToObject(d, "active_in", devices[i].active_in);
            cJSON_AddStringToObject(d, "reason", devices[i].reason);
            cJSON_AddItemToArray(usb, d);
        }
        free(devices);
    }
    cJSON *overlay = cJSON_AddObjectToObject(o, "overlay");
    cJSON_AddStringToObject(overlay, "state", overlay_state());
    vau_relay_status relay;
    vau_relay_snapshot(&relay);
    cJSON_AddBoolToObject(overlay, "relay", relay.connected);
    if (relay.result) {
        cJSON *pick = cJSON_AddObjectToObject(overlay, "pick");
        cJSON_AddNumberToObject(pick, "seq", relay.seq);
        cJSON_AddStringToObject(pick, "dir", relay.input ? "input" : "output");
        cJSON_AddStringToObject(pick, "result", relay.result);
    }
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

// Where a system library's function sits in the app. A title's own dlsym finds
// nothing on 13.00, so the app asks the core, which reads the app's library
// table through the kernel; the app then calls the address itself.
static void api_dlsym(int c, const char *query)
{
    char pid[12], lib[64], sym[64];
    if (query_get(query, "pid", pid, sizeof pid) != 0 || !is_id(pid) || query_get(query, "lib", lib, sizeof lib) != 0 ||
        strncmp(lib, "libSce", 6) != 0 || query_get(query, "sym", sym, sizeof sym) != 0 || strncmp(sym, "sce", 3) != 0) {
        reply(c, "400 Bad Request", "text/plain", "pid lib sym", 11);
        return;
    }
    long addr = 0;
#ifdef __PROSPERO__
    uint32_t handle = 0;
    if (kernel_dynlib_handle(atoi(pid), lib, &handle) == 0)
        addr = (long)kernel_dynlib_dlsym(atoi(pid), handle, sym);
    LOG("dlsym %s %s in %s: 0x%lx", lib, sym, pid, addr);
#endif
    char json[48];
    snprintf(json, sizeof json, "{\"addr\":%ld}", addr > 0 ? addr : 0);
    reply(c, "200 OK", "application/json", json, strlen(json));
}

// The app polls every few seconds while it is on screen; a game in front suspends it
// (or the PS button closes it), and then it is silent. Only the app sends the native
// header. The core stays either way, for alerts and calls; the app's Quit stops it.
static _Atomic time_t app_seen;
static _Atomic int app_front = 1; // its last X-App-Front: 0 on the home screen or under the PS menu

int web_app_on_screen(void)
{
    return app_front && app_seen && time(NULL) - app_seen <= 8;
}

// The line is among the headers: body text cannot impersonate one.
static const char *header_line(const char *req, const char *body, const char *line)
{
    const char *at = strstr(req, line);
    return at && at < body ? at : NULL;
}

// Host, when sent, names this console: loopback, localhost or the address it was reached on.
static int host_ok(int c, const char *req, const char *body)
{
    const char *h = header_line(req, body, "\r\nHost: ");
    if (!h)
        return 1; // the app's IME lookup and other non-browser clients
    h += 8;
    size_t n = strcspn(h, ":\r");
    char self[16] = "127.0.0.1";
    struct sockaddr_in a;
    socklen_t alen = sizeof a;
    if (getsockname(c, (struct sockaddr *)&a, &alen) == 0 && a.sin_family == AF_INET) {
        unsigned ip = ntohl(a.sin_addr.s_addr);
        snprintf(self, sizeof self, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    }
    return (n == 9 && (strncmp(h, "127.0.0.1", 9) == 0 || strncmp(h, "localhost", 9) == 0)) ||
           (n == strlen(self) && strncmp(h, self, n) == 0);
}

// X-Core-Key: the per-boot key (core_key.h), which only the app can read.
static int key_header_ok(const char *req, const char *body)
{
    const char *h = header_line(req, body, "\r\nX-Core-Key: ");
    if (!h)
        return 0;
    h += 14;
    size_t n = strcspn(h, "\r\n");
    return h[n] == '\r' && core_key_ok(h, n);
}

// local: the peer is on this console (the native app). Chat data is only served to it.
static void handle(int c, int local)
{
    char req[16384]; // per connection: requests are served on their own threads
    size_t len = 0;
    req[0] = 0;
    char *body = NULL;
    while (len < sizeof req - 1) { // no memmem in the PS5 libc, so strstr on a NUL-terminated buffer
        if ((body = strstr(req, "\r\n\r\n"))) {
            body += 4;
            const char *cl = strstr(req, "Content-Length:");
            size_t want = cl && cl < body ? strtoul(cl + 15, NULL, 10) : 0;
            if ((size_t)(req + len - body) >= want)
                break;
        }
        ssize_t r = recv(c, req + len, sizeof req - 1 - len, 0);
        if (r <= 0)
            return;
        len += (size_t)r;
        req[len] = 0;
    }
    char method[8], target[2048]; // /api/chat names the people on screen in its query
    if (!body || sscanf(req, "%7s %2047s", method, target) != 2) {
        reply(c, "400 Bad Request", "text/plain", "bad request", 11);
        return;
    }
    char *query = strchr(target, '?');
    if (query)
        *query++ = 0;
    const char *path = target;
    int get = strcmp(method, "GET") == 0, post = strcmp(method, "POST") == 0;
    if (atomic_load(&quitting)) {
        reply(c, "503 Service Unavailable", "application/json", "", 0);
        return; // no new API work during teardown
    }
    // A page in the console's own browser connects from 127.x too. Browsers always
    // send Host, so a name other than ours is DNS rebinding. The custom header makes
    // a cross-origin request need a preflight, which this server never grants. The key
    // keeps out what is no browser: another payload or app on the console, or the LAN.
    // /api/state stays open: it is how the app finds a core, and which one, before it has the key.
    if (!host_ok(c, req, body)) {
        reply(c, "403 Forbidden", "text/plain", "host", 4);
        return;
    }
    int open_path = strncmp(path, "/api/", 5) != 0 || (get && strcmp(path, "/api/state") == 0);
    if (!open_path && !header_line(req, body, "\r\nX-Discord-Native: 1\r\n")) {
        reply(c, "403 Forbidden", "text/plain", "native app only", 15);
        return;
    }
    if (!open_path && !key_header_ok(req, body)) {
        reply(c, "403 Forbidden", "text/plain", "key", 3);
        return;
    }
    if (local && header_line(req, body, "\r\nX-Discord-Native: 1\r\n") && key_header_ok(req, body)) {
        app_seen = time(NULL);
        log_app_activity();
        app_front = !header_line(req, body, "\r\nX-App-Front: 0\r\n");
    }
    // A development core (CORE_LAN) also takes the headset's calls and the settings from the
    // LAN, with the key, for tests from a PC.
    if (!local && strncmp(path, "/api/", 5) == 0 && strcmp(path, "/api/state") != 0 &&
        strcmp(path, "/api/quit") != 0 &&
        !(CORE_LAN && (strncmp(path, "/api/bt", 7) == 0 || strcmp(path, "/api/prefs") == 0))) {
        reply(c, "403 Forbidden", "text/plain", "local only", 10);
        return;
    }

    if (get && strcmp(path, "/api/state") == 0) {
        core_key_keep(); // the app polls this first; a reinstall may have taken its key file
        const int keyed = key_header_ok(req, body);
        reply_json(c, status_json(keyed, keyed ? update_json() : NULL));
        char audio_ready[8];
        if (local && query_get(query, "audio_ready", audio_ready, sizeof audio_ready) == 0 &&
            strcmp(audio_ready, "1") == 0)
            ga_tv_app_ready(); // ensure_core's earlier probe carries no readiness flag
    } else if (post && strcmp(path, "/api/browser-login") == 0) {
        if (browser_auth_request() == 0)
            reply(c, "202 Accepted", "application/json", "{\"ok\":true}", 11);
        else
            reply(c, "409 Conflict", "application/json", "{\"ok\":false}", 12);
    } else if (post && strcmp(path, "/api/browser-cancel") == 0) {
        browser_auth_cancel();
        reply(c, "200 OK", "application/json", "{\"ok\":true}", 11);
    } else if (get && strcmp(path, "/api/chat") == 0) {
        // ?v=: the version the app holds; unchanged, nothing is sent.
        char v[24] = "", focus[32], want[1600];
        // ?focus=: the server the app now shows; &want=: who of it is on screen ("-" nobody new),
        // the only ones asked for. Without want, all of its unknown voice members are.
        if (query_get(query, "focus", focus, sizeof focus) == 0 && is_id(focus)) {
            if (query_get(query, "want", want, sizeof want) == 0)
                chat_focus_members(focus, want);
            else
                chat_focus_guild(focus);
        }
        if (query_get(query, "v", v, sizeof v) == 0 && v[0] && strtol(v, NULL, 10) == chat_tree_version())
            reply(c, "304 Not Modified", "application/json", "", 0);
        else
            reply_json(c, chat_tree_json());
    } else if (get && strcmp(path, "/api/events") == 0) {
        char since[24] = "0", wait[8] = "0";
        query_get(query, "since", since, sizeof since);
        query_get(query, "wait", wait, sizeof wait); // seconds, capped: a long poll
        int seconds = atoi(wait);
        reply_json(c, chat_events_json(strtol(since, NULL, 10), (seconds > 20 ? 20 : seconds < 0 ? 0 : seconds) * 1000));
    } else if (get && strcmp(path, "/api/messages") == 0) {
        api_messages(c, query);
    } else if (post && strcmp(path, "/api/send") == 0) {
        api_send(c, body);
    } else if (post && strcmp(path, "/api/voice_note/chunk") == 0) {
        api_voice_note_chunk(c, query, req, body);
    } else if (post && strcmp(path, "/api/voice_note/send") == 0) {
        if (signed_in(c))
            api_voice_note_send(c, body);
    } else if (get && strcmp(path, "/api/voice_note/pcm") == 0) {
        api_voice_note_pcm(c, query);
    } else if (get && strcmp(path, "/api/mentions") == 0) {
        api_mentions(c);
    } else if (get && strcmp(path, "/api/image") == 0) {
        api_image(c, query);
    } else if (post && strcmp(path, "/api/ack") == 0) {
        api_ack(c, body);
    } else if (post && strcmp(path, "/api/react") == 0) {
        api_react(c, body);
    } else if (post && strcmp(path, "/api/dm") == 0) {
        api_dm(c, body);
    } else if (post && strcmp(path, "/api/friend") == 0) {
        if (signed_in(c)) // else it already answered 409
            api_friend(c, body);
    } else if (post && strcmp(path, "/api/mod") == 0) {
        if (signed_in(c))
            api_mod(c, body);
    } else if (get && strcmp(path, "/api/profile") == 0) {
        if (signed_in(c))
            api_profile_now(c);
    } else if (post && strcmp(path, "/api/profile") == 0) {
        if (signed_in(c))
            api_profile(c, body);
    } else if (get && strcmp(path, "/api/voice") == 0) {
        reply_json(c, voice_json());
    } else if (get && strcmp(path, "/api/video_frame") == 0) {
        vau_video_focus_beat(1); // a frame asked for is a frame on screen (video_policy.h vfocus)
        api_video_frame(c, query);
    } else if (get && strcmp(path, "/api/video_au") == 0) {
        vau_video_focus_beat(1); // as a frame asked for: the app is on screen
        api_video_au(c, query);
    } else if (post && strcmp(path, "/api/video_focus") == 0) {
        // The app's heartbeat {"focused":bool}: not focused, or silent for 5 s, closes all video.
        // "live":"id,id" (video_live.h): whose cameras are decoded; absent in an older app.
        cJSON *json = cJSON_Parse(body ? body : "");
        const cJSON *f = cJSON_GetObjectItem(json, "focused");
        if (!cJSON_IsBool(f)) {
            reply(c, "400 Bad Request", "text/plain", "focused", 7);
        } else {
            vau_video_set_live(cJSON_GetStringValue(cJSON_GetObjectItem(json, "live"))); // first: none opens in between
            vau_video_focus_beat(cJSON_IsTrue(f));
            reply_json(c, cJSON_PrintUnformatted(json)); // echo: the app logs what the core took
        }
        cJSON_Delete(json);
    } else if (post && strcmp(path, "/api/voice/usb_scan") == 0) { // a device screen was entered, or Refresh
        usb_headset_rescan();
        reply_ok(c);
    } else if (post && strcmp(path, "/api/voice/relay_pick") == 0) { // before the /api/voice/ prefix
        cJSON *json = cJSON_Parse(body);
        const cJSON *dir = cJSON_GetObjectItemCaseSensitive(json, "dir");
        if (!cJSON_IsString(dir) || (strcmp(dir->valuestring, "output") && strcmp(dir->valuestring, "input")))
            refuse(c, "400 Bad Request", "Expected dir output or input.");
        else if (vau_relay_pick(strcmp(dir->valuestring, "input") == 0) != 0)
            refuse(c, "409 Conflict", "A relay pick is pending.");
        else
            reply_ok(c);
        cJSON_Delete(json);
    } else if (post && strncmp(path, "/api/voice/", 11) == 0 && signed_in(c)) {
        if (strcmp(path, "/api/voice/join") == 0)
            api_voice_join(c, body);
        else if (strcmp(path, "/api/voice/call") == 0 || strcmp(path, "/api/voice/answer") == 0)
            api_voice_call(c, body);
        else if (strcmp(path, "/api/voice/decline") == 0)
            api_voice_decline(c, body);
        else if (strcmp(path, "/api/voice/leave") == 0)
            api_voice_leave(c);
        else if (strcmp(path, "/api/voice/set") == 0)
            api_voice_set(c, body);
        else if (strcmp(path, "/api/voice/user") == 0)
            api_voice_user(c, body);
        else if (strcmp(path, "/api/voice/output") == 0)
            api_voice_output(c, body);
        else if (strcmp(path, "/api/voice/broadcast") == 0)
            api_voice_broadcast(c, body);
        else
            reply(c, "404 Not Found", "text/plain", "not found", 9);
    } else if (post && (strcmp(path, "/api/remoteplay/pair") == 0 || strcmp(path, "/api/remoteplay/unpair") == 0 ||
                        strcmp(path, "/api/remoteplay/use") == 0)) {
        api_remoteplay(c, path, body);
    } else if (get && strcmp(path, "/api/sticker-packs") == 0) {
        api_sticker_packs(c);
    } else if (get && strcmp(path, "/api/bt") == 0) {
        {
        cJSON *bt = hs_state_json();
        reply_json(c, cJSON_PrintUnformatted(bt));
        cJSON_Delete(bt);
    }
    } else if (post && strcmp(path, "/api/overlay/reload") == 0) {
        if (overlay_reload() == 0)
            reply_ok(c);
        else
            refuse(c, "409 Conflict", "The overlay is off, or reloading already.");
    } else if (post && strncmp(path, "/api/bt/", 8) == 0) {
        api_bt(c, path, body);
    } else if (post && strcmp(path, "/api/prefs") == 0) {
        api_prefs(c, body);
    } else if (post && strcmp(path, "/api/reconnect") == 0) {
        gateway_retry();
        voice_retry();
        reply(c, "202 Accepted", "application/json", "{}", 2);
    } else if (post && strcmp(path, "/api/signout") == 0) {
        LOG("sign out requested");
        char token[256];
        chat_token(token, sizeof token);
        if (!token[0]) { // nobody signed in (a second press): nothing to end, no restart
            reply(c, "200 OK", "application/json", "{\"ok\":true}", 11);
        } else if (core_sign_out() != 0) {
            refuse(c, "502 Bad Gateway", "Could not reach Discord to sign out. Try again.");
        } else if (acknowledge_quit(c)) {
            status_state("signing_out"); // not "ready" while the calls end: the app would go back
            close(c);
            core_quit(1);
        }
    } else if (post && strcmp(path, "/api/edit") == 0) {
        api_change(c, body, 0);
    } else if (post && strcmp(path, "/api/delete") == 0) {
        api_change(c, body, 1);
    } else if (get && strcmp(path, "/api/dlsym") == 0) {
        api_dlsym(c, query);
    } else if (post && strcmp(path, "/api/update/check") == 0) {
        update_check(strstr(body, "\"force\":true") != NULL);
        reply(c, "202 Accepted", "application/json", "{\"ok\":true}", 11);
    } else if (post && strcmp(path, "/api/update/start") == 0) {
        char why[96], out[160];
        if (update_start(why, sizeof why) == 0) {
            reply(c, "202 Accepted", "application/json", "{\"ok\":true}", 11);
        } else {
            int n = snprintf(out, sizeof out, "{\"error\":\"%s\"}", why); // fixed texts, no quotes
            reply(c, "409 Conflict", "application/json", out, (size_t)n);
        }
    } else if (post && strcmp(path, "/api/update/apply") == 0) {
        if (update_apply() == 0)
            reply(c, "200 OK", "application/json", "{\"ok\":true}", 11);
        else
            reply(c, "409 Conflict", "application/json", "{\"ok\":false}", 12);
    } else if (post && strcmp(path, "/api/update/restore") == 0) {
        if (update_restore() == 0)
            reply(c, "200 OK", "application/json", "{\"ok\":true}", 11);
        else
            reply(c, "409 Conflict", "application/json", "{\"ok\":false}", 12);
    } else if (post && strcmp(path, "/api/quit") == 0) {
        if (acknowledge_quit(c)) {
            LOG("quit requested");
            close(c);
            core_quit(0);
        }
    } else {
        reply(c, "404 Not Found", "text/plain", "not found", 9);
    }
}

// A thread per connection, MAX_CONNECTIONS at most (503 past that): an image fetch or a
// long poll does not hold the others. mbedTLS threading covers the shared DRBG.
struct conn {
    int c, local;
};

static int busy; // connections being served, guarded by busy_lock
static pthread_mutex_t busy_lock = PTHREAD_MUTEX_INITIALIZER;

static void *serve_one(void *arg)
{
    struct conn *k = arg;
    handle(k->c, k->local);
    close(k->c);
    free(k);
    pthread_mutex_lock(&busy_lock);
    busy--;
    pthread_mutex_unlock(&busy_lock);
    return NULL;
}

// Each connection on its own thread, so a slow one (an image from the CDN, a
// history page) does not hold up the app's polling. Capped: past the cap the
// request gets 503 at once, so the accept loop (and /api/state) never waits on one.
#define MAX_CONNECTIONS 16


void web_serve(int fd)
{
    for (int failures = 0;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        int c = accept(fd, (struct sockaddr *)&peer, &plen);
        if (c < 0) {
            // One failure is a client that gave up; no descriptors left (EMFILE) passes as
            // requests finish. A run of anything else is a dead socket: the caller listens again.
            if (errno != EMFILE && errno != ENFILE && ++failures >= 20) {
                LOG("control: accept keeps failing (errno %d), listening again", errno);
                return;
            }
            usleep(100000);
            continue;
        }
        failures = 0;
        int local = peer.sin_family == AF_INET && ntohl(peer.sin_addr.s_addr) >> 24 == 127;
        struct timeval tv = {.tv_sec = 5};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        struct conn *k = malloc(sizeof *k);
        pthread_mutex_lock(&busy_lock);
        int room = busy < MAX_CONNECTIONS;
        if (room && k)
            busy++;
        pthread_mutex_unlock(&busy_lock);
        pthread_t t;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        if (room && k) {
            k->c = c;
            k->local = local;
            if (pthread_create(&t, &attr, serve_one, k) == 0) {
                pthread_attr_destroy(&attr);
                continue;
            }
            pthread_mutex_lock(&busy_lock);
            busy--;
            pthread_mutex_unlock(&busy_lock);
        }
        pthread_attr_destroy(&attr);
        free(k);
        reply(c, "503 Service Unavailable", "text/plain", "busy", 4);
        close(c);
    }
}
