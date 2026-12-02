// SPDX-License-Identifier: AGPL-3.0-or-later
// What src/voice.c sends when the real libdave cannot follow a commit or welcome: op 31, and then a new
// key package (op 26) from a reset MLS state, or Discord cannot add us again and nobody is heard or seen
// any more (daveprotocol.com, "Recovery from Invalid Commit or Welcome"). ovl22 sent op 31 alone.
// Builds against ovl22's voice.c too: the negative control (tools/build/negctl23.sh).
#undef NDEBUG
#include <assert.h>
#include "ws.h"
static int readd_ws_send(ws_conn *ws, int opcode, const void *data, size_t len);
#define ws_send readd_ws_send
#include "../src/voice.c"
#undef ws_send

static char sent[512];
static int readd_ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws;
    int op = opcode == WS_BINARY ? ((const uint8_t *)data)[0] : -1;
    if (opcode == WS_TEXT) {
        cJSON *m = cJSON_ParseWithLength(data, len);
        op = (int)json_int(m, "op", -1);
        cJSON_Delete(m);
    }
    const size_t n = strlen(sent);
    snprintf(sent + n, sizeof sent - n, "%d ", op);
    return 0;
}

static void server(vthread *t, int op, const char *body, size_t n) // [seq][op][payload]
{
    uint8_t m[256] = {0, 1, (uint8_t)op};
    assert(n + 3 <= sizeof m);
    memcpy(m + 3, body, n);
    sent[0] = 0;
    on_binary(t, m, n + 3);
}

int main(void)
{
    if (daveMaxSupportedProtocolVersion() < 1) {
        puts("voice dave re-add: built without libdave, skipped");
        return 0;
    }
    static vthread t;
    t.udp = -1;
    snprintf(t.user_id, sizeof t.user_id, "1234123412341234");
    snprintf(t.channel_id, sizeof t.channel_id, "1234567890123");
    users_add(&t, "5678567856785678");
    cur = att_owner = &t;
    static const uint8_t key32[32] = {1};
    vau_attach(-1, key32, 7, t.user_id, 1);
    dave_start(&t, 1);
    assert(t.dave);

#ifndef OVL22_CONTROL // ovl22 fails here already; the control is about the welcome below
    server(&t, 29, "\0\5not a commit", 14); // no group yet: the others' commit, not for us
    printf("commit while we have no group: sent [%s], group %s\n", sent, t.dave_ready ? "READY" : "no");
    assert(!sent[0] && !t.dave_ready);
#endif

    t.dave_ready = 1; // as if we had been in a group for two minutes
    server(&t, 30, "\0\6not a welcome", 15);
    printf("a welcome libdave refuses: sent [%s], group %s\n", sent, t.dave_ready ? "READY" : "no");
    assert(!strcmp(sent, "31 26 ") && !t.dave_ready);
#ifndef OVL22_CONTROL // vthread.fresh is new
    server(&t, 30, "\0\7not a welcome", 15);
    server(&t, 30, "\0\10not a welcome", 15);
    assert(!strcmp(sent, "31 26 ") && !t.fresh);
    server(&t, 30, "\0\11not a welcome", 15); // the 4th: a new session instead
    printf("the 4th in a row: sent [%s], new session because %s\n", sent, t.fresh ? t.fresh : "-");
    assert(!sent[0] && t.fresh);
#endif
    puts("voice dave re-add: op 31 is followed by a new key package; a commit for others changes nothing. All passed");
    return 0;
}
