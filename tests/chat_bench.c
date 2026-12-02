// SPDX-License-Identifier: AGPL-3.0-or-later
// Times the core's passes over the account tree on a synthetic big account: 60 servers, one with
// `members` people in voice (default 250) and the rest with 1500, 150 friends. Only chat.h's public
// calls that older revisions have too, so the same file times them for the before/after.
//   chat-bench [members]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cJSON.h>

#include "chat.h"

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

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

static void add_id(cJSON *o, const char *key, int kind, int n)
{
    char id[32];
    snprintf(id, sizeof id, "1%02d4000000%09d", kind, n);
    if (key)
        cJSON_AddStringToObject(o, key, id);
    else
        cJSON_AddItemToArray(o, cJSON_CreateString(id));
}

static cJSON *user(int n)
{
    cJSON *u = cJSON_CreateObject();
    char name[32];
    add_id(u, "id", 1, n);
    snprintf(name, sizeof name, "synthetic%d", n);
    cJSON_AddStringToObject(u, "username", name);
    cJSON_AddStringToObject(u, "global_name", name);
    cJSON_AddStringToObject(u, "avatar", "0123456789abcdef0123456789abcdef");
    return u;
}

int main(int argc, char **argv)
{
    enum { SERVERS = 60, FRIENDS = 150, ELSEWHERE = 1500 };
    const int members = argc > 1 ? atoi(argv[1]) : 250;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "session_id", "s");
    cJSON_AddItemToObject(d, "user", user(999999));
    cJSON *users = cJSON_AddArrayToObject(d, "users"), *rel = cJSON_AddArrayToObject(d, "relationships");
    cJSON *guilds = cJSON_AddArrayToObject(d, "guilds"), *dms = cJSON_AddArrayToObject(d, "private_channels");
    for (int i = 0; i < FRIENDS; i++) {
        cJSON_AddItemToArray(users, user(i));
        cJSON *r = cJSON_CreateObject();
        add_id(r, "id", 1, i);
        cJSON_AddNumberToObject(r, "type", 1);
        cJSON_AddItemToArray(rel, r);
        if (i < 100) {
            cJSON *c = cJSON_CreateObject();
            add_id(c, "id", 6, i);
            cJSON_AddNumberToObject(c, "type", 1);
            add_id(cJSON_AddArrayToObject(c, "recipient_ids"), NULL, 1, i);
            cJSON_AddItemToArray(dms, c);
        }
    }
    cJSON *sup = cJSON_CreateObject(), *sg = cJSON_AddArrayToObject(sup, "guilds");
    cJSON *merged = cJSON_AddArrayToObject(sup, "merged_members");
    int next = 1000;
    for (int g = 0; g < SERVERS; g++) {
        const int rooms = g ? 10 : 25, people = g ? ELSEWHERE / (SERVERS - 1) : members;
        cJSON *og = cJSON_CreateObject(), *ch = cJSON_CreateArray(), *os = cJSON_CreateObject();
        add_id(og, "id", 2, g);
        cJSON_AddStringToObject(og, "name", "Server");
        for (int c = 0; c < rooms + (g ? 20 : 120); c++) {
            cJSON *oc = cJSON_CreateObject();
            add_id(oc, "id", 5, g * 1000 + c);
            cJSON_AddNumberToObject(oc, "type", c < rooms ? 2 : 0);
            cJSON_AddStringToObject(oc, "name", "channel");
            cJSON_AddItemToArray(ch, oc);
        }
        cJSON_AddItemToObject(og, "channels", ch);
        cJSON_AddItemToArray(guilds, og);
        add_id(os, "id", 2, g);
        cJSON *vs = cJSON_AddArrayToObject(os, "voice_states"), *mm = cJSON_CreateArray();
        for (int p = 0; p < people; p++) {
            cJSON *st = cJSON_CreateObject(), *m = cJSON_CreateObject();
            add_id(st, "user_id", 1, next + p);
            add_id(st, "channel_id", 5, g * 1000 + p % rooms);
            cJSON_AddItemToArray(vs, st);
            cJSON_AddItemToObject(m, "user", user(next + p));
            cJSON_AddItemToArray(mm, m);
        }
        cJSON_AddItemToArray(merged, mm);
        cJSON_AddItemToArray(sg, os);
        next += people;
    }
    chat_dispatch("READY", d);
    double t = now_ms();
    chat_dispatch("READY_SUPPLEMENTAL", sup);
    printf("members=%d, %d more in voice elsewhere\n", members, ELSEWHERE);
    printf("  sign-in, voice states and members   %8.3f ms\n", now_ms() - t);
    t = now_ms();
    char *json = chat_tree_json(); // the first one prunes
    printf("  /api/chat with the minute's prune   %8.3f ms (%zu KB)\n", now_ms() - t, strlen(json) / 1024);
    free(json);
    t = now_ms();
    for (int i = 0; i < 20; i++)
        free(chat_tree_json());
    printf("  /api/chat                           %8.3f ms\n", (now_ms() - t) / 20);
    static ovl_lists lists;
    char big[32];
    snprintf(big, sizeof big, "1%02d4000000%09d", 2, 0);
    t = now_ms();
    for (int i = 0; i < 50; i++)
        chat_lists_snapshot(big, &lists);
    printf("  the panel's lists (5 a second)      %8.3f ms\n", (now_ms() - t) / 50);
    t = now_ms();
    for (int i = 0; i < 200; i++) {
        cJSON *st = cJSON_CreateObject();
        add_id(st, "user_id", 1, 1000 + i % members);
        add_id(st, "guild_id", 2, 0);
        add_id(st, "channel_id", 5, (i * 7) % 25);
        chat_dispatch("VOICE_STATE_UPDATE", st);
        cJSON_Delete(st);
    }
    printf("  a voice state event                 %8.3f ms\n", (now_ms() - t) / 200);
    t = now_ms();
    for (int i = 0; i < 20; i++)
        cJSON_Delete(chat_voice_member_requests());
    printf("  a resolver round, everyone known    %8.3f ms\n", (now_ms() - t) / 20);
    cJSON_Delete(d);
    cJSON_Delete(sup);
    return 0;
}
