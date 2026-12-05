#include "voice.h"
#include "json_num.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <dave/dave.h>
#include "dave_fail.h"
#include "log.h"
#include "tls.h"
#include "voice_audio.h"
#include "user_audio.h"
#include "bc_diag.h"
#include "voice_proto.h"
#include "voice_video.h"
#include "video_policy.h"
#include "prefs.h"
#include "ws.h"

// Voice gateway version 8: the recommended one (docs/voice-connections).
#define VOICE_QUERY "/?v=8"
#define JOIN_TIMEOUT_MS 20000
#define SESSION_MS 15000    // from the websocket's open to a session description (or a resume) at most
#define GATEWAY_WAIT_MS 5000 // after a close that may be a move: the gateway's word on it
#define SERVER_WAIT_MS 20000 // a voice server that was taken away: the next one, or we ask again
#define VOICE_MEDIA_DEAD -3 // the websocket works and the media does not (voice_health.h)
// The voice server could not be reached at all (no network, no DNS). With our own gateway
// connection gone too it is the network, and the call waits up to UNREACHABLE_MS for it;
// otherwise the 90 s of voice_health.h count.
#define VOICE_UNREACHABLE -4
#define UNREACHABLE_MS (10 * 60 * 1000)
#define MAX_USERS 99 // a voice channel's limit
#define IDS 32

enum vstate { V_IDLE, V_JOINING, V_CONNECTING, V_SECURING, V_CONNECTED, V_ERROR };
static const char *state_names[] = {"idle", "joining", "connecting", "securing", "connected", "error"};

// One voice connection, owned by its thread. Detached: the thread frees it on exit.
typedef struct {
    // copied from the gateway when the thread starts
    char endpoint[256], token[128], session_id[64], server_id[IDS], channel_id[IDS], user_id[IDS];
    _Atomic int stop;   // set (under lock) when a newer state replaces this connection
    ws_conn ws;
    int udp;            // -1 until READY
    uint32_t ssrc;
    char mode[40];
    uint8_t key[32];
    int64_t seq_ack;    // last sequence number seen, -1 none
    int ready, healthy; // READY seen (resume is possible); a session description arrived
    int64_t hb_ms, next_hb, hb_sent;
    int hb_acked;
    int dave_version, pending_version, dave_ready;
    DAVESessionHandle dave;
    uint8_t ext_sender[512]; // op 25, sent once per call: a reset session needs it again
    size_t ext_sender_len;
    char users[MAX_USERS][IDS]; // who is in the call, for DAVE
    int readds;                 // op 31 re-add requests in a row
    const char *fresh;          // a resume cannot help: identify again, and why
    vh_watch watch;             // is media still arriving; started by attach_audio
    vh_ladder ladder;           // the recovery under way (kept across its connections)
    int64_t watch_at, health_at, up_at, rx_at, wants_tat;
    int cameras;                // how many the last op 15 asked for
    unsigned n_in, n_out, n_wants;
    int n_users;
    // Audio SSRCs named by op 5 / op 12. Discord sends them for the people already talking right
    // at the join, before op 4, and vau_attach starts a clean peer table: attach_audio gives them
    // again (ovl19 on hardware: "op 12 ... audio 18760" then "ssrc 18760 unmatched" after attach).
    struct {
        uint32_t ssrc;
        char user[IDS];
    } amap[MAX_USERS];
    int n_amap;
    int video;                  // this connection negotiated video receive (prefs video_receive)
    // Op 15 follows video_mode and the tiers (video_wants_tick): what was last sent.
    int64_t wants_at;
    unsigned wants_gen;
    int wants_mode, wants_sent;
    uint32_t wants_sum;         // of the last op 15's content: the same again is not sent
    char err[256];
} vthread;

// Everything below is guarded by lock. Other threads only read or queue requests.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char self_id[IDS];
static char gw_session[64]; // this gateway session's id (READY): voice states of ours carry it
static enum vstate state = V_IDLE;
static char err_text[256];
static unsigned call_serial; // Changes with call intent, never with a transport reconnect.
static char want_guild[IDS], want_channel[IDS]; // the call asked for (or current)
static char guild[IDS], channel[IDS];         // the call Discord confirmed (VOICE_STATE_UPDATE)
static char session_id[64], token[128], endpoint[256];
static int mute = 1, deaf = 0, system_mute;
static int joined_since_leave; // a join started (even one that failed): its end undoes our console mute
static int release_due;        // a call ended: unmute the console, retried until it takes
static int ping_ms, secure;
static char refused[160];
static int64_t joined_ms, since_ms;
static int op4_due;
static int64_t gateway_at;     // voice_tick: the gateway thread is connected and running
static int64_t server_gone_ms; // VOICE_SERVER_UPDATE without an endpoint: waiting for the next, 0 not
static int64_t rejoined_ms;    // the last automatic rejoin after a close the gateway did not explain
static char listed[32]; // the channel Discord last said we are in (our VOICE_STATE_UPDATE); "" none
static voice_op4 op4;
static vthread *cur; // the connection that may report; NULL when none
static vthread *att_owner; // the connection the audio engine serves (voice_audio.c)

// Who in our call sends video: op 12 from the voice server (SSRCs) and self_video from the
// gateway's VOICE_STATE_UPDATE (the camera flag Discord shows). Guarded by lock.
typedef struct {
    voice_video_user u; // user_id is always set; the SSRC parts only with has_op12
    int has_op12;
    int self_video; // -1 not reported yet
} video_peer;
static video_peer vpeers[MAX_USERS];
static int n_vpeers;
static int video_negotiated; // the current connection offered H.264 receive
static char video_codec[16]; // what op 4 / op 14 chose, "" unknown

static video_peer *vpeer_locked(const char *user_id, int create)
{
    if (!user_id || !user_id[0] || strlen(user_id) >= IDS)
        return NULL;
    for (int i = 0; i < n_vpeers; i++)
        if (strcmp(vpeers[i].u.user_id, user_id) == 0)
            return &vpeers[i];
    if (!create || n_vpeers == MAX_USERS)
        return NULL;
    video_peer *p = &vpeers[n_vpeers++];
    memset(p, 0, sizeof *p);
    memcpy(p->u.user_id, user_id, strlen(user_id) + 1);
    p->self_video = -1;
    return p;
}

static void vpeer_remove_locked(const char *user_id)
{
    video_peer *p = vpeer_locked(user_id, 0);
    if (!p)
        return;
    *p = vpeers[--n_vpeers];
}

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int64_t wall_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void copy(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
}

static const char *str(cJSON *o, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItem(o, key));
}

static int64_t num(cJSON *o, const char *key)
{
    return json_int(o, key, 0);
}

// Lock held. Replaces the current connection: its thread exits without reporting.
int voice_wanted(void)
{
    pthread_mutex_lock(&lock);
    int w = want_channel[0] != 0;
    pthread_mutex_unlock(&lock);
    return w;
}

unsigned voice_call_id(void)
{
    pthread_mutex_lock(&lock);
    unsigned id = want_channel[0] ? call_serial : 0;
    pthread_mutex_unlock(&lock);
    return id;
}

int voice_current(char guild_id[32], char channel_id[32], char user_id[32], char session[64])
{
    pthread_mutex_lock(&lock);
    int ok = state == V_CONNECTED && channel[0] && session_id[0];
    if (ok) {
        copy(guild_id, IDS, guild);
        copy(channel_id, IDS, channel);
        copy(user_id, IDS, self_id);
        copy(session, 64, session_id);
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

static void stop_locked(void)
{
    if (cur) {
        cur->stop = 1;
        cur = NULL;
    }
}

static void set_state_locked(enum vstate s)
{
    if (s == V_CONNECTED && state != V_CONNECTED)
        since_ms = wall_ms();
    if (s != V_CONNECTED)
        since_ms = 0;
    if (s == V_JOINING && state != V_JOINING)
        joined_ms = mono_ms(); // the join timeout counts from entering this state
    if (s == V_IDLE || s == V_ERROR)
        secure = ping_ms = 0; // the next call starts without the last one's
    state = s;
}

// Lock held: sends a leave (op 4 with null channel) for the gateway to make.
static void queue_leave_locked(void)
{
    op4 = (voice_op4){.mute = mute, .deaf = deaf};
    op4_due = 1;
}

// Lock held: starts the voice thread once the gateway has given us everything it needs.
static void start_locked(void);
static void maybe_start_locked(void)
{
    if (!cur && session_id[0] && token[0] && endpoint[0] && channel[0])
        start_locked();
}

void voice_set_self(const char *user_id)
{
    pthread_mutex_lock(&lock);
    if (strcmp(self_id, user_id ? user_id : "") != 0)
        listed[0] = 0; // another account: where Discord listed the last one is not ours
    copy(self_id, sizeof self_id, user_id);
    pthread_mutex_unlock(&lock);
}

// The console mute a call set, released once the call has ended (outside lock: IPC). Kept due
// until the console reads back unmuted, so a failed attempt is retried on the next tick.
static void release_try(void)
{
    pthread_mutex_lock(&lock);
    int due = release_due && (state == V_IDLE || state == V_ERROR);
    pthread_mutex_unlock(&lock);
    if (!due || vau_system_mute_set(0) != 0)
        return;
    pthread_mutex_lock(&lock);
    if (state == V_IDLE || state == V_ERROR)
        release_due = 0;
    pthread_mutex_unlock(&lock);
}

void voice_join(const char *guild_id, const char *channel_id)
{
    pthread_mutex_lock(&lock);
    int here = (state == V_CONNECTING || state == V_SECURING || state == V_CONNECTED) &&
               strcmp(channel, channel_id) == 0;
    if (!here) { // already in it: nothing to send
        mute = 1; // every call starts muted
        joined_since_leave = 1;
        release_due = 0; // the new call sets its own mute
        copy(want_guild, sizeof want_guild, guild_id);
        if (strcmp(want_channel, channel_id) && ++call_serial == 0) ++call_serial;
        copy(want_channel, sizeof want_channel, channel_id);
        op4 = (voice_op4){.mute = mute, .deaf = deaf, .leave_first = !cur && listed[0]};
        copy(op4.guild, sizeof op4.guild, guild_id);
        copy(op4.channel, sizeof op4.channel, channel_id);
        op4_due = 1;
        err_text[0] = 0;
        joined_ms = mono_ms();
        set_state_locked(V_JOINING);
    }
    pthread_mutex_unlock(&lock);
    if (here)
        return;
    // The start mute goes on the console's mute (outside lock: IPC), so the controller light shows
    // it; if that fails the Discord-only mute above stays.
    int system_set = vau_system_mute_set(1) == 0;
    pthread_mutex_lock(&lock);
    if (system_set) {
        mute = 0;
        if (op4_due)
            op4.mute = 0; // the join not sent yet: system_mute is added when it is taken
    }
    if (state == V_IDLE || state == V_ERROR)
        release_due = 1; // left while the start mute was being set: undo it on the next tick
    int now_mute = mute, now_deaf = deaf;
    pthread_mutex_unlock(&lock);
    vau_set_flags(now_mute, now_deaf);
}

static char session_file[256]; // our last gateway session id, to spot our own ghost

void voice_init(const char *data_dir)
{
    snprintf(session_file, sizeof session_file, "%s/voice_session", data_dir);
    ua_init(data_dir); // per-user volume / mute for me (user_audio.h), before the engine mixes
    vau_init();
}

// The guild where READY shows us in voice under session prev (our previous run), or NULL.
static const char *ghost_guild(cJSON *ready, const char *prev)
{
    cJSON *g, *vs;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(ready, "guilds"))
        cJSON_ArrayForEach(vs, cJSON_GetObjectItem(g, "voice_states")) {
            const char *user = str(vs, "user_id"), *sid = str(vs, "session_id");
            if (user && sid && strcmp(user, self_id) == 0 && strcmp(sid, prev) == 0)
                return str(g, "id");
        }
    return NULL;
}

// A fresh gateway session (READY): our old voice connection cannot be resumed. Rejoin
// the call we want, or leave a ghost our previous run left behind (rejoining that same
// channel would change nothing for Discord). A voice state owned by another session
// (the same account on a phone or PC) is left alone: Discord allows one call per account.
void voice_on_ready(cJSON *ready)
{
    char prev[64] = "";
    FILE *f = session_file[0] ? fopen(session_file, "r") : NULL;
    if (f) {
        if (!fgets(prev, sizeof prev, f))
            prev[0] = 0;
        fclose(f);
    }
    const char *sid = str(ready, "session_id");
    if (sid && session_file[0] && (f = fopen(session_file, "w"))) {
        fputs(sid, f);
        fclose(f);
    }
    pthread_mutex_lock(&lock);
    const char *ghost = prev[0] ? ghost_guild(ready, prev) : NULL;
    stop_locked();
    session_id[0] = token[0] = endpoint[0] = channel[0] = guild[0] = 0;
    copy(gw_session, sizeof gw_session, sid);
    if (want_channel[0] || ghost) {
        op4 = (voice_op4){.mute = mute, .deaf = deaf};
        copy(op4.guild, sizeof op4.guild, want_channel[0] ? want_guild : ghost);
        copy(op4.channel, sizeof op4.channel, want_channel);
        op4_due = 1;
    }
    if (want_channel[0]) {
        joined_ms = mono_ms();
        set_state_locked(V_JOINING);
    } else if (ghost)
        LOG("voice: leaving the call our previous run left behind");
    pthread_mutex_unlock(&lock);
}

void voice_refuse(const char *why)
{
    pthread_mutex_lock(&lock);
    copy(refused, sizeof refused, why);
    pthread_mutex_unlock(&lock);
}

void voice_leave(void)
{
    pthread_mutex_lock(&lock);
    if (joined_since_leave)
        release_due = 1;
    joined_since_leave = 0;
    stop_locked();
    queue_leave_locked();
    want_guild[0] = want_channel[0] = guild[0] = channel[0] = 0;
    session_id[0] = token[0] = endpoint[0] = 0;
    err_text[0] = 0;
    n_vpeers = 0;
    set_state_locked(V_IDLE);
    pthread_mutex_unlock(&lock);
    // Leaving (app, overlay or Quit) gives the console its mic back: no orange light left behind.
    release_try();
}

int voice_set_flags(int m, int d)
{
    // System IPC and its callback into voice.c must run outside lock.
    pthread_mutex_lock(&lock);
    int calling = state != V_IDLE && state != V_ERROR;
    pthread_mutex_unlock(&lock);
    int system_set = calling && m >= 0 && vau_system_mute_set(m) == 0; // only a call's mute touches the console's
    pthread_mutex_lock(&lock);
    int now_mute, now_deaf;
    int in_call = state != V_IDLE && state != V_ERROR;
    if (in_call) {
        if (m >= 0)
            mute = system_set ? 0 : m;
        if (d >= 0)
            deaf = d;
        op4 = (voice_op4){.mute = mute, .deaf = deaf};
        copy(op4.guild, sizeof op4.guild, want_guild);
        copy(op4.channel, sizeof op4.channel, want_channel);
        op4_due = 1;
    }
    now_mute = mute;
    now_deaf = deaf;
    pthread_mutex_unlock(&lock);
    vau_set_flags(now_mute, now_deaf);
    return in_call ? 0 : -1;
}

void voice_set_system_mute(int muted)
{
    pthread_mutex_lock(&lock);
    if (system_mute != muted) {
        system_mute = muted;
        if (want_channel[0] && state != V_IDLE && state != V_ERROR && !op4_due) {
            op4 = (voice_op4){.mute = mute, .deaf = deaf};
            copy(op4.guild, sizeof op4.guild, want_guild);
            copy(op4.channel, sizeof op4.channel, want_channel);
            op4_due = 1;
        }
    }
    pthread_mutex_unlock(&lock);
}

int voice_request_pending(void)
{
    pthread_mutex_lock(&lock);
    int due = op4_due;
    pthread_mutex_unlock(&lock);
    return due;
}

int voice_take_request(voice_op4 *out)
{
    pthread_mutex_lock(&lock);
    int due = op4_due;
    if (due) {
        *out = op4;
        out->system_mute = system_mute;
    }
    if (due && state == V_JOINING)
        joined_ms = mono_ms(); // the join timeout counts from when Discord gets it, not from the queue
    op4_due = 0;
    pthread_mutex_unlock(&lock);
    return due;
}

void voice_on_state(cJSON *d)
{
    const char *uid = str(d, "user_id"), *cid = str(d, "channel_id");
    pthread_mutex_lock(&lock);
    if (!uid || strcmp(uid, self_id) != 0) {
        // Someone else: only their camera flag, while they are in our channel.
        if (uid && channel[0] && cid && strcmp(cid, channel) == 0) {
            video_peer *p = vpeer_locked(uid, 1);
            if (p)
                p->self_video = cJSON_IsTrue(cJSON_GetObjectItem(d, "self_video"));
        } else if (uid) {
            vpeer_remove_locked(uid); // left our channel (or was never in it)
        }
        pthread_mutex_unlock(&lock);
        return;
    }
    if (!cid || strcmp(channel, cid) != 0)
        n_vpeers = 0; // we left or switched: the old channel's cameras are not ours
    const char *sid = str(d, "session_id");
    // Our account in voice from another client (a phone): Discord moved the call there, so
    // ours ended; it is not a call to join here.
    const int elsewhere = cid && sid && gw_session[0] && strcmp(sid, gw_session) != 0;
    if (elsewhere)
        LOG("voice: this account joined voice on another device");
    copy(listed, sizeof listed, elsewhere ? NULL : cid);
    if (!cid || elsewhere) { // we left (or were moved out by the server, or to another device)
        stop_locked();
        guild[0] = channel[0] = session_id[0] = token[0] = endpoint[0] = 0;
        if (state != V_JOINING && state != V_ERROR) { // a join we just sent stays pending
            want_guild[0] = want_channel[0] = 0;
            set_state_locked(V_IDLE);
        }
    } else {
        const char *gid = str(d, "guild_id");
        if (strcmp(channel, cid) != 0 || strcmp(session_id, sid ? sid : "") != 0) {
            stop_locked();
            if (session_id[0]) // server details of the old call; on a first join Discord may
                token[0] = endpoint[0] = 0; // send the server update first, and it is ours
            copy(session_id, sizeof session_id, sid);
            if (state != V_ERROR)
                set_state_locked(V_JOINING);
        }
        copy(channel, sizeof channel, cid);
        copy(guild, sizeof guild, gid);
        if (strcmp(want_channel, cid) && ++call_serial == 0) ++call_serial;
        copy(want_channel, sizeof want_channel, cid);
        copy(want_guild, sizeof want_guild, gid);
        maybe_start_locked();
    }
    pthread_mutex_unlock(&lock);
}

void voice_on_server(cJSON *d)
{
    const char *tok = str(d, "token"), *ep = str(d, "endpoint");
    pthread_mutex_lock(&lock);
    if (!want_channel[0]) { // not in a call: a stale server update
        pthread_mutex_unlock(&lock);
        return;
    }
    if (!ep) { // the server is moving us: wait for the next update
        stop_locked();
        token[0] = endpoint[0] = 0;
        server_gone_ms = mono_ms();
        LOG("voice: the server is moving the call, waiting for the new one");
        set_state_locked(V_CONNECTING);
    } else {
        server_gone_ms = 0;
        char bare[256];
        copy(bare, sizeof bare, strncmp(ep, "wss://", 6) == 0 ? ep + 6 : ep);
        if (!cur || strcmp(token, tok ? tok : "") != 0 || strcmp(endpoint, bare) != 0) { // a re-send changes nothing
            stop_locked();
            copy(token, sizeof token, tok);
            copy(endpoint, sizeof endpoint, bare);
            maybe_start_locked();
        }
    }
    pthread_mutex_unlock(&lock);
}

// Lock held: a join Discord did not confirm in time ends (or, for a switch, keeps the call).
static void join_timeout_locked(void)
{
    if (op4_due) // not sent yet (the gateway is reconnecting): the wait starts when it goes
        return;
    if (state == V_JOINING && mono_ms() - joined_ms > JOIN_TIMEOUT_MS && cur && channel[0]) {
        // A switch Discord never confirmed: we are still in the old channel, so stay there.
        LOG("voice: the switch was not confirmed, staying in the call");
        copy(want_guild, sizeof want_guild, guild);
        copy(want_channel, sizeof want_channel, channel);
        set_state_locked(V_CONNECTED);
    } else if (state == V_JOINING && mono_ms() - joined_ms > JOIN_TIMEOUT_MS) {
        // Discord never confirmed the channel (not a voice room, or no permission).
        copy(err_text, sizeof err_text, "Discord did not confirm the voice channel.");
        stop_locked();
        guild[0] = channel[0] = 0;
        queue_leave_locked();
        set_state_locked(V_ERROR);
    }
}

// Lock held: leave and join again through the gateway, which brings a new session and server.
static void rejoin_locked(void)
{
    token[0] = endpoint[0] = 0;
    server_gone_ms = 0;
    op4 = (voice_op4){.mute = mute, .deaf = deaf, .leave_first = listed[0] != 0};
    copy(op4.guild, sizeof op4.guild, want_guild);
    copy(op4.channel, sizeof op4.channel, want_channel);
    op4_due = 1;
    joined_ms = mono_ms();
    set_state_locked(V_JOINING);
}

void voice_tick(void)
{
    pthread_mutex_lock(&lock);
    gateway_at = mono_ms();
    join_timeout_locked();
    if (server_gone_ms && (cur || state != V_CONNECTING || !want_channel[0]))
        server_gone_ms = 0;
    if (server_gone_ms && mono_ms() - server_gone_ms > SERVER_WAIT_MS) {
        LOG("voice recovery: no new voice server in %d s, joining again", SERVER_WAIT_MS / 1000);
        rejoin_locked();
    }
    // A call that ended without our leave (Discord removed us, join timeout, error) still
    // gives the console its mic back.
    if (joined_since_leave && (state == V_IDLE || state == V_ERROR)) {
        joined_since_leave = 0;
        release_due = 1;
    }
    pthread_mutex_unlock(&lock);
    release_try();
}

char *voice_state_json(void)
{
    char ids[8][VAU_ID];
    int ns = vau_speaking(ids, 8); // before our lock: the engine reports UMM only with its mutex released
    vau_stream_info sw;
    vau_stream_get(&sw);
    pthread_mutex_lock(&lock);
    join_timeout_locked();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", state_names[state]);
    cJSON_AddStringToObject(o, "channel", channel[0] ? channel : want_channel);
    cJSON_AddStringToObject(o, "guild", channel[0] ? guild : want_guild);
    cJSON_AddBoolToObject(o, "mute", mute);
    cJSON_AddBoolToObject(o, "system_mute", system_mute);
    cJSON_AddBoolToObject(o, "deaf", deaf);
    cJSON_AddNumberToObject(o, "ping_ms", ping_ms);
    cJSON_AddBoolToObject(o, "secure", secure);
    cJSON_AddNumberToObject(o, "since_ms", (double)since_ms);
    cJSON_AddStringToObject(o, "error", err_text);
    cJSON_AddStringToObject(o, "refused", refused);
    cJSON *speaking = cJSON_AddArrayToObject(o, "speaking");
    for (int i = 0; i < ns; i++)
        cJSON_AddItemToArray(speaking, cJSON_CreateString(ids[i]));
    // Video receive (docs/VIDEO-RECEIVE-PLAN.md): who has a camera on, and what we reassemble.
    cJSON_AddBoolToObject(o, "video_receive", video_negotiated);
    cJSON_AddNumberToObject(o, "video_mode", vmode_clamp(prefs_get("video_mode")));
    cJSON_AddStringToObject(o, "video_codec", video_codec);
    // The Go Live being watched (stream_watch.h): why a viewer still waits, in one place.
    cJSON *w = cJSON_AddObjectToObject(o, "stream_watch");
    cJSON_AddStringToObject(w, "user_id", sw.user);
    cJSON_AddStringToObject(w, "state", sw.state);
    cJSON_AddStringToObject(w, "error", sw.error);
    cJSON_AddNumberToObject(w, "dave_version", sw.dave_version);
    cJSON_AddNumberToObject(w, "packets", sw.packets);
    cJSON_AddNumberToObject(w, "audio_frames", sw.audio);
    cJSON *video = cJSON_AddArrayToObject(o, "video");
    for (int i = 0; i < n_vpeers; i++) {
        const video_peer *p = &vpeers[i];
        const int on = (p->has_op12 && voice_video_user_on(&p->u)) || p->self_video == 1;
        cJSON *v = cJSON_CreateObject();
        cJSON_AddStringToObject(v, "user_id", p->u.user_id);
        cJSON_AddBoolToObject(v, "camera", on);
        if (p->self_video >= 0)
            cJSON_AddBoolToObject(v, "self_video", p->self_video);
        if (p->has_op12) {
            cJSON_AddNumberToObject(v, "video_ssrc", (double)p->u.video_ssrc);
            cJSON *streams = cJSON_AddArrayToObject(v, "streams");
            for (int k = 0; k < p->u.n_streams; k++) {
                const voice_video_stream *s = &p->u.streams[k];
                cJSON *j = cJSON_CreateObject();
                cJSON_AddStringToObject(j, "rid", s->rid);
                cJSON_AddNumberToObject(j, "ssrc", (double)s->ssrc);
                cJSON_AddNumberToObject(j, "rtx_ssrc", (double)s->rtx_ssrc);
                if (s->active >= 0)
                    cJSON_AddBoolToObject(j, "active", s->active);
                if (s->quality >= 0)
                    cJSON_AddNumberToObject(j, "quality", s->quality);
                cJSON_AddItemToArray(streams, j);
            }
        }
        // Receive counters (docs/INAPP-VIDEO-PLAYER-DESIGN.md Phase 1): frames/keyframes are
        // reassembled units; the rest is the DAVE decrypt of those units.
        vau_video_counters c;
        if (vau_video_user_counters(p->u.user_id, &c)) {
            cJSON_AddNumberToObject(v, "packets", c.packets);
            cJSON_AddNumberToObject(v, "frames", c.frames);
            cJSON_AddNumberToObject(v, "keyframes", c.keyframes);
            cJSON_AddNumberToObject(v, "frames_decrypted", c.decrypted);
            cJSON_AddNumberToObject(v, "keyframes_decrypted", c.keyframes_decrypted);
            cJSON_AddNumberToObject(v, "decrypt_failures", c.decrypt_failures);
            cJSON_AddNumberToObject(v, "invalid_nonce", c.invalid_nonce);
            cJSON_AddNumberToObject(v, "dropped_before_key", c.dropped_before_key);
            cJSON_AddStringToObject(v, "last_error", c.last_error);
            // Phase 2a decode (prefs video_decode; zeros while it is off): additive fields.
            cJSON_AddBoolToObject(v, "decoding", c.decoding);
            cJSON_AddNumberToObject(v, "frames_decoded", c.decoded);
            cJSON_AddNumberToObject(v, "keyframes_decoded", c.keyframes_decoded);
            cJSON_AddNumberToObject(v, "decode_errors", c.decode_errors);
            cJSON_AddNumberToObject(v, "decode_dropped_before_key", c.decode_dropped_before_key);
            cJSON_AddNumberToObject(v, "frames_dropped_overload", c.dropped_overload);
            cJSON_AddNumberToObject(v, "decode_ms_last", c.decode_us_last / 1000.0);
            cJSON_AddNumberToObject(v, "decode_ms_avg", c.decode_us_avg / 1000.0);
            cJSON_AddNumberToObject(v, "decode_ms_max", c.decode_us_max / 1000.0);
            cJSON_AddNumberToObject(v, "decode_width", c.width);
            cJSON_AddNumberToObject(v, "decode_height", c.height);
            cJSON_AddStringToObject(v, "decode_last_error", c.decode_error);
        }
        // The quality ladder (video_policy.h): the user's runtime tier while decoded.
        vau_video_quality q;
        if (vau_video_get_quality(p->u.user_id, &q)) {
            cJSON_AddNumberToObject(v, "quality_tier", q.tier);
            cJSON_AddNumberToObject(v, "quality_changes", q.changes);
            cJSON_AddStringToObject(v, "quality_role", q.role == VROLE_WATCH ? "watch" : q.role == VROLE_FULL ? "full" : "thumb");
            cJSON_AddNumberToObject(v, "quality_w", q.max_w);
            cJSON_AddNumberToObject(v, "quality_h", q.max_h);
            cJSON_AddNumberToObject(v, "quality_fps", q.interval_ms ? 1000 / q.interval_ms : 0);
            cJSON_AddBoolToObject(v, "single_layer", q.single_layer);
        }
        // A screen share over the voice connection (an active op 12 stream of type "screen").
        int screen = 0;
        for (int k = 0; p->has_op12 && k < p->u.n_streams; k++)
            screen |= !strcmp(p->u.streams[k].type, "screen") && p->u.streams[k].active != 0;
        cJSON_AddBoolToObject(v, "screen", screen);
        cJSON_AddItemToArray(video, v);
    }
    pthread_mutex_unlock(&lock);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

// ---- voice thread ----------------------------------------------------------

static int send_json(vthread *t, char *s)
{
    t->n_out++;
    int r = s ? ws_send(&t->ws, WS_TEXT, s, strlen(s)) : -1;
    free(s);
    return r;
}

static int send_bin(vthread *t, int op, const uint8_t *p, size_t n)
{
    uint8_t *buf = malloc(n + 1);
    if (!buf)
        return -1;
    size_t k = voice_bin_build(buf, n + 1, op, p, n);
    int r = k ? ws_send(&t->ws, WS_BINARY, buf, k) : -1;
    free(buf);
    return r;
}

// Sets the error for the thread's end and returns the fatal code.
static int fatal(vthread *t, const char *msg)
{
    copy(t->err, sizeof t->err, msg);
    return -2;
}

// The audio engine reads this connection's session: give it the current state, or take it back.
static void audio_dave(vthread *t, int detach)
{
    pthread_mutex_lock(&lock);
    // The owner alone: a stopped thread (cur moved on) must still take its session back
    // before destroying it.
    if (att_owner == t && (detach || cur == t)) {
        if (detach) // keep the version: above 0 and not ready, the engine sends nothing in the clear
            vau_dave_state(NULL, t->dave_version, 0);
        else
            vau_dave_state(t->dave, t->dave_version, t->dave_ready);
    }
    pthread_mutex_unlock(&lock);
}

// The connection's socket ends: the engine must let go of its UDP socket and keys.
static void audio_release(vthread *t)
{
    pthread_mutex_lock(&lock);
    if (att_owner == t) {
        att_owner = NULL;
        vau_detach();
    }
    pthread_mutex_unlock(&lock);
}

static void update_state(vthread *t)
{
    pthread_mutex_lock(&lock);
    if (cur == t) {
        // Present once the session is up; alone in a channel Discord forms no MLS group
        // until someone else joins, so "secure" follows the group, not the state.
        secure = t->dave_version > 0 && t->dave_ready;
        set_state_locked(V_CONNECTED);
    }
    pthread_mutex_unlock(&lock);
    audio_dave(t, 0);
}

static int udp_open(vthread *t, const char *ip, int port)
{
    if (t->udp >= 0)
        close(t->udp);
    t->udp = -1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1)
        return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    struct timeval tv = {.tv_sec = 1};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (t->video) { // a keyframe arrives as a burst of 100-370 packets; audio-only keeps the default
        int buf = 2 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    }
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    t->udp = fd;
    return 0;
}

static int discover(vthread *t, char address[64], uint16_t *port)
{
    uint8_t req[74], rep[74];
    voice_ip_discovery_request(req, t->ssrc);
    for (int i = 0; i < 5; i++) {
        if (send(t->udp, req, sizeof req, 0) != (ssize_t)sizeof req)
            return -1;
        ssize_t n = recv(t->udp, rep, sizeof rep, 0);
        if (n == (ssize_t)sizeof rep && voice_ip_discovery_parse(rep, sizeof rep, address, port) == 0)
            return 0;
    }
    return -1;
}

// libdave's own reasons (a bad welcome, an unrecognized member, ...).
static void dave_failed(const char *source, const char *reason, void *user)
{
    (void)user;
    LOG("voice: DAVE %s: %s", source ? source : "?", reason ? reason : "?");
}

static void dave_start(vthread *t, int version)
{
    t->dave_version = t->pending_version = version; // a commit's transition keeps the version
    if (version <= 0)
        return;
    if (!t->dave)
        t->dave = daveSessionCreate(NULL, "", dave_failed, NULL);
    if (t->dave) {
        vau_lock();
        daveSessionInit(t->dave, (uint16_t)version, strtoull(t->channel_id, NULL, 10), t->user_id);
        // Discord sends the external sender once per call; after a reset (a new epoch when
        // the others left) the session has lost it and would refuse every proposal and welcome.
        if (t->ext_sender_len)
            daveSessionSetExternalSender(t->dave, t->ext_sender, t->ext_sender_len);
        vau_unlock();
    }
}

static void dave_reset(vthread *t, int version)
{
    audio_dave(t, 1); // the engine lets go of the old session before it is destroyed
    if (t->dave) {
        vau_lock();
        daveSessionDestroy(t->dave);
        vau_unlock();
    }
    t->dave = NULL;
    t->dave_ready = 0;
    t->readds = 0; // a new group gets its own re-adds
    dave_start(t, version);
    audio_dave(t, 0);
}

static void users_add(vthread *t, const char *id)
{
    for (int i = 0; i < t->n_users; i++)
        if (strcmp(t->users[i], id) == 0)
            return;
    if (t->n_users < MAX_USERS)
        copy(t->users[t->n_users++], IDS, id);
}

// An audio SSRC for a user (op 5, op 12): the engine now, and remembered for attach_audio.
static void amap_set(vthread *t, uint32_t ssrc, const char *id)
{
    if (!ssrc || !id || !id[0])
        return;
    vau_map_ssrc(ssrc, id);
    int i = 0;
    while (i < t->n_amap && strcmp(t->amap[i].user, id) != 0)
        i++;
    if (i == t->n_amap) {
        if (t->n_amap == MAX_USERS)
            return;
        t->n_amap++;
    }
    t->amap[i].ssrc = ssrc;
    copy(t->amap[i].user, sizeof t->amap[i].user, id);
}

static void amap_remove(vthread *t, const char *id)
{
    for (int i = 0; id && i < t->n_amap; i++)
        if (strcmp(t->amap[i].user, id) == 0) {
            t->amap[i] = t->amap[t->n_amap - 1];
            t->n_amap--;
            return;
        }
}

static void users_remove(vthread *t, const char *id)
{
    for (int i = 0; i < t->n_users; i++)
        if (strcmp(t->users[i], id) == 0) {
            memmove(t->users[i], t->users[i + 1], (size_t)(t->n_users - i - 1) * IDS);
            t->n_users--;
            return;
        }
}

// Opcode 1 (READY): pick the mode, open UDP, discover our address, then select it.
static int on_ready(vthread *t, cJSON *d)
{
    t->ready = 1;
    t->ssrc = (uint32_t)num(d, "ssrc");
    int chosen = 0;
    cJSON *m;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "modes"))
        if (cJSON_IsString(m) && strcmp(m->valuestring, VOICE_MODE_GCM) == 0)
            chosen = 1;
    if (!chosen)
        return fatal(t, "This voice server offers no encryption mode this build supports.");
    copy(t->mode, sizeof t->mode, VOICE_MODE_GCM);
    const char *ip = str(d, "ip");
    char address[64];
    uint16_t port = 0;
    // Video: op 12 with our camera off before anything else, as our Go Live does (stream.c
    // on_ready); without one Discord disconnects with "Invalid SSRC" once video flows.
    if (t->video && send_json(t, voice_json_video_off(t->ssrc)) != 0)
        return -1;
    if (!ip || udp_open(t, ip, (int)num(d, "port")) != 0 || discover(t, address, &port) != 0)
        return -1; // transport trouble: the caller retries
    LOG("voice: discovered our address, selecting %s%s", VOICE_MODE_GCM, t->video ? " with H.264 receive" : "");
    return send_json(t, voice_json_select_udp_video(address, port, t->mode, t->video)) == 0 ? 0 : -1;
}

static int send_key_package(vthread *t);

// The audio engine takes this connection's socket and key; again after a resume (the
// engine let go when the websocket dropped; the UDP socket and key live on). Then the state
// and the DAVE session follow.
static void attach_audio(vthread *t)
{
    t->healthy = 1;
    t->up_at = t->health_at = mono_ms();
    vh_start(&t->watch, t->up_at);
    if (t->ladder.active)
        LOG("voice recovery: connected again (attempt %d), op 12 and op 15 follow, waiting for media", t->ladder.attempt);
    pthread_mutex_lock(&lock);
    if (cur == t) {
        att_owner = t;
        vau_attach(t->udp, t->key, t->ssrc, t->user_id, t->dave_version);
        // op 11 (who is already here) arrives before this and attach starts a clean peer
        // table: list them again so their audio can be matched to them.
        for (int i = 0; i < t->n_users; i++)
            vau_expect_user(t->users[i]);
        for (int i = 0; i < t->n_amap; i++) // and whose audio is which (op 5 / op 12 before op 4)
            vau_map_ssrc(t->amap[i].ssrc, t->amap[i].user);
        // vau_attach turned video off and forgot its SSRCs: give them again (a resume sends no op 12).
        video_negotiated = t->video;
        if (t->video) {
            vau_video_enable(1);
            for (int i = 0; i < n_vpeers; i++)
                if (vpeers[i].has_op12)
                    vau_video_map(&vpeers[i].u);
        }
    }
    pthread_mutex_unlock(&lock);
    update_state(t);
}

// Opcode 4 (SESSION_DESCRIPTION): the transport key and the DAVE version to use.
static int on_session(vthread *t, cJSON *d)
{
    const char *mode = str(d, "mode");
    if (!mode || strcmp(mode, t->mode) != 0)
        return fatal(t, "The voice server chose an encryption mode this build does not use.");
    cJSON *k = cJSON_GetObjectItem(d, "secret_key");
    if (cJSON_GetArraySize(k) != 32)
        return fatal(t, "The voice server sent a bad encryption key.");
    for (int i = 0; i < 32; i++)
        t->key[i] = (uint8_t)json_item_int(cJSON_GetArrayItem(k, i), 0);
    dave_start(t, (int)num(d, "dave_protocol_version"));
    if (t->video) {
        const char *vc = str(d, "video_codec"), *ac = str(d, "audio_codec");
        LOG("voice: session codecs audio %s video %s", ac ? ac : "-", vc ? vc : "-");
        pthread_mutex_lock(&lock);
        if (cur == t)
            copy(video_codec, sizeof video_codec, vc);
        pthread_mutex_unlock(&lock);
    }
    attach_audio(t);
    LOG("voice: session up, DAVE version %d", t->dave_version);
    // HYPOTHESIS (plan section 2): what the server forwards without op 15 is unknown; ask for
    // every stream. Phase 3 narrows this to one user's low simulcast layer.
    if (t->video && send_json(t, voice_json_sink_wants_any(100)) != 0)
        return -1;
    bc_diag_audio("call join"); // TEST-PLAN-3: route/port/USB devices
    return send_key_package(t) == 0 ? 0 : -1; // Discord's clients send it at once, not only on op 24
}

// Opcode 26 (MLS_KEY_PACKAGE): the server adds us to the group with it.
static int send_key_package(vthread *t)
{
    if (!t->dave)
        return 0;
    uint8_t *kp = NULL;
    size_t len = 0;
    vau_lock();
    daveSessionGetMarshalledKeyPackage(t->dave, &kp, &len);
    vau_unlock();
    LOG("voice: DAVE key package %zu bytes", len);
    int r = kp ? send_bin(t, 26, kp, len) : 0;
    daveFree(kp);
    return r;
}

// Opcode 24 (PREPARE_EPOCH): epoch 1 starts a new MLS group, so send our key package.
static int dave_prepare_epoch(vthread *t, cJSON *d)
{
    int version = (int)num(d, "protocol_version");
    if (num(d, "epoch") != 1)
        return 0; // a version change of a running group: nothing to send yet
    dave_reset(t, version);
    return send_key_package(t);
}

// Opcode 21/22/23-style JSON: the transitions.
static int on_dave_json(vthread *t, int op, cJSON *d)
{
    int64_t tid = num(d, "transition_id");
    LOG("voice: DAVE op %d, transition %lld, version %d", op, (long long)tid, (int)num(d, "protocol_version"));
    switch (op) {
    case 21: // PREPARE_TRANSITION
        t->pending_version = (int)num(d, "protocol_version");
        if (tid == 0) {
            t->dave_version = t->pending_version;
            update_state(t);
        } else {
            return send_json(t, voice_json_transition(23, tid));
        }
        return 0;
    case 22: // EXECUTE_TRANSITION
        // A transition announced by a commit or welcome (no op 21) keeps the version:
        // pending_version is only changed by op 21, and starts as the current one.
        t->dave_version = t->pending_version;
        update_state(t);
        return 0;
    case 24:
        return dave_prepare_epoch(t, d);
    }
    return 0;
}

// The users libdave may accept in the group: everyone op 11/13 reported, and us
// (libdave checks every member of a welcome's roster, ourselves included).
static size_t recognized(vthread *t, const char *ids[MAX_USERS + 1])
{
    size_t n = 0;
    int self = 0;
    for (int i = 0; i < t->n_users; i++) {
        ids[n++] = t->users[i];
        self |= strcmp(t->users[i], t->user_id) == 0;
    }
    if (!self)
        ids[n++] = t->user_id;
    return n;
}

// Opcode 27 (MLS_PROPOSALS): libdave reads the optype byte (append/revoke) itself.
static void dave_proposals(vthread *t, const uint8_t *p, size_t n)
{
    if (!t->dave || n < 2)
        return;
    const char *ids[MAX_USERS + 1];
    size_t n_ids = recognized(t, ids);
    uint8_t *out = NULL;
    size_t out_len = 0;
    vau_lock();
    daveSessionProcessProposals(t->dave, p, n, ids, n_ids, &out, &out_len);
    vau_unlock();
    LOG("voice: DAVE proposals with %zu recognized users, commit %zu bytes", n_ids, out_len);
    if (out && out_len)
        send_bin(t, 28, out, out_len);
    if (out)
        daveFree(out);
    if (out_len) {
        t->dave_ready = 1;
        update_state(t);
    }
}


// Opcodes 29 (commit) and 30 (welcome): u16 transition id, then the MLS message.
static void dave_commit_or_welcome(vthread *t, int op, const uint8_t *p, size_t n)
{
    if (!t->dave || n < 2)
        return;
    int64_t tid = p[0] << 8 | p[1];
    const char *ids[MAX_USERS + 1];
    int failed, ignored = 0;
    if (op == 29) {
        vau_lock();
        DAVECommitResultHandle r = daveSessionProcessCommit(t->dave, p + 2, n - 2);
        vau_unlock();
        failed = !r || daveCommitResultIsFailed(r);
        ignored = !failed && daveCommitResultIsIgnored(r);
        if (r)
            daveCommitResultDestroy(r);
    } else {
        size_t n_ids = recognized(t, ids);
        vau_lock();
        DAVEWelcomeResultHandle r = daveSessionProcessWelcome(t->dave, p + 2, n - 2, ids, n_ids);
        vau_unlock();
        failed = !r;
        if (r)
            daveWelcomeResultDestroy(r);
    }
    LOG("voice: DAVE %s %s, transition %lld", op == 29 ? "commit" : "welcome",
        failed ? "failed" : ignored ? "ignored" : "ok", (long long)tid);
    if (failed)
        dave_log_refused("voice", op == 29 ? "commit" : "welcome", p + 2, n - 2);
    // The others' commit while we wait to be added (again): not ours, and not a group of ours. libdave
    // ignores it, but calls it failed once an op 27 of theirs came first. Another reset here would throw
    // away the key package our welcome is being made for.
    if (ignored || (failed && op == 29 && !t->dave_ready))
        return;
    if (failed) { // ask for a re-add, a few times: a roster we cannot match fails every time
        // The protocol (daveprotocol.com, "Recovery from Invalid Commit or Welcome"): op 31, then reset
        // the local MLS state and send a new key package; Discord removes us from the group and adds
        // us again with it. Up to ovl22 the last two were missing, so we never came back: everyone's
        // audio and video stayed encrypted to a group we were not in, until leaving and joining.
        const int n = t->readds + 1;
        if (n > 3) {
            t->fresh = "the DAVE group keeps refusing us";
            return;
        }
        LOG("voice recovery: DAVE %s failed, asking to be added again (%d of 3) with a new key package",
            op == 29 ? "commit" : "welcome", n);
        send_json(t, voice_json_transition(31, tid));
        dave_reset(t, t->dave_version);
        t->readds = n; // dave_reset starts the count again for a new group; this is the same trouble
        update_state(t);
        send_key_package(t);
        return;
    }
    t->readds = 0;
    int first = !t->dave_ready;
    t->dave_ready = 1;
    if (tid)
        send_json(t, voice_json_transition(23, tid));
    // The new epoch's keys are used once Discord executes the transition (op 22, which updates
    // the state); a transition 0 or our first group takes effect now.
    if (!tid || first)
        update_state(t);
}

// Binary frame from the server: [seq][op][payload].
static void on_binary(vthread *t, const uint8_t *msg, size_t len)
{
    voice_bin b;
    if (voice_bin_parse(msg, len, &b) != 0)
        return;
    if (b.seq >= 0)
        t->seq_ack = b.seq;
    LOG("voice: DAVE op %d, %zu bytes", b.op, b.len);
    switch (b.op) {
    case 25: // MLS_EXTERNAL_SENDER
        if (b.len <= sizeof t->ext_sender) {
            memcpy(t->ext_sender, b.payload, b.len);
            t->ext_sender_len = b.len;
        }
        if (t->dave) {
            vau_lock();
            daveSessionSetExternalSender(t->dave, b.payload, b.len);
            vau_unlock();
        }
        break;
    case 27:
        dave_proposals(t, b.payload, b.len);
        break;
    case 29:
    case 30:
        dave_commit_or_welcome(t, b.op, b.payload, b.len);
        break;
    }
}

// Text frame: a JSON opcode. Returns 0, -1 on transport trouble, -2 fatal (t->err set).
static int on_text(vthread *t, const char *json)
{
    cJSON *m = cJSON_Parse(json);
    if (!m)
        return 0;
    if (cJSON_IsNumber(cJSON_GetObjectItem(m, "seq")))
        t->seq_ack = num(m, "seq");
    int op = (int)json_int(m, "op", 0);
    cJSON *d = cJSON_GetObjectItem(m, "d");
    int r = 0;
    switch (op) {
    case 8: // HELLO
        t->hb_ms = num(d, "heartbeat_interval");
        if (t->hb_ms < 1000) // a bad interval must not turn into a heartbeat storm
            t->hb_ms = 1000;
        t->next_hb = mono_ms() + t->hb_ms;
        break;
    case 2:
        r = on_ready(t, d);
        break;
    case 4:
        r = on_session(t, d);
        break;
    case 6: { // HEARTBEAT_ACK
        t->hb_acked = 1;
        int ping = (int)(mono_ms() - t->hb_sent);
        pthread_mutex_lock(&lock);
        if (cur == t)
            ping_ms = ping;
        pthread_mutex_unlock(&lock);
        break;
    }
    case 9: // RESUMED: Discord sends no new op 4, so the engine comes back here
        attach_audio(t);
        LOG("voice: resumed");
        break;
    case 11: { // CLIENTS_CONNECT
        cJSON *u;
        cJSON_ArrayForEach(u, cJSON_GetObjectItem(d, "user_ids"))
            if (cJSON_IsString(u)) {
                users_add(t, u->valuestring);
                vau_expect_user(u->valuestring);
            }
        break;
    }
    case 5: // SPEAKING: who an ssrc belongs to
        amap_set(t, (uint32_t)num(d, "ssrc"), str(d, "user_id"));
        break;
    case 13: // CLIENT_DISCONNECT
        if (str(d, "user_id")) {
            users_remove(t, str(d, "user_id"));
            amap_remove(t, str(d, "user_id"));
            vau_forget_user(str(d, "user_id"));
            vau_video_forget(str(d, "user_id"));
            pthread_mutex_lock(&lock);
            if (cur == t)
                vpeer_remove_locked(str(d, "user_id"));
            pthread_mutex_unlock(&lock);
        }
        break;
    case 12: { // VIDEO: a user's video SSRCs (video_ssrc 0: camera off)
        voice_video_user u;
        if (voice_op12_parse(d, &u) != 0 || strcmp(u.user_id, t->user_id) == 0)
            break;
        LOG("voice: op 12 user %s audio %u video %u rtx %u, %d streams%s", u.user_id, u.audio_ssrc, u.video_ssrc,
            u.rtx_ssrc, u.n_streams, voice_video_user_on(&u) ? " (camera on)" : "");
        for (int i = 0; i < u.n_streams; i++)
            LOG("voice: op 12   rid %s ssrc %u rtx %u active %d quality %d", u.streams[i].rid, u.streams[i].ssrc,
                u.streams[i].rtx_ssrc, u.streams[i].active, u.streams[i].quality);
        if (t->video && u.audio_ssrc) // names their audio too: map it as op 5 would (video on only)
            amap_set(t, u.audio_ssrc, u.user_id);
        pthread_mutex_lock(&lock);
        if (cur == t) {
            video_peer *p = vpeer_locked(u.user_id, 1);
            if (p) {
                p->u = u;
                p->has_op12 = 1;
            }
            if (t->video)
                vau_video_map(&u);
        }
        pthread_mutex_unlock(&lock);
        t->wants_sent = 0; // op 15 again: video off must name the new SSRC, video on may have stopped it before
        break;
    }
    case 14: { // SESSION_UPDATE: may change the codecs mid-call
        const char *vc = str(d, "video_codec");
        LOG("voice: session update, video codec %s", vc ? vc : "-");
        pthread_mutex_lock(&lock);
        if (cur == t && vc)
            copy(video_codec, sizeof video_codec, vc);
        pthread_mutex_unlock(&lock);
        break;
    }
    case 21:
    case 22:
    case 24:
        r = on_dave_json(t, op, d);
        break;
    default: { // once per opcode: what the server sends that we do not use yet
        static uint64_t seen;
        if (op >= 0 && op < 64 && !(seen >> op & 1)) {
            seen |= 1ull << op;
            LOG("voice: op %d not handled", op);
        }
    }
    }
    cJSON_Delete(m);
    return r;
}

// Op 15 MEDIA_SINK_WANTS follows video_mode and each decoded user's tier (video_policy.h), re-sent
// when either changes (checked every 250 ms). Off (also: the app is not on screen): every
// known video SSRC at 0; "any" stays above 0, it covers everyone's AUDIO (vwants_any). Otherwise the
// live cameras (video_live.h; without a list from the app the first VDEC_CAMERAS) are asked at their
// tier's quality (T0 before they are decoded) and every other camera, all its layers, is stopped by
// name: one not named would come at T0.
static int video_wants_tick(vthread *t, int64_t now)
{
    if (!t->video || now - t->wants_at < 250)
        return 0;
    t->wants_at = now;
    pthread_mutex_lock(&lock);
    const int up = att_owner == t; // the session description came (attach_audio): op 15 may go
    int cameras_on = 0;
    for (int i = 0; i < n_vpeers; i++)
        cameras_on += vpeers[i].has_op12 && voice_video_user_on(&vpeers[i].u);
    pthread_mutex_unlock(&lock);
    vau_video_set_cameras(cameras_on); // a crowded call holds tiles at T0 (video_policy.h VCROWD_CAMERAS)
    if (!up)
        return 0;
    vau_video_set_mode(vmode_clamp(prefs_get("video_mode")));
    const int mode = vau_video_mode(); // Off also while the app is not on screen (vfocus)
    const unsigned gen = vau_video_quality_gen();
    if (t->wants_sent && mode == t->wants_mode && gen == t->wants_gen)
        return 0;
    uint32_t ssrcs[VWANTS_OFF_MAX];
    int quality[VWANTS_OFF_MAX], n = 0;
    char line[400];
    int at = snprintf(line, sizeof line, "video wants: mode %s", vmode_name(mode));
    if (mode != VMODE_OFF) {
        pthread_mutex_lock(&lock);
        int decoding = 0;
        vau_video_quality q;
        for (int i = 0; i < n_vpeers; i++)
            decoding += vpeers[i].has_op12 && vau_video_get_quality(vpeers[i].u.user_id, &q);
        int free_slots = VDEC_CAMERAS - decoding;
        uint8_t asked[MAX_USERS] = {0};
        for (int i = 0; i < n_vpeers && n < VWANTS_OFF_MAX; i++) { // the live ones first: never cut off
            const voice_video_user *u = &vpeers[i].u;
            if (!vpeers[i].has_op12 || !voice_video_user_on(u))
                continue;
            const uint32_t ssrc = u->video_ssrc ? u->video_ssrc : u->n_streams ? u->streams[0].ssrc : 0;
            if (!ssrc)
                continue;
            int tier = -1;
            const int live = vau_video_live(u->user_id);
            if (live != 0 && vau_video_get_quality(u->user_id, &q))
                tier = q.tier;
            else if (live > 0)
                tier = 0;
            else if (live < 0 && free_slots > 0)
                tier = 0, free_slots--;
            if (tier < 0)
                continue;
            asked[i] = 1;
            int qs[VOICE_VIDEO_STREAMS], act[VOICE_VIDEO_STREAMS], single = 1;
            for (int k = 0; k < u->n_streams; k++)
                qs[k] = u->streams[k].quality, act[k] = u->streams[k].active;
            const int layer = vq_pick_layer(qs, act, u->n_streams, tier, &single);
            ssrcs[n] = ssrc;
            quality[n] = vq_tier_table[tier].quality;
            if (at > 0 && at < (int)sizeof line - 80)
                at += snprintf(line + at, sizeof line - at, "; %s ssrc %u T%d q%d layer %s%s", u->user_id, ssrc, tier,
                               quality[n], layer >= 0 ? u->streams[layer].rid : "-",
                               single ? " (one layer offered: transport scaled)" : "");
            n++;
        }
        const int on = n;
        for (int i = 0; i < n_vpeers; i++) {
            const voice_video_user *u = &vpeers[i].u;
            if (asked[i] || !vpeers[i].has_op12 || !voice_video_user_on(u))
                continue;
            n = vwants_off_add(ssrcs, quality, n, VWANTS_OFF_MAX, u->video_ssrc, u->audio_ssrc);
            for (int k = 0; k < u->n_streams; k++)
                n = vwants_off_add(ssrcs, quality, n, VWANTS_OFF_MAX, u->streams[k].ssrc, u->audio_ssrc);
        }
        if (n > on && at > 0 && at < (int)sizeof line - 40)
            snprintf(line + at, sizeof line - at, "; %d other video ssrcs stopped", n - on);
        pthread_mutex_unlock(&lock);
    } else {
        pthread_mutex_lock(&lock);
        for (int i = 0; i < n_vpeers; i++) {
            const voice_video_user *u = &vpeers[i].u;
            if (!vpeers[i].has_op12)
                continue;
            n = vwants_off_add(ssrcs, quality, n, VWANTS_OFF_MAX, u->video_ssrc, u->audio_ssrc);
            for (int k = 0; k < u->n_streams; k++)
                n = vwants_off_add(ssrcs, quality, n, VWANTS_OFF_MAX, u->streams[k].ssrc, u->audio_ssrc);
        }
        pthread_mutex_unlock(&lock);
        snprintf(line, sizeof line, "video wants: mode Off; %d video ssrc%s stopped, audio stays on", n, n == 1 ? "" : "s");
    }
    const int any = vwants_any();
    uint32_t sum = 2166136261u; // FNV-1a: a decoder opening at the tier it was asked at changes nothing
    for (int i = 0; i < n; i++)
        sum = ((sum ^ ssrcs[i]) * 16777619u ^ (uint32_t)quality[i]) * 16777619u;
    if (t->wants_sent && mode == t->wants_mode && sum == t->wants_sum) {
        t->wants_gen = gen;
        return 0;
    }
    if (!vh_wants_allowed(&t->wants_tat, now))
        return 0; // the next tick tries again: never a storm of op 15
    t->cameras = 0;
    for (int i = 0; i < n; i++)
        t->cameras += quality[i] > 0;
    t->n_wants++;
    LOG("%s; any %d", line, any);
    if (send_json(t, voice_json_sink_wants(any, ssrcs, quality, n)) != 0)
        return -1;
    t->wants_sent = 1;
    t->wants_mode = mode;
    t->wants_gen = gen;
    t->wants_sum = sum;
    return 0;
}

// Once a second while the engine serves this connection: is media alive (voice_health.h)? Nonzero:
// it is not, and an attempt at a new session is due. The websocket's own health is not enough: the
// heartbeats can be answered for ever while nothing is heard.
static int media_watch(vthread *t, int64_t now)
{
    if (now - t->watch_at < 1000)
        return 0;
    t->watch_at = now;
    pthread_mutex_lock(&lock);
    const int up = att_owner == t, off = deaf;
    pthread_mutex_unlock(&lock);
    if (!up)
        return 0;
    vh_counts c;
    vau_media_counts(&c);
    int others = 0;
    for (int i = 0; i < t->n_users; i++)
        others += strcmp(t->users[i], t->user_id) != 0;
    if (now - t->health_at >= 30000) {
        t->health_at = now;
        LOG("voice health: up %lld s at %lld, others %d, cameras asked %d | ws in %u out %u (op 15 %u), last message "
            "%lld ms ago, heartbeat %s | datagrams %u audio ok %u bad %u video %u rtcp %u | DAVE v%d %s",
            (long long)(now - t->up_at) / 1000, (long long)wall_ms() / 1000, others, t->cameras, t->n_in, t->n_out,
            t->n_wants, (long long)(now - t->rx_at), t->hb_acked ? "acked" : "waiting", c.datagrams, c.audio_ok,
            c.audio_bad, c.video, c.rtcp, t->dave_version, t->dave_ready ? "ready" : "no group");
    }
    if (off) { // deafened: the engine reads nothing but the datagram count, so only the path can be judged
        t->watch.ok_at = t->watch.media_at = t->watch.rtp_at = now;
        t->watch.bad_base = c.audio_bad;
    }
    const char *why;
    const int r = vh_check(&t->watch, &c, others, t->cameras, now, &why);
    if (r == VH_PROBE)
        vau_probe();
    if (c.audio_ok && t->ladder.active) {
        LOG("voice recovery: RECOVERED, audio is heard again %lld s after it began (attempt %d: %s)",
            (long long)(now - t->ladder.since) / 1000, t->ladder.attempt, t->ladder.why);
        vh_recovered(&t->ladder, now);
    } else if (t->ladder.active && r == VH_OK && !t->ladder.gave_up && now - t->watch.start >= VH_SETTLED_MS) {
        LOG("voice recovery: RECOVERED, the connection is healthy and nobody talks (attempt %d: %s)",
            t->ladder.attempt, t->ladder.why);
        vh_recovered(&t->ladder, now);
    }
    if (r != VH_DEAD || t->ladder.gave_up)
        return 0;
    copy(t->ladder.why, sizeof t->ladder.why, why);
    if (t->ladder.active && now - t->ladder.since >= VH_GIVE_UP_MS) {
        // The call stays up: media that comes back by itself is taken, and starts all this afresh.
        t->ladder.gave_up = 1;
        LOG("voice recovery: GAVE UP after %d s and %d attempts: %s. The call stays joined",
            (int)((now - t->ladder.since) / 1000), t->ladder.attempt, why);
        return 0;
    }
    LOG("voice recovery: media DEAD: %s | %d others, datagrams %u audio ok %u bad %u video %u rtcp %u, last websocket "
        "message %lld ms ago, heartbeat %s", why, others, c.datagrams, c.audio_ok, c.audio_bad, c.video, c.rtcp,
        (long long)(now - t->rx_at), t->hb_acked ? "acked" : "waiting");
    t->fresh = why;
    return 1;
}

// The next connection identifies instead of resuming: a new UDP socket, transport key and DAVE group.
// The people and their SSRCs are kept, Discord's op 11, 5 and 12 bring them up to date.
static void start_fresh(vthread *t)
{
    LOG("voice recovery: a new session in place (identify, not resume): %s", t->fresh);
    t->fresh = NULL;
    t->ready = 0;
    t->seq_ack = -1;
    if (t->dave) { // audio_release already took it from the engine
        vau_lock();
        daveSessionDestroy(t->dave);
        vau_unlock();
        t->dave = NULL;
    }
    t->dave_ready = t->readds = 0;
}

// One voice websocket: identify or resume, then serve it until it ends.
// Returns the close code, 0 when stopped, -1 for a dropped connection, -2 fatal, VOICE_MEDIA_DEAD.
static int run_session(vthread *t)
{
    // A fresh identify reads the switch (prefs video_receive, 0 turns video off without a
    // rebuild); a resume keeps what this connection negotiated.
    if (!t->ready)
        t->video = prefs_get("video_receive") != 0; // derived from video_mode (prefs.c): Off negotiates none
    t->wants_sent = 0; // a new connection: op 15 again
    char *first = t->ready
        ? voice_json_resume(t->server_id, t->session_id, t->token, t->seq_ack)
        : voice_json_identify_video(t->server_id, t->user_id, t->session_id, t->token,
                                    (int)daveMaxSupportedProtocolVersion(), t->video);
    if (send_json(t, first) != 0)
        return -1;
    t->hb_acked = 1;
    t->next_hb = 0;
    const int64_t opened = t->rx_at = mono_ms();
    for (;;) {
        if (t->stop)
            return 0;
        if (t->fresh)
            return VOICE_MEDIA_DEAD;
        int speaking;
        uint32_t ssrc;
        uint64_t ticket;
        for (;;) {
            pthread_mutex_lock(&lock);
            int got = att_owner == t && !t->stop && vau_take_speaking(&speaking, &ssrc, &ticket);
            pthread_mutex_unlock(&lock);
            if (!got)
                break;
            if (send_json(t, voice_json_speaking(speaking, ssrc)) != 0)
                return -1;
            if (t->stop)
                return 0;
            vau_speaking_sent(ticket);
        }
        int64_t now = mono_ms();
        if (t->next_hb && now >= t->next_hb) {
            if (!t->hb_acked) {
                LOG("voice: heartbeat not acked in %lld ms, last message %lld ms ago, reconnecting",
                    (long long)(now - t->hb_sent), (long long)(now - t->rx_at));
                return -1;
            }
            t->hb_sent = now;
            t->hb_acked = 0;
            if (send_json(t, voice_json_heartbeat(now, t->seq_ack)) != 0)
                return -1;
            t->next_hb = now + t->hb_ms;
            continue;
        }
        pthread_mutex_lock(&lock);
        int dead = att_owner == t && vau_udp_dead();
        pthread_mutex_unlock(&lock);
        if (dead) { // a resume would keep the dead socket: identify again, for a new one
            t->fresh = "the UDP socket failed";
            return VOICE_MEDIA_DEAD;
        }
        if (!t->healthy && now - opened > SESSION_MS) {
            LOG("voice: no session from the voice server in %d s, reconnecting", SESSION_MS / 1000);
            return -1;
        }
        if (media_watch(t, now))
            return VOICE_MEDIA_DEAD;
        if (video_wants_tick(t, now) != 0)
            return -1;
        // Keep PR #10's 20 ms idle wait as fallback if the wake pipe is unavailable.
        int wait = vau_speaking_pending() ? 5 : 20;
        if (t->next_hb && t->next_hb - now < wait)
            wait = (int)(t->next_hb - now);
        pthread_mutex_lock(&lock);
        int wake_fd = att_owner == t ? vau_speaking_fd() : -1;
        pthread_mutex_unlock(&lock);
        int m = ws_recv_wake(&t->ws, wait, wake_fd);
        if (wake_fd >= 0)
            vau_speaking_drain();
        if (m == 0)
            continue;
        if (m > 0)
            t->rx_at = mono_ms(), t->n_in++;
        if (m == WS_CLOSE) {
            LOG("voice: the voice server closed the websocket, code %d, %lld s after it opened", t->ws.close_code,
                (long long)(mono_ms() - opened) / 1000);
            return t->ws.close_code;
        }
        if (m < 0)
            return -1;
        if (m == WS_BINARY) {
            on_binary(t, t->ws.msg, t->ws.msg_len);
            continue;
        }
        int r = on_text(t, (const char *)t->ws.msg);
        if (r != 0)
            return r;
    }
}

static int connect_once(vthread *t)
{
    char url[400];
    t->healthy = 0;
    snprintf(url, sizeof url, "wss://%s%s", t->endpoint, VOICE_QUERY);
    if (ws_open(&t->ws, url) != 0) {
        tls_close(&t->ws.tls);
        return VOICE_UNREACHABLE;
    }
    int code = run_session(t);
    audio_release(t);
    // 1000 tells Discord the session is over; one we mean to go on with is closed with a code of our own.
    ws_close(&t->ws, t->stop ? 1000 : 4000);
    return code;
}

// The voice thread's end: reports s (or asks for a rejoin) unless it was already replaced.
static void finish(vthread *t, enum vstate s, const char *msg, int rejoin)
{
    pthread_mutex_lock(&lock);
    if (cur == t) {
        cur = NULL;
        if (rejoin) { // the server dropped our session: ask again, it sends new details
            rejoin_locked();
        } else {
            guild[0] = channel[0] = session_id[0] = token[0] = endpoint[0] = 0;
            copy(err_text, sizeof err_text, msg);
            want_guild[0] = want_channel[0] = 0; // an error too: READY must not rejoin it in a loop
            queue_leave_locked(); // keep the gateway's view in step: we are not in the channel
            set_state_locked(s);
        }
    }
    pthread_mutex_unlock(&lock);
}

static _Atomic int retry_now; // voice_retry: the app's Retry now

void voice_retry(void)
{
    retry_now = 1;
}

static int sleep_unless_stopped(vthread *t, int seconds)
{
    retry_now = 0;
    for (int i = 0; i < seconds * 10 && !t->stop && !retry_now; i++)
        usleep(100000);
    return !t->stop;
}

static int gateway_up(void)
{
    pthread_mutex_lock(&lock);
    const int up = gateway_at && mono_ms() - gateway_at < 5000;
    pthread_mutex_unlock(&lock);
    return up;
}

// 4014 and 4022 mean "removed from the call" but also "the gateway session dropped" and "the voice server
// changed". The gateway tells which: a move, a new server or our removal replaces this thread (t->stop).
// If it says nothing and still lists us in the channel, we were not removed: join again. 1 to do so.
static int still_in_channel(vthread *t)
{
    const int64_t start = mono_ms();
    int64_t up_since = 0;
    while (!t->stop && mono_ms() - start < VH_GIVE_UP_MS) {
        if (!gateway_up())
            up_since = 0; // reconnecting: its READY rejoins by itself, a RESUME catches us up
        else if (!up_since)
            up_since = mono_ms();
        else if (mono_ms() - up_since >= GATEWAY_WAIT_MS)
            break;
        usleep(100000);
    }
    pthread_mutex_lock(&lock);
    const int64_t now = mono_ms();
    const int yes = cur == t && !t->stop && up_since && listed[0] && (!rejoined_ms || now - rejoined_ms > VH_FORGET_MS);
    if (yes)
        rejoined_ms = now;
    pthread_mutex_unlock(&lock);
    return yes;
}

static void *voice_main(void *arg)
{
    vthread *t = arg;
    int64_t unreachable_since = 0;
    for (;;) {
        int code = connect_once(t);
        if (t->stop)
            break;
        char msg[160];
        if (code == -2) {
            finish(t, V_ERROR, t->err, 0);
            break;
        }
        if (code == 4006 || code == 4009) { // session no longer valid: a fresh join
            finish(t, V_JOINING, "", 1);
            break;
        }
        if (code == 4014 || code == 4022) { // kicked, the call ended, or the server or gateway session changed
            pthread_mutex_lock(&lock);
            if (cur == t)
                set_state_locked(V_CONNECTING);
            pthread_mutex_unlock(&lock);
            const int again = still_in_channel(t);
            if (t->stop)
                break;
            LOG("voice recovery: closed with %d, %s", code, again ? "Discord still lists us in the channel: joining again"
                                                                 : "the call is over");
            finish(t, again ? V_JOINING : V_IDLE, "", again);
            break;
        }
        if (code == 4017) {
            finish(t, V_ERROR, "This channel needs end-to-end encryption, which this build does not support yet.", 0);
            break;
        }
        if (code == 4021) {
            finish(t, V_ERROR, "Discord rate limited the voice connection. Wait a minute and try again.", 0);
            break;
        }
        if ((code >= 4001 && code <= 4005) || code == 4011 || code == 4012 || code == 4016 || code == 4020) {
            snprintf(msg, sizeof msg, "Discord closed the voice connection (%d).", code);
            finish(t, V_ERROR, msg, 0);
            break;
        }
        // A dropped socket, 4015 (voice server crashed) or dead media: again, in place, with the waits
        // and the limit of voice_health.h. First a resume, unless it cannot help.
        const int64_t now = mono_ms();
        if (!t->fresh && code != VOICE_UNREACHABLE && t->ready && t->ladder.active && t->ladder.attempt >= 3)
            t->fresh = "resuming did not work";
        if (code != VOICE_MEDIA_DEAD)
            snprintf(t->ladder.why, sizeof t->ladder.why, "websocket ended (%d)", code);
        else if (t->fresh)
            copy(t->ladder.why, sizeof t->ladder.why, t->fresh);
        if (t->healthy && code != VOICE_MEDIA_DEAD && t->ladder.active)
            vh_recovered(&t->ladder, now); // the last attempt did connect: new trouble, with the longer waits
        int wait = vh_fail(&t->ladder, now);
        if (code == VOICE_UNREACHABLE && !gateway_up()) { // no network at all: wait for it
            if (!unreachable_since)
                unreachable_since = now;
            if (wait < 0 && now - unreachable_since <= UNREACHABLE_MS) {
                wait = 30;
                t->ladder.gave_up = 0;
            }
        } else
            unreachable_since = 0;
        if (wait < 0) {
            LOG("voice recovery: GAVE UP after %lld s and %d attempts: %s. The call is over",
                (long long)(now - t->ladder.since) / 1000, t->ladder.attempt, t->ladder.why);
            finish(t, V_ERROR, "Lost the voice server.", 0);
            break;
        }
        LOG("voice recovery: attempt %d in %d s, %s: %s", t->ladder.attempt, wait,
            t->fresh || !t->ready ? "identify" : "resume", t->ladder.why);
        if (t->fresh)
            start_fresh(t);
        pthread_mutex_lock(&lock);
        if (cur == t)
            set_state_locked(V_CONNECTING);
        pthread_mutex_unlock(&lock);
        if (!sleep_unless_stopped(t, wait))
            break;
    }
    if (t->dave)
        daveSessionDestroy(t->dave);
    if (t->udp >= 0)
        close(t->udp);
    free(t);
    return NULL;
}

// lock held. Starts a voice thread from the current details; the caller checked them.
static void start_locked(void)
{
    vthread *t = calloc(1, sizeof *t);
    if (!t)
        return;
    t->udp = -1;
    t->seq_ack = -1;
    copy(t->endpoint, sizeof t->endpoint, endpoint);
    copy(t->token, sizeof t->token, token);
    copy(t->session_id, sizeof t->session_id, session_id);
    copy(t->server_id, sizeof t->server_id, guild[0] ? guild : channel);
    copy(t->channel_id, sizeof t->channel_id, channel);
    copy(t->user_id, sizeof t->user_id, self_id);
    // A new connection: the server sends its op 12s again; camera flags from the gateway stay.
    for (int i = 0; i < n_vpeers; i++)
        vpeers[i].has_op12 = 0;
    video_negotiated = 0;
    video_codec[0] = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, voice_main, t) == 0) {
        cur = t;
        set_state_locked(V_CONNECTING);
    } else {
        free(t);
        copy(err_text, sizeof err_text, "Could not start the voice connection.");
        set_state_locked(V_ERROR);
    }
    pthread_attr_destroy(&attr);
}
