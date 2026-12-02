// SPDX-License-Identifier: AGPL-3.0-or-later
// A DAVE group as Discord's voice server runs it, for tests/voice_dave_commit.c and tests/stream_dave_commit.c:
// the others are real libdave sessions, the console is the real voice.c or stream.c behind two callbacks.
// The server proposes adds and removes (op 27), takes one member's commit (op 28) and hands it out (op 29),
// with a welcome for who joins (op 30). Its signature keys are the test's own.
#pragma once
#undef NDEBUG
#include <assert.h>
#include <dave/dave.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "external_sender_wrapper.h"

#define DG_PEERS 16
#define DG_CONSOLE 0 // this peer is the console
#define DG_LEAVES 32

typedef struct {
    void (*server)(int op, const uint8_t *p, size_t n); // to the console
    DAVESessionHandle (*session)(void);                 // the console's, for comparing keys
    int (*ready)(void);
} dg_console;

static struct {
    const dg_console *con;
    DAVEExternalSenderHandle ext;
    uint64_t id;
    DAVESessionHandle s[DG_PEERS];
    char user[DG_PEERS][32];
    const char *ids[DG_PEERS];
    int leaf[DG_PEERS]; // -1: not in the group
    int slot[DG_LEAVES]; // the peer there, or -1
    uint32_t epoch;
    int tid, commit_bytes, failures;
    char reason[200];
    // what the console sent since dg_clear
    char sent[256];
    uint8_t *kp, *out; // its last op 26 and op 28
    size_t kp_len, out_len;
} dg;

static void dg_quiet(DAVELoggingSeverity s, const char *file, int line, const char *msg)
{
    (void)s, (void)file, (void)line, (void)msg;
}

static void dg_failure(const char *source, const char *reason, void *user)
{
    (void)user;
    dg.failures++;
    snprintf(dg.reason, sizeof dg.reason, "%s: %s", source, reason);
}

static void dg_clear(void) { dg.sent[0] = 0; }

// The console's outgoing websocket messages.
static void dg_sent(int op, const uint8_t *p, size_t n)
{
    const size_t k = strlen(dg.sent);
    snprintf(dg.sent + k, sizeof dg.sent - k, "%d ", op);
    uint8_t **to = op == 26 ? &dg.kp : op == 28 ? &dg.out : NULL;
    if (!to)
        return;
    free(*to);
    *to = malloc(n);
    assert(*to);
    memcpy(*to, p, n);
    *(op == 26 ? &dg.kp_len : &dg.out_len) = n;
}

static void dg_peer_new(int p)
{
    uint8_t *e = NULL;
    size_t n = 0;
    if (dg.s[p])
        daveSessionDestroy(dg.s[p]);
    dg.s[p] = daveSessionCreate(NULL, "", dg_failure, NULL);
    daveExternalSenderGetMarshalledExternalSender(dg.ext, &e, &n);
    daveSessionSetExternalSender(dg.s[p], e, n);
    daveFree(e);
    daveSessionInit(dg.s[p], 1, dg.id, dg.user[p]);
}

static void dg_start(const dg_console *con, uint64_t id, const char *console_user)
{
    memset(&dg, 0, sizeof dg);
    dg.con = con;
    dg.id = id;
    dg.ext = daveExternalSenderCreate(id);
    for (int i = 0; i < DG_LEAVES; i++)
        dg.slot[i] = -1;
    for (int i = 0; i < DG_PEERS; i++) {
        snprintf(dg.user[i], sizeof dg.user[i], "%s", console_user);
        if (i != DG_CONSOLE)
            snprintf(dg.user[i], sizeof dg.user[i], "70000000000000%04d", i);
        dg.ids[i] = dg.user[i];
        dg.leaf[i] = -1;
    }
    dg.tid = 100;
    uint8_t *e = NULL;
    size_t n = 0;
    daveExternalSenderGetMarshalledExternalSender(dg.ext, &e, &n);
    con->server(25, e, n);
    daveFree(e);
}

static void dg_console_frame(int op, const uint8_t *p, size_t n)
{
    uint8_t *m = malloc(n + 2);
    assert(m);
    m[0] = (uint8_t)(dg.tid >> 8), m[1] = (uint8_t)dg.tid;
    memcpy(m + 2, p, n);
    dg.con->server(op, m, n + 2);
    free(m);
}

// One epoch: `removes` leave, `adds` join, `by` commits (a peer, or the console with its last op 28).
// hide_first: the console does not get the first op 27. deaf: the console is not in the group, and gets
// the others' op 27 and op 29 all the same. Returns how many members could not follow.
static int dg_change(const int *removes, int n_rm, const int *adds, int n_add, int by, int hide_first, int deaf)
{
    uint8_t *out = NULL, *commit = NULL, *welcome = NULL;
    size_t out_len = 0, commit_len = 0, welcome_len = 0;
    int bad = 0;
    for (int i = 0; i < n_rm + n_add; i++) {
        uint8_t *prop = NULL, *kp = NULL;
        size_t n = 0, k = 0;
        const int p = i < n_rm ? removes[i] : adds[i - n_rm];
        if (i < n_rm)
            daveExternalSenderProposeRemove(dg.ext, dg.epoch, (uint32_t)dg.leaf[p], &prop, &n);
        else if (p == DG_CONSOLE)
            daveExternalSenderProposeAdd(dg.ext, dg.epoch, dg.kp, dg.kp_len, &prop, &n);
        else {
            dg_peer_new(p);
            daveSessionGetMarshalledKeyPackage(dg.s[p], &kp, &k);
            daveExternalSenderProposeAdd(dg.ext, dg.epoch, kp, k, &prop, &n);
            daveFree(kp);
        }
        assert(prop && n);
        for (int q = 0; q < DG_PEERS; q++) {
            if (q == DG_CONSOLE) {
                if ((dg.leaf[q] >= 0 || deaf) && !(hide_first && i == 0))
                    dg.con->server(27, prop, n);
                continue;
            }
            int leaving = 0;
            for (int r = 0; r < n_rm; r++)
                leaving |= removes[r] == q;
            if (leaving || (dg.leaf[q] < 0 && q != by))
                continue;
            uint8_t *o = NULL;
            size_t ol = 0;
            daveSessionProcessProposals(dg.s[q], prop, n, dg.ids, DG_PEERS, &o, &ol);
            if (q == by && ol) {
                daveFree(out);
                out = o, out_len = ol;
            } else
                daveFree(o);
        }
        daveFree(prop);
    }
    if (by == DG_CONSOLE) {
        out = malloc(dg.out_len);
        assert(out && dg.out);
        memcpy(out, dg.out, out_len = dg.out_len);
    }
    assert(out && out_len);
    if (n_add)
        daveExternalSenderSplitCommitWelcome(dg.ext, out, out_len, &commit, &commit_len, &welcome, &welcome_len);
    else
        commit = out, commit_len = out_len;
    dg.commit_bytes = (int)commit_len;
    dg.tid++;
    dg_clear();
    dg.failures = 0;
    for (int r = 0; r < n_rm; r++) {
        dg.slot[dg.leaf[removes[r]]] = -1;
        dg.leaf[removes[r]] = -1;
    }
    for (int q = 0; q < DG_PEERS; q++) {
        if (q == DG_CONSOLE) {
            if (dg.leaf[q] >= 0 || deaf)
                dg_console_frame(29, commit, commit_len);
            continue;
        }
        if (dg.leaf[q] < 0 && q != by)
            continue;
        DAVECommitResultHandle r = daveSessionProcessCommit(dg.s[q], commit, commit_len);
        const int failed = !r || daveCommitResultIsFailed(r);
        bad += failed;
        if (r)
            daveCommitResultDestroy(r);
    }
    if (dg.leaf[by] < 0) { // the first member's own pending group
        dg.leaf[by] = 0;
        dg.slot[0] = by;
    }
    for (int i = 0; i < n_add; i++) { // MLS: the leftmost free leaf
        int l = 0;
        while (dg.slot[l] >= 0)
            l++;
        assert(l < DG_LEAVES);
        dg.slot[l] = adds[i];
        dg.leaf[adds[i]] = l;
        if (adds[i] == DG_CONSOLE) {
            dg_console_frame(30, welcome, welcome_len);
            continue;
        }
        DAVEWelcomeResultHandle w = daveSessionProcessWelcome(dg.s[adds[i]], welcome, welcome_len, dg.ids, DG_PEERS);
        assert(w);
        daveWelcomeResultDestroy(w);
    }
    dg.epoch++;
    if (commit != out)
        daveFree(commit);
    daveFree(welcome);
    if (by == DG_CONSOLE)
        free(out);
    else
        daveFree(out);
    return bad;
}

static void dg_add(int p, int by) { assert(dg_change(NULL, 0, &p, 1, by, 0, 0) == 0); }
static void dg_remove(int p, int by) { assert(dg_change(&p, 1, NULL, 0, by, 0, 0) == 0); }

static int dg_same_epoch(DAVESessionHandle a, DAVESessionHandle b)
{
    uint8_t *x = NULL, *y = NULL;
    size_t n = 0, m = 0;
    daveSessionGetLastEpochAuthenticator(a, &x, &n);
    daveSessionGetLastEpochAuthenticator(b, &y, &m);
    const int same = n && n == m && !memcmp(x, y, n);
    daveFree(x);
    daveFree(y);
    return same;
}

// The console is in the epoch of peer 1, with its keys.
static int dg_console_in(void) { return dg.con->ready() && dg_same_epoch(dg.con->session(), dg.s[1]); }

// The console log's sequence (deliverables-23 core.prev.log, 17803 to 18075): a welcome into a leaf somebody
// left, two adds without an UpdatePath, then a removal committed from the other half of the tree. The console
// is an unmerged leaf: the UpdatePath is encrypted to its own leaf, not to a node key it was never given.
static void dg_first_path_after_welcome(void)
{
    for (int p = 2; p <= 6; p++)
        dg_add(p, 1); // peer 1 is leaf 0, peer 6 is leaf 5
    dg_remove(4, 1); // leaf 3 is free under a node that has a key
    dg_add(DG_CONSOLE, 1);
    assert(dg.leaf[DG_CONSOLE] == 3 && dg_console_in());
    dg_add(7, 1);
    printf("add after the welcome: op 29 with %d bytes, console sent [%s]\n", dg.commit_bytes, dg.sent);
    dg_add(8, 1);
    assert(dg_console_in());
    dg_remove(6, 5);
    printf("the first UpdatePath after the welcome: op 29 with %d bytes, console sent [%s], in the group: %s\n",
           dg.commit_bytes, dg.sent, dg_console_in() ? "yes" : "NO");
    fflush(stdout);
    assert(!strcmp(dg.sent, "23 ") && dg_console_in());
}

// A commit libdave cannot follow whatever its version: it cites a proposal the console never got (the
// optional mlspp must_resolve opens). op 31, a reset and a new key package; what the others do meanwhile
// (op 27 and op 29 of a group we are not in) changes nothing; the welcome brings the keys back.
static void dg_refused_then_readded(void)
{
    const int adds[2] = {9, 10};
    assert(dg_change(NULL, 0, adds, 2, 1, 1, 0) == 0);
    printf("a commit citing a proposal we never got: console sent [%s], in the group: %s\n", dg.sent,
           dg_console_in() ? "yes" : "no");
    fflush(stdout);
    assert(!strcmp(dg.sent, "31 26 ") && !dg.con->ready());

    const int me = DG_CONSOLE;
    assert(dg_change(&me, 1, NULL, 0, 1, 0, 1) == 0);
    printf("the others' op 27 and op 29 while we wait: console sent [%s]\n", dg.sent);
    fflush(stdout);
    assert(!dg.sent[0] && !dg.con->ready());
    dg_add(DG_CONSOLE, 1);
    printf("the welcome: console sent [%s], in the group: %s\n", dg.sent, dg_console_in() ? "yes" : "NO");
    fflush(stdout);
    assert(!strcmp(dg.sent, "23 ") && dg_console_in());
    dg_remove(9, 5);
    assert(dg_console_in());
}

// People come and go at random, any member commits (the console too). Nobody may lose the group.
static int dg_random(int steps, unsigned seed)
{
    int lost = 0, paths = 0;
    char first[200] = "";
    srand(seed);
    for (int i = 0; i < steps; i++) {
        int in[DG_PEERS], n = 0, out[DG_PEERS], m = 0;
        for (int p = 0; p < DG_PEERS; p++)
            if (dg.leaf[p] >= 0)
                in[n++] = p;
            else
                out[m++] = p;
        const int leave = m == 0 || (n > 3 && rand() % 2);
        int by = in[rand() % n];
        if (leave) {
            int p = in[rand() % n];
            if (p == by || p == DG_CONSOLE || p == 1) // the console and peer 1 stay: keys are compared
                continue;
            paths++;
            lost += dg_change(&p, 1, NULL, 0, by, 0, 0);
        } else {
            int p = out[rand() % m];
            lost += dg_change(NULL, 0, &p, 1, by, 0, 0);
        }
        if (dg.failures && !first[0])
            snprintf(first, sizeof first, "%s", dg.reason);
        int apart = 0;
        for (int p = 1; p < DG_PEERS; p++)
            apart += dg.leaf[p] >= 0 && !dg_same_epoch(dg.s[p], dg.s[1]);
        lost += !dg_console_in();
        if (lost || apart) {
            printf("random call, seed %u: lost the group at step %d (%d UpdatePaths): %d members, %d apart%s%s\n",
                   seed, i, paths, n, apart, first[0] ? ", " : "", first);
            return -1;
        }
    }
    return paths;
}

static void dg_stop(void)
{
    for (int p = 0; p < DG_PEERS; p++)
        if (dg.s[p])
            daveSessionDestroy(dg.s[p]);
    daveExternalSenderDestroy(dg.ext);
    free(dg.kp);
    free(dg.out);
    dg.kp = dg.out = NULL; // the console may go on sending
}

static void dg_all(const dg_console *con, uint64_t id, const char *user, void (*key_package)(void))
{
    daveSetLogSinkCallback(dg_quiet);
    dg_start(con, id, user);
    key_package(); // after op 4
    dg_peer_new(1);
    dg_first_path_after_welcome();
    dg_refused_then_readded();
    int paths = 0;
    const char *e = getenv("DAVE_COMMIT_SEEDS"); // 8 take a minute
    const unsigned seeds = e ? (unsigned)atoi(e) : 1;
    for (unsigned seed = 1; seed <= seeds; seed++) {
        const int n = dg_random(150, seed);
        fflush(stdout);
        assert(n > 0);
        paths += n;
    }
    printf("random calls: %u steps, %d UpdatePaths, every member followed every commit\n", seeds * 150, paths);
    dg_stop();
}
