// SPDX-License-Identifier: AGPL-3.0-or-later
// The gateway's session choices (src/gateway.c, included for its statics) over a fake
// WebSocket: HELLO identifies without a session and resumes with one, an invalid session
// drops it only when Discord says it is not resumable, and a heartbeat that goes
// unanswered ends the connection. Title names for "Playing" from param.json and param.sfo.
#include <unistd.h>
// docs: 1-5 s before a fresh identify; not in a test
#define sleep(s) ((void)(s))
#include "../src/gateway.c"
#undef sleep

#include <assert.h>
#include <sys/stat.h>

// main.c's, which this test does not link.
int core_sign_out(void)
{
    return -1;
}
void core_quit(int forget_token)
{
    (void)forget_token;
}
void core_end_calls(void)
{
}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

// A metadata folder as the console keeps it: dir/<title>/<file>.
static void put(const char *dir, const char *title, const char *file, const void *data, size_t n)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, title);
    mkdir(path, 0700);
    snprintf(path, sizeof path, "%s/%s/%s", dir, title, file);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(data, 1, n, f) == n);
    fclose(f);
}

static void unput(const char *dir, const char *title, const char *file)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s/%s", dir, title, file);
    unlink(path);
    snprintf(path, sizeof path, "%s/%s", dir, title);
    rmdir(path);
}

static void title_names(void)
{
    char dir[] = "/tmp/gateway-test-XXXXXX", name[128];
    assert(mkdtemp(dir));
    const char *ja = "{\"localizedParameters\":{\"defaultLanguage\":\"ja-JP\",\"ja-JP\":{\"titleName\":\"PRAGMATA\"}}}";
    const char *both = "{\"localizedParameters\":{\"defaultLanguage\":\"ja-JP\",\"ja-JP\":{\"titleName\":\"x\"},"
                       "\"en-US\":{\"titleName\":\"Astro Bot\"}}}";
    put(dir, "PPSA00001", "param.json", ja, strlen(ja));
    put(dir, "PPSA00002", "param.json", both, strlen(both));
    put(dir, "PPSA00003", "param.json", "{}", 2);
    // param.sfo: header, one entry (TITLE, utf-8, 5 bytes of 8), key table, data table.
    unsigned char sfo[64] = {0, 'P', 'S', 'F', 1, 1, 0, 0, 36, 0, 0, 0, 44, 0, 0, 0, 1, 0, 0, 0,
                             0, 0, 4, 2, 5, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0};
    memcpy(sfo + 36, "TITLE", 6);
    memcpy(sfo + 44, "Bloo", 5);
    put(dir, "CUSA00001", "param.sfo", sfo, 52);
    sfo[16] = 2; // two entries, the second past the end
    put(dir, "CUSA00002", "param.sfo", sfo, 52);
    assert(playing_title_name(dir, "PPSA00001", name, sizeof name) == 0 && strcmp(name, "PRAGMATA") == 0);
    assert(playing_title_name(dir, "PPSA00002", name, sizeof name) == 0 && strcmp(name, "Astro Bot") == 0);
    assert(playing_title_name(dir, "PPSA00003", name, sizeof name) != 0);
    assert(playing_title_name(dir, "CUSA00001", name, sizeof name) == 0 && strcmp(name, "Bloo") == 0);
    assert(playing_title_name(dir, "CUSA00002", name, sizeof name) == 0); // TITLE comes first
    sfo[36] = 'X'; // no TITLE, and the second entry's key is out of range
    put(dir, "CUSA00002", "param.sfo", sfo, 52);
    assert(playing_title_name(dir, "CUSA00002", name, sizeof name) != 0);
    assert(playing_title_name(dir, "PPSA09999", name, sizeof name) != 0);
    // 42 three-byte characters: 126 bytes fit in 128 with the NUL, the 43rd is cut whole.
    char json[400] = "{\"localizedParameters\":{\"defaultLanguage\":\"ja-JP\",\"ja-JP\":{\"titleName\":\"";
    for (int i = 0; i < 43; i++)
        strcat(json, "\xe3\x81\x82");
    strcat(json, "\"}}}");
    put(dir, "PPSA00004", "param.json", json, strlen(json));
    assert(playing_title_name(dir, "PPSA00004", name, sizeof name) == 0 && strlen(name) == 126);
    char small[5];
    assert(playing_title_name(dir, "PPSA00004", small, sizeof small) == 0 && strlen(small) == 3); // 4 bytes: one character
    unput(dir, "PPSA00004", "param.json");
    unput(dir, "PPSA00001", "param.json");
    unput(dir, "PPSA00002", "param.json");
    unput(dir, "PPSA00003", "param.json");
    unput(dir, "CUSA00001", "param.sfo");
    unput(dir, "CUSA00002", "param.sfo");
    rmdir(dir);
}

// The fake socket: what the gateway sent last, and what it reads (HELLO once, then silence).
static int sent_op = -1, heartbeats;
static char sent_session[128];
static double sent_seq = -2;
static const char *script;

int ws_open(ws_conn *ws, const char *url)
{
    (void)url;
    memset(ws, 0, sizeof *ws);
    return 0;
}

static int sent_self_mute, member_reqs, member_ids;

int ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws, (void)opcode, (void)len;
    cJSON *m = cJSON_Parse(data);
    assert(m);
    sent_op = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(m, "op"));
    heartbeats += sent_op == OP_HEARTBEAT;
    cJSON *d = cJSON_GetObjectItem(m, "d");
    const char *sid = cJSON_GetStringValue(cJSON_GetObjectItem(d, "session_id"));
    snprintf(sent_session, sizeof sent_session, "%s", sid ? sid : "");
    if (sent_op == OP_VOICE_STATE)
        sent_self_mute = cJSON_IsTrue(cJSON_GetObjectItem(d, "self_mute"));
    if (sent_op == OP_REQUEST_GUILD_MEMBERS) {
        member_reqs++;
        int n = cJSON_GetArraySize(cJSON_GetObjectItem(d, "user_ids"));
        assert(n >= 1 && n <= 100); // Discord's cap per request
        member_ids += n;
    }
    cJSON *seq = cJSON_GetObjectItem(d, "seq");
    sent_seq = cJSON_IsNumber(seq) ? seq->valuedouble : -2;
    cJSON_Delete(m);
    return 0;
}

int ws_recv(ws_conn *ws, int timeout_ms)
{
    if (script) {
        size_t n = strlen(script);
        free(ws->msg);
        ws->msg = (unsigned char *)strdup(script);
        ws->msg_len = n;
        script = NULL;
        return WS_TEXT;
    }
    usleep((useconds_t)timeout_ms * 1000);
    return 0;
}

int ws_recv_wake(ws_conn *ws, int timeout_ms, int wake_fd)
{
    (void)wake_fd; // Voice is linked here; this script only drives the gateway.
    return ws_recv(ws, timeout_ms);
}

void ws_close(ws_conn *ws, uint16_t code)
{
    (void)code;
    free(ws->msg);
    ws->msg = NULL;
}


// Voice states for n people of guild gid (ids base..base+n-1) in channel cid, as READY_SUPPLEMENTAL has them.
static void supplemental(const char *gid, const char *cid, int base, int n)
{
    cJSON *d = cJSON_CreateObject(), *gs = cJSON_AddArrayToObject(d, "guilds"), *g = cJSON_CreateObject();
    cJSON_AddStringToObject(g, "id", gid);
    cJSON *vs = cJSON_AddArrayToObject(g, "voice_states");
    for (int i = 0; i < n; i++) {
        char id[24];
        snprintf(id, sizeof id, "%d", base + i);
        cJSON *st = cJSON_CreateObject();
        cJSON_AddStringToObject(st, "user_id", id);
        cJSON_AddStringToObject(st, "channel_id", cid);
        cJSON_AddItemToArray(vs, st);
    }
    cJSON_AddItemToArray(gs, g);
    chat_dispatch("READY_SUPPLEMENTAL", d);
    cJSON_Delete(d);
}

// Op 8 for people in voice: batches of at most 100 ids per server, the focused server first, a
// capped round, never the same id twice in a session, counters per server from the chunks.
static void member_requests(void)
{
    cJSON *ready = cJSON_Parse("{\"session_id\":\"s\",\"user\":{\"id\":\"1\",\"username\":\"me\"},"
                               "\"guilds\":[{\"id\":\"900\",\"channels\":[{\"id\":\"901\",\"type\":2,\"name\":\"A\"}]},"
                               "{\"id\":\"800\",\"channels\":[{\"id\":\"801\",\"type\":2,\"name\":\"B\"}]}],"
                               "\"private_channels\":[],\"relationships\":[],\"users\":[]}");
    chat_dispatch("READY", ready);
    cJSON_Delete(ready);
    supplemental("900", "901", 10000, 250); // 250 unknown in A
    supplemental("800", "801", 20000, 3);   // 3 unknown in B, the server on screen
    chat_focus_guild("800");
    cJSON *reqs = chat_voice_member_requests();
    // B's 3 first, then A's 250 as 100 + 100 + 50: four requests, every id once.
    assert(cJSON_GetArraySize(reqs) == 4);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(reqs, 0), "guild_id")), "800") == 0);
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetArrayItem(reqs, 0), "user_ids")) == 3);
    int total = 0;
    for (int i = 1; i < 4; i++) {
        cJSON *r = cJSON_GetArrayItem(reqs, i);
        assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "guild_id")), "900") == 0);
        int n = cJSON_GetArraySize(cJSON_GetObjectItem(r, "user_ids"));
        assert(n == (i < 3 ? 100 : 50));
        total += n;
    }
    assert(total == 250);
    cJSON_Delete(reqs);
    // Asked once a session: a second round asks for nobody, and none is due.
    reqs = chat_voice_member_requests();
    assert(cJSON_GetArraySize(reqs) == 0);
    cJSON_Delete(reqs);
    assert(!chat_members_wanted());
    int requested, resolved;
    long long ms;
    assert(chat_member_counts("900", &requested, &resolved, &ms) && requested == 250 && resolved == 0 && ms == -1);
    // Discord answers 100 of A's (and one not found): counted, users filled.
    cJSON *chunk = cJSON_CreateObject(), *members = cJSON_AddArrayToObject(chunk, "members");
    cJSON_AddStringToObject(chunk, "guild_id", "900");
    for (int i = 0; i < 100; i++) {
        char id[24];
        snprintf(id, sizeof id, "%d", 10000 + i);
        cJSON *m = cJSON_CreateObject(), *u = cJSON_AddObjectToObject(m, "user");
        cJSON_AddStringToObject(u, "id", id);
        cJSON_AddStringToObject(u, "username", "someone");
        cJSON_AddItemToArray(members, m);
    }
    cJSON *nf = cJSON_AddArrayToObject(chunk, "not_found");
    cJSON_AddItemToArray(nf, cJSON_CreateString("10249"));
    long before = chat_tree_version();
    chat_dispatch("GUILD_MEMBERS_CHUNK", chunk);
    cJSON_Delete(chunk);
    assert(chat_tree_version() > before);
    assert(chat_member_counts("900", &requested, &resolved, &ms) && requested == 250 && resolved == 100 && ms >= 0);
    char *events = chat_events_json(0, 0);
    assert(events && strstr(events, "\"t\":\"MEMBERS\"") && strstr(events, "\"guild_id\":\"900\""));
    free(events);
    // A newcomer without a member object: one more round, paced, asking only for them.
    cJSON *join = cJSON_Parse("{\"user_id\":\"30000\",\"guild_id\":\"900\",\"channel_id\":\"901\"}");
    chat_dispatch("VOICE_STATE_UPDATE", join);
    cJSON_Delete(join);
    assert(!chat_members_wanted()); // the last round was just now
    member_reqs = member_ids = 0;
    gateway g = {.token = "t", .seq = -1};
    request_voice_members(&g); // the gateway's own round, through the socket
    assert(member_reqs == 1 && member_ids == 1);
    // 1200 more unknown people: rounds of 8 requests (800 ids), the rest in the next round.
    supplemental("900", "901", 40000, 1200);
    member_reqs = member_ids = 0;
    request_voice_members(&g);
    assert(member_reqs == 8 && member_ids == 800);
    member_reqs = member_ids = 0;
    request_voice_members(&g);
    assert(member_reqs == 4 && member_ids == 400);
    // A new session (READY) may ask again.
    ready = cJSON_Parse("{\"session_id\":\"s2\",\"user\":{\"id\":\"1\"},\"guilds\":[{\"id\":\"800\",\"channels\":"
                        "[{\"id\":\"801\",\"type\":2,\"name\":\"B\"}]}],\"private_channels\":[],\"relationships\":[]}");
    chat_dispatch("READY", ready);
    cJSON_Delete(ready);
    supplemental("800", "801", 20000, 3);
    reqs = chat_voice_member_requests();
    assert(cJSON_GetArraySize(reqs) == 1);
    cJSON_Delete(reqs);
    puts("gateway: op 8 member batches <= 100 ids, focused server first, 8 a round, never asked twice a session, "
         "chunk counters and MEMBERS event passed");
}

static int64_t elapsed_since(int64_t t)
{
    return now_ms() - t;
}

int main(void)
{
    gateway g = {.token = "t", .seq = -1};

    // UMM is serialized as self_mute independently of the saved user mute.
    for (int user_mute = 0; user_mute <= 1; user_mute++) {
        voice_op4 v = {.mute = user_mute, .system_mute = 1};
        assert(send_voice_state(&g, &v) == 0 && sent_self_mute);
        v.system_mute = 0;
        assert(send_voice_state(&g, &v) == 0 && sent_self_mute == user_mute);
    }

    // No session: HELLO identifies.
    assert(on_message(&g, "{\"op\":10,\"d\":{\"heartbeat_interval\":45000}}") == 0);
    assert(sent_op == OP_IDENTIFY && g.heartbeat_ms == 45000 && g.acked);

    // A session from READY: the next HELLO resumes it at the last sequence.
    assert(on_message(&g, "{\"op\":0,\"s\":7,\"t\":\"READY\",\"d\":{\"session_id\":\"abc\","
                          "\"resume_gateway_url\":\"wss://r.example\",\"user\":{\"id\":\"1\"}}}") == 0);
    assert(strcmp(g.session_id, "abc") == 0 && g.seq == 7);
    assert(on_message(&g, "{\"op\":10,\"d\":{\"heartbeat_interval\":0}}") == 0);
    assert(sent_op == OP_RESUME && strcmp(sent_session, "abc") == 0 && sent_seq == 7);
    assert(g.heartbeat_ms == 1000); // 0 would heartbeat on every turn

    // Invalid session, resumable: keep it and reconnect. Not resumable: identify next time.
    g.reconnect = 0;
    assert(on_message(&g, "{\"op\":9,\"d\":true}") == 0 && g.reconnect && strcmp(g.session_id, "abc") == 0);
    g.reconnect = 0;
    assert(on_message(&g, "{\"op\":9,\"d\":false}") == 0 && g.reconnect && !g.session_id[0] && !g.resume_url[0]);
    assert(on_message(&g, "{\"op\":10,\"d\":{\"heartbeat_interval\":45000}}") == 0 && sent_op == OP_IDENTIFY);

    // Discord asks for a heartbeat: one goes out at once and waits for its ACK.
    assert(on_message(&g, "{\"op\":1,\"d\":null}") == 0 && sent_op == OP_HEARTBEAT && !g.acked);
    assert(on_message(&g, "{\"op\":11}") == 0 && g.acked);

    // A connection whose heartbeat is never acknowledged ends (client side: 0) after the
    // second beat is due, within about two intervals of the 1 s floor.
    gateway z = {.token = "t", .seq = -1};
    script = "{\"op\":10,\"d\":{\"heartbeat_interval\":1000}}";
    heartbeats = 0;
    int64_t t = now_ms();
    assert(run_connection(&z) == 0);
    assert(heartbeats == 1 && elapsed_since(t) >= 1000 && elapsed_since(t) < 4000);

    title_names();
    member_requests();
    char out[512];
    assert(playing_icon_url("{\"success\":true,\"metadata\":{\"icon\":\"https://cdn.example/x.png\"}}", out, sizeof out) == 0 &&
           strcmp(out, "https://cdn.example/x.png") == 0);
    assert(playing_icon_url("{\"success\":false,\"metadata\":{\"icon\":\"https://cdn.example/x.png\"}}", out, sizeof out) != 0);
    assert(playing_icon_url("{\"success\":true,\"metadata\":{\"icon\":\"http://cdn.example/x.png\"}}", out, sizeof out) != 0);
    assert(playing_icon_url("not json", out, sizeof out) != 0);
    assert(playing_icon_url("{\"success\":true,\"metadata\":{\"icon\":\"https://cdn.example/x.png\"}}", out, 10) != 0);
    assert(playing_asset("[{\"url\":\"https://cdn.example/x.png\",\"external_asset_path\":\"external/ab/https/cdn.example/x.png\"}]", out,
                         sizeof out) == 0 && strcmp(out, "mp:external/ab/https/cdn.example/x.png") == 0);
    assert(playing_asset("[]", out, sizeof out) != 0 && playing_asset("{}", out, sizeof out) != 0);
    puts("gateway: identify or resume on HELLO, invalid sessions, heartbeat timeout, title names, covers passed");
    return 0;
}
