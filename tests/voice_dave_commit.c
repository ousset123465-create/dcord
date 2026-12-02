// SPDX-License-Identifier: AGPL-3.0-or-later
// The call's DAVE group with the real src/voice.c and the real libdave (tests/dave/group.h). The first
// UpdatePath after joining must work (mlspp's empty optional, tools/dave/patches/0001: "ProcessCommit:
// bad_optional_access" on the console), and a commit libdave refuses must bring us back (op 31, reset, op 26).
#include "dave/group.h"
#include "ws.h"
static int test_ws_send(ws_conn *ws, int opcode, const void *data, size_t len);
#define ws_send test_ws_send
#include "../src/voice.c"
#undef ws_send

static vthread t;

static int test_ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws;
    if (opcode == WS_BINARY) {
        dg_sent(((const uint8_t *)data)[0], (const uint8_t *)data + 1, len - 1);
        return 0;
    }
    cJSON *m = cJSON_ParseWithLength(data, len);
    const int op = (int)json_int(m, "op", -1);
    cJSON_Delete(m);
    if (op == 23 || op == 31) // what the DAVE code sends, not op 15 and the like
        dg_sent(op, data, len);
    return 0;
}

static void server(int op, const uint8_t *p, size_t n)
{
    uint8_t *m = malloc(n + 3);
    assert(m);
    m[0] = 0, m[1] = 1, m[2] = (uint8_t)op;
    memcpy(m + 3, p, n);
    on_binary(&t, m, n + 3);
    free(m);
}
static DAVESessionHandle session(void) { return t.dave; }
static int ready(void) { return t.dave_ready; }
static void key_package(void) { send_key_package(&t); }

int main(void)
{
    t.udp = -1;
    snprintf(t.user_id, sizeof t.user_id, "1234123412341234");
    snprintf(t.channel_id, sizeof t.channel_id, "1234567890123");
    for (int i = 1; i < DG_PEERS; i++) {
        char id[32];
        snprintf(id, sizeof id, "70000000000000%04d", i);
        users_add(&t, id);
    }
    cur = att_owner = &t;
    static const uint8_t key32[32] = {1};
    vau_attach(-1, key32, 7, t.user_id, 1);
    dave_start(&t, 1);
    assert(t.dave);
    static const dg_console con = {server, session, ready};
    dg_all(&con, 1234567890123ull, t.user_id, key_package);
    puts("voice dave commit: all passed");
    return 0;
}
