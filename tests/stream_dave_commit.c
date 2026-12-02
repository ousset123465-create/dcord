// SPDX-License-Identifier: AGPL-3.0-or-later
// As tests/voice_dave_commit.c, for a watched Go Live: the real src/stream.c. Up to ovl23 a refused commit
// sent op 31 alone, so the stream stayed black until the viewer left it.
#include "dave/group.h"
#include "ws.h"
static int test_ws_send(ws_conn *ws, int opcode, const void *data, size_t len);
#define ws_send test_ws_send
#include "../src/stream.c"
#undef ws_send

// main.c is not linked here; nothing in this test reaches these.
int core_sign_out(void) { return -1; }
void core_quit(int forget_token) { (void)forget_token; }
void core_end_calls(void) {}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

static conn *c;

static int test_ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws;
    if (opcode == WS_BINARY) {
        dg_sent(((const uint8_t *)data)[0], (const uint8_t *)data + 1, len - 1);
        return 0;
    }
    cJSON *m = cJSON_ParseWithLength(data, len);
    dg_sent((int)json_int(m, "op", -1), data, len);
    cJSON_Delete(m);
    return 0;
}

static void server(int code, const uint8_t *p, size_t n)
{
    uint8_t *m = malloc(n + 3);
    assert(m);
    m[0] = 0, m[1] = 1, m[2] = (uint8_t)code;
    memcpy(m + 3, p, n);
    on_binary(c, m, n + 3);
    free(m);
}
static DAVESessionHandle session_(void) { return c->dave; }
static int ready(void) { return c->dave_ready; }
static void key_package(void) { send_key_package(c); }

int main(void)
{
    c = calloc(1, sizeof *c);
    assert(c);
    c->watch = c->healthy = 1;
    c->udp = -1;
    snprintf(c->user_id, sizeof c->user_id, "1234123412341234");
    snprintf(c->server_id, sizeof c->server_id, "1234567890123"); // the group is this minus 1
    snprintf(c->streamer, sizeof c->streamer, "700000000000000001");
    for (int i = 1; i < DG_PEERS; i++) {
        char id[32];
        snprintf(id, sizeof id, "70000000000000%04d", i);
        users_add(c, id);
    }
    pthread_mutex_lock(&mlock);
    dave_start(c, 1);
    pthread_mutex_unlock(&mlock);
    assert(c->dave);
    static const dg_console con = {server, session_, ready};
    dg_all(&con, 1234567890122ull, c->user_id, key_package);

    // Refused every time: three re-adds, then serve() ends the connection and the viewer asks again.
    for (int i = 1; i <= 4; i++) {
        dg_clear();
        server(30, (const uint8_t *)"\0\6not a welcome", 15);
        printf("a welcome libdave refuses, %d in a row: sent [%s]\n", i, dg.sent);
        assert(!strcmp(dg.sent, i <= 3 ? "31 26 " : ""));
    }
    assert(c->readds > 3 && c->err[0]);
    puts("stream dave commit: all passed");
    return 0;
}
