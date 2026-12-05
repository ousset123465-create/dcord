// SPDX-License-Identifier: AGPL-3.0-or-later
// The core data behind the app's server rail, friends list and call actions:
//   - user_audio.c: per-user volume 0..200 % and "mute for me", the gain the mixer applies,
//     persistence;
//   - guild_folders.c: PreloadedUserSettings.guild_folders out of base64 protobuf;
//   - chat.c: READY relationships (friends, requests in/out), folders from user_settings_proto
//     and the legacy JSON, RELATIONSHIP_ADD/REMOVE, presence activity types and custom status,
//     USER_SETTINGS_PROTO_UPDATE (partial and full), and empty voice channels kept with their
//     position and category.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cJSON.h>

#include "chat.h"
#include "guild_folders.h"
#include "overlay_lists.h"
#include "user_audio.h"
#include "utf8_safe.h"

// main.c's, which this test does not link (as tests/gateway.c).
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

// ---- a tiny protobuf writer for fixtures ----
typedef struct {
    uint8_t b[4096];
    size_t n;
} buf;

static void put_byte(buf *o, uint8_t v)
{
    assert(o->n < sizeof o->b);
    o->b[o->n++] = v;
}
static void put_varint(buf *o, uint64_t v)
{
    while (v >= 0x80) {
        put_byte(o, (uint8_t)(v | 0x80));
        v >>= 7;
    }
    put_byte(o, (uint8_t)v);
}
static void put_key(buf *o, unsigned field, unsigned wire)
{
    put_varint(o, (uint64_t)field << 3 | wire);
}
static void put_bytes(buf *o, unsigned field, const void *p, size_t n)
{
    put_key(o, field, 2);
    put_varint(o, n);
    for (size_t i = 0; i < n; i++)
        put_byte(o, ((const uint8_t *)p)[i]);
}
static void put_fixed64_raw(buf *o, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        put_byte(o, (uint8_t)(v >> (8 * i)));
}
static void put_packed_fixed64(buf *o, unsigned field, const uint64_t *v, int n)
{
    buf inner = {0};
    for (int i = 0; i < n; i++)
        put_fixed64_raw(&inner, v[i]);
    put_bytes(o, field, inner.b, inner.n);
}
static void put_wrapped_varint(buf *o, unsigned field, uint64_t v)
{
    buf inner = {0};
    put_key(&inner, 1, 0);
    put_varint(&inner, v);
    put_bytes(o, field, inner.b, inner.n);
}
static void put_wrapped_string(buf *o, unsigned field, const char *s)
{
    buf inner = {0};
    put_bytes(&inner, 1, s, strlen(s));
    put_bytes(o, field, inner.b, inner.n);
}

static char *base64(const uint8_t *p, size_t n)
{
    static const char *abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc(n * 4 / 3 + 8), *o = out;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        *o++ = abc[v >> 18 & 63];
        *o++ = abc[v >> 12 & 63];
        *o++ = i + 1 < n ? abc[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? abc[v & 63] : '=';
    }
    *o = 0;
    return out;
}

// PreloadedUserSettings with an unrelated field, then guild_folders: a named, coloured folder
// of 111 and 222, a lone server 333, and the legacy guild_positions.
static char *settings_b64(int with_folders, uint64_t lone)
{
    buf folder = {0}, lone_folder = {0}, folders = {0}, top = {0};
    const uint64_t pair[] = {111, 222}, positions[] = {333, 111, 222};
    put_packed_fixed64(&folder, 1, pair, 2);
    put_wrapped_varint(&folder, 2, 4242);
    put_wrapped_string(&folder, 3, "Games");
    put_wrapped_varint(&folder, 4, 0x33aa55);
    put_key(&lone_folder, 1, 1); // unpacked fixed64: also valid protobuf
    put_fixed64_raw(&lone_folder, lone);
    put_bytes(&folders, 1, lone_folder.b, lone_folder.n);
    put_bytes(&folders, 1, folder.b, folder.n);
    put_packed_fixed64(&folders, 2, positions, 3);
    put_key(&top, 3, 0); // some other setting (a varint)
    put_varint(&top, 1);
    if (with_folders)
        put_bytes(&top, 14, folders.b, folders.n);
    put_bytes(&top, 21, "x", 1); // and another after it
    return base64(top.b, top.n);
}

static void test_user_audio(void)
{
    char dir[] = "/tmp/core-data-XXXXXX";
    assert(mkdtemp(dir));
    ua_init(dir);
    int v, m;
    ua_get("1001", &v, &m);
    assert(v == 100 && m == 0 && ua_gain_q8("1001") == 256);
    assert(ua_set("1001", 150, -1) == 0);
    ua_get("1001", &v, &m);
    assert(v == 150 && m == 0 && ua_gain_q8("1001") == 384);
    assert(ua_set("1001", -1, 1) == 0); // mute keeps the volume
    ua_get("1001", &v, &m);
    assert(v == 150 && m == 1 && ua_gain_q8("1001") == 0);
    assert(ua_set("2002", 200, 0) == 0 && ua_gain_q8("2002") == 512);
    assert(ua_set("3003", 0, 0) == 0 && ua_gain_q8("3003") == 0);
    // Bad input is refused and changes nothing.
    assert(ua_set("12ab", 50, 0) == -1 && ua_set("", 50, 0) == -1 && ua_set(NULL, 50, 0) == -1);
    assert(ua_set("1001", 201, -1) == -1 && ua_set("1001", -2, -1) == -1 && ua_set("1001", -1, 2) == -1);
    ua_entry list[8];
    assert(ua_list(list, 8) == 3);
    // Kept across a restart.
    ua_init(dir);
    assert(ua_list(list, 8) == 3);
    ua_get("1001", &v, &m);
    assert(v == 150 && m == 1);
    // Back at the defaults: dropped (and from the file).
    assert(ua_set("1001", 100, 0) == 0 && ua_list(list, 8) == 2);
    ua_init(dir);
    assert(ua_list(list, 8) == 2);
    ua_clear();
    assert(ua_list(list, 8) == 0);
    char file[64];
    snprintf(file, sizeof file, "%s/user_audio", dir);
    unlink(file);
    rmdir(dir);
    ua_init(NULL);

    // The mix: 100 % is a plain add, 200 % doubles, 50 % halves, 0 adds nothing.
    int32_t acc[4] = {0};
    const int16_t pcm[4] = {1000, -1000, 32767, -32768};
    ua_mix_add(acc, pcm, 4, 256);
    assert(acc[0] == 1000 && acc[1] == -1000 && acc[2] == 32767 && acc[3] == -32768);
    memset(acc, 0, sizeof acc);
    ua_mix_add(acc, pcm, 4, 512);
    assert(acc[0] == 2000 && acc[2] == 65534 && acc[3] == -65536);
    memset(acc, 0, sizeof acc);
    ua_mix_add(acc, pcm, 4, 128);
    assert(acc[0] == 500 && acc[1] == -500);
    memset(acc, 0, sizeof acc);
    ua_mix_add(acc, pcm, 4, 0);
    assert(acc[0] == 0 && acc[3] == 0);
    puts("user audio: defaults, 0-200 % gain, mute for me keeps the volume, bad input refused, saved and reloaded, "
         "defaults dropped, mix at 0/50/100/200 % passed");
}

// ovl38, the console report "mute A, then mute B: A is unmuted again", on the core's side: the overlay's two
// commands as the core reads them (overlay.c user_audio_command: ovl_parse_user_value, then ua_set), one per
// person. Each person keeps their own record: B's mute, B's unmute and A's volume never touch the other, and
// dropping a record in the middle of the table (back at the defaults: the last entry moves into its place)
// keeps everyone else's values.
static void apply(const char *command)
{
    char user[24];
    int value = -1;
    const int mute = strncmp(command, "umute ", 6) == 0;
    assert(mute || strncmp(command, "uvol ", 5) == 0);
    assert(ovl_parse_user_value(command + (mute ? 6 : 5), user, sizeof user, &value, mute ? 1 : UA_VOLUME_MAX));
    assert(ua_set(user, mute ? -1 : value, mute ? value : -1) == 0);
}

static void test_user_audio_per_person(void)
{
    ua_init(NULL);
    int v, m;
    apply("umute 1001 1"); // A
    apply("umute 2002 1"); // B
    ua_get("1001", &v, &m);
    printf("core: mute A then B: A muted=%d B muted=", m);
    assert(m == 1 && ua_gain_q8("1001") == 0);
    ua_get("2002", &v, &m);
    printf("%d\n", m);
    assert(m == 1 && ua_gain_q8("2002") == 0);
    apply("uvol 3003 150");             // C
    apply("uvol 1001 50");              // A's volume: A stays muted, B untouched
    ua_get("1001", &v, &m);
    assert(v == 50 && m == 1);
    ua_get("2002", &v, &m);
    assert(v == 100 && m == 1);
    apply("umute 2002 0"); // B back at the defaults: dropped from the middle, C moves into its place
    ua_entry list[8];
    assert(ua_list(list, 8) == 2);
    ua_get("1001", &v, &m);
    assert(v == 50 && m == 1);
    ua_get("2002", &v, &m);
    assert(v == 100 && m == 0 && ua_gain_q8("2002") == 256);
    ua_get("3003", &v, &m);
    assert(v == 150 && m == 0);
    apply("umute 2002 1"); // B again: A and C unchanged
    ua_get("1001", &v, &m);
    assert(v == 50 && m == 1);
    ua_get("3003", &v, &m);
    assert(v == 150 && m == 0);
    ua_clear();
    puts("user audio per person: mute A then B keeps both, A's volume and B's unmute leave the others, "
         "a record dropped mid-table keeps the rest passed");
}

static void test_folders(void)
{
    gf_settings *s = malloc(sizeof *s);
    char *b64 = settings_b64(1, 333);
    assert(gf_parse_base64(b64, s) == 1);
    assert(s->nfolders == 2);
    assert(!s->folders[0].has_id && s->folders[0].count == 1 && strcmp(s->guilds[0], "333") == 0);
    const gf_folder *f = &s->folders[1];
    assert(f->has_id && f->id == 4242 && f->has_name && strcmp(f->name, "Games") == 0);
    assert(f->has_color && f->color == 0x33aa55 && f->count == 2);
    assert(strcmp(s->guilds[f->first], "111") == 0 && strcmp(s->guilds[f->first + 1], "222") == 0);
    assert(s->npositions == 3 && strcmp(s->positions[0], "333") == 0);
    cJSON *j = gf_json(s);
    char *text = cJSON_PrintUnformatted(j);
    assert(strstr(text, "{\"id\":null,\"name\":null,\"color\":null,\"guilds\":[\"333\"]}"));
    assert(strstr(text, "{\"id\":\"4242\",\"name\":\"Games\",\"color\":3385941,\"guilds\":[\"111\",\"222\"]}"));
    free(text);
    cJSON_Delete(j);
    free(b64);
    // A message without guild_folders (a partial update about something else): 0.
    b64 = settings_b64(0, 333);
    assert(gf_parse_base64(b64, s) == 0);
    free(b64);
    // Malformed: a bad base64 character, a length past the end, a group wire type.
    assert(gf_parse_base64("AA*A", s) == -1);
    const uint8_t past[] = {0x72, 0x10, 0x01};      // field 14, length 16, one byte
    const uint8_t group[] = {0x0b};                 // field 1, wire 3
    const uint8_t packed_odd[] = {0x72, 0x04, 0x0a, 0x02, 0x0a, 0x01}; // folder ids not a multiple of 8
    assert(gf_parse(past, sizeof past, s) == -1 && gf_parse(group, sizeof group, s) == -1);
    assert(gf_parse(packed_odd, sizeof packed_odd, s) == -1);
    // base64 without padding and URL-safe letters decode too.
    uint8_t out[8];
    assert(gf_base64("_-8", out, sizeof out) == 2 && out[0] == 0xff && out[1] == 0xef);
    free(s);
    puts("guild folders: lone servers and named/coloured folders in order, legacy positions, partial update, "
         "malformed input refused, base64 variants passed");
}

// The tree as the app gets it.
static cJSON *tree_now(void)
{
    char *s = chat_tree_json();
    assert(s);
    cJSON *t = cJSON_Parse(s);
    free(s);
    assert(t);
    return t;
}

static int has_id(cJSON *array, const char *id)
{
    cJSON *v;
    cJSON_ArrayForEach(v, array)
        if (cJSON_IsString(v) && strcmp(v->valuestring, id) == 0)
            return 1;
    return 0;
}

static cJSON *parse(const char *json)
{
    cJSON *d = cJSON_Parse(json);
    assert(d);
    return d;
}

static void dispatch(const char *type, const char *json)
{
    cJSON *d = parse(json);
    chat_dispatch(type, d);
    cJSON_Delete(d);
}

static void test_chat(void)
{
    char *proto = settings_b64(1, 900);
    char ready[4096];
    snprintf(ready, sizeof ready,
             "{\"user\":{\"id\":\"1\",\"username\":\"me\"},"
             "\"users\":[{\"id\":\"10\",\"username\":\"ana\"},{\"id\":\"11\",\"username\":\"ben\"},"
             "{\"id\":\"12\",\"username\":\"cy\"}],"
             "\"relationships\":[{\"id\":\"10\",\"type\":1},{\"id\":\"11\",\"type\":3},{\"id\":\"12\",\"type\":4},"
             "{\"id\":\"13\",\"type\":2}],"
             "\"user_settings_proto\":\"%s\","
             "\"guilds\":[{\"id\":\"900\",\"owner_id\":\"1\",\"name\":\"Night\",\"roles\":[],"
             "\"channels\":["
             "{\"id\":\"50\",\"type\":4,\"name\":\"Voice\",\"position\":1},"
             "{\"id\":\"51\",\"type\":2,\"name\":\"Empty room\",\"position\":3,\"parent_id\":\"50\",\"user_limit\":4},"
             "{\"id\":\"52\",\"type\":2,\"name\":\"Busy room\",\"position\":2,\"parent_id\":\"50\"},"
             "{\"id\":\"53\",\"type\":0,\"name\":\"general\",\"position\":0}],"
             "\"voice_states\":[{\"user_id\":\"10\",\"channel_id\":\"52\"}]}],"
             "\"private_channels\":[]}",
             proto);
    free(proto);
    dispatch("READY", ready);
    cJSON *t = tree_now();
    assert(has_id(cJSON_GetObjectItem(t, "friends"), "10") && !has_id(cJSON_GetObjectItem(t, "friends"), "13"));
    assert(has_id(cJSON_GetObjectItem(t, "requests_in"), "11"));
    assert(has_id(cJSON_GetObjectItem(t, "requests_out"), "12"));
    cJSON *folders = cJSON_GetObjectItem(t, "folders");
    assert(cJSON_GetArraySize(folders) == 2);
    assert(has_id(cJSON_GetObjectItem(cJSON_GetArrayItem(folders, 0), "guilds"), "900"));
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(folders, 1), "name")), "Games") == 0);
    // Both voice channels are in rooms, the empty one too, with position, category and limit.
    cJSON *rooms = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(t, "guilds"), 0), "rooms"), *r;
    int seen = 0;
    cJSON_ArrayForEach(r, rooms)
    {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(r, "id"));
        if (strcmp(id, "51") == 0) {
            seen++;
            assert(cJSON_GetObjectItem(r, "position")->valueint == 3);
            assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "parent_id")), "50") == 0);
            assert(cJSON_GetObjectItem(r, "user_limit")->valueint == 4);
        }
        seen += strcmp(id, "52") == 0;
    }
    assert(seen == 2);
    cJSON_Delete(t);
    // The participant data the overlay panel reads: ana (a friend) in Busy room, at 50 % and
    // muted for this console only.
    assert(ua_set("10", 50, 1) == 0);
    chat_person people[4];
    char call[64];
    assert(chat_call_people("52", call, sizeof call, people, 4) == 1 && strcmp(call, "Busy room") == 0);
    assert(strcmp(people[0].id, "10") == 0 && people[0].volume == 50 && people[0].local_mute == 1);
    assert(people[0].is_friend == 1 && people[0].request_out == 0);
    ua_clear();
    // ovl35: a stable call order. Two join after ana; then each mutes, unmutes, turns a camera on:
    // nobody moves. Only a leave takes a row out (the others keep their order) and a join adds one last.
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"20\",\"guild_id\":\"900\",\"channel_id\":\"52\",\"self_mute\":false}");
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"21\",\"guild_id\":\"900\",\"channel_id\":\"52\",\"self_mute\":false}");
    for (int round = 0; round < 6; round++) {
        const char *who = round % 3 == 0 ? "10" : round % 3 == 1 ? "20" : "21";
        char ev[200];
        snprintf(ev, sizeof ev, "{\"user_id\":\"%s\",\"guild_id\":\"900\",\"channel_id\":\"52\",\"self_mute\":%s,\"self_video\":%s}",
                 who, round & 1 ? "true" : "false", round > 3 ? "true" : "false");
        dispatch("VOICE_STATE_UPDATE", ev);
        assert(chat_call_people("52", call, sizeof call, people, 4) == 3);
        assert(!strcmp(people[0].id, "10") && !strcmp(people[1].id, "20") && !strcmp(people[2].id, "21"));
    }
    // The last states were kept, in place: 20 camera on and unmuted (round 4), 21 camera on and muted (round 5).
    assert(people[1].cam == 1 && people[1].muted == 0 && people[2].cam == 1 && people[2].muted == 1);
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"20\",\"guild_id\":\"900\",\"channel_id\":null}");
    assert(chat_call_people("52", call, sizeof call, people, 4) == 2 && !strcmp(people[0].id, "10") && !strcmp(people[1].id, "21"));
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"20\",\"guild_id\":\"900\",\"channel_id\":\"52\"}");
    assert(chat_call_people("52", call, sizeof call, people, 4) == 3 && !strcmp(people[2].id, "20"));
    // Moving to another channel takes the old state out (never two states of one user).
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"20\",\"guild_id\":\"900\",\"channel_id\":\"51\"}");
    assert(chat_call_people("52", call, sizeof call, people, 4) == 2);
    assert(chat_call_people("51", call, sizeof call, people, 4) == 1 && !strcmp(people[0].id, "20"));
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"20\",\"guild_id\":\"900\",\"channel_id\":null}");
    dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"21\",\"guild_id\":\"900\",\"channel_id\":null}");
    // ovl38, console report "the call list shows 8 while the call has 15": the core publishes everyone. 20
    // people in channel 52 (ana and 19 who join after her) -> chat_call_people -> K records as overlay.c's
    // lists_tick builds them -> lists.bin -> the panel's decoder: 20 K records, in the order they joined.
    {
        static chat_person crowd[OVL_MAX_CALL];
        static ovl_lists out, in;
        for (int i = 1; i < 20; i++) {
            char ev[160];
            snprintf(ev, sizeof ev, "{\"user_id\":\"%d\",\"guild_id\":\"900\",\"channel_id\":\"52\"}", 3000 + i);
            dispatch("VOICE_STATE_UPDATE", ev);
        }
        const int n = chat_call_people("52", call, sizeof call, crowd, OVL_MAX_CALL);
        memset(&out, 0, sizeof out);
        snprintf(out.status, sizeof out.status, "ok");
        for (int i = 0; i < n; i++) { // overlay.c lists_tick, the K part
            ovl_caller *k = &out.k[out.nk++];
            snprintf(k->user, sizeof k->user, "%.23s", crowd[i].id);
            snprintf(k->name, sizeof k->name, "%.47s", crowd[i].name);
            snprintf(k->flags, sizeof k->flags, "%c", crowd[i].deaf ? 'd' : crowd[i].muted ? 'm' : '-');
            k->volume = crowd[i].volume;
            k->muted = crowd[i].local_mute;
        }
        static char feed[OVL_LISTS_MAX];
        const int len = ovl_lists_encode(feed, sizeof feed, &out);
        assert(len > 0 && ovl_lists_decode(feed, &in));
        printf("ovl38 call of 20: chat_call_people=%d, K records encoded=%d, decoded=%d (%d bytes)\n", n, out.nk, in.nk, len);
        assert(n == 20 && in.nk == 20 && !strcmp(in.k[0].user, "10"));
        for (int i = 1; i < 20; i++) {
            char id[16];
            snprintf(id, sizeof id, "%d", 3000 + i);
            assert(!strcmp(in.k[i].user, id) && in.k[i].volume == 100 && !in.k[i].muted);
        }
        for (int i = 1; i < 20; i++) {
            char ev[160];
            snprintf(ev, sizeof ev, "{\"user_id\":\"%d\",\"guild_id\":\"900\",\"channel_id\":null}", 3000 + i);
            dispatch("VOICE_STATE_UPDATE", ev);
        }
        assert(chat_call_people("52", call, sizeof call, crowd, OVL_MAX_CALL) == 1);
    }
    // ovl35, the Voice tab: every voice channel of the server, the empty one too, in Discord's order,
    // and one U record a person (with their mute state) for the panel's expanded rows.
    {
        static ovl_lists lists;
        dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"12\",\"guild_id\":\"900\",\"channel_id\":\"52\",\"self_deaf\":true,\"self_stream\":true}");
        assert(chat_lists_snapshot("900", &lists) == 1 && !strcmp(lists.guild, "900"));
        assert(lists.nv == 2 && !strcmp(lists.v[0].id, "52") && !strcmp(lists.v[1].id, "51"));
        assert(lists.v[0].users == 2 && lists.v[1].users == 0 && lists.v[1].limit == 4 && !lists.v[1].who[0]);
        assert(!strcmp(lists.v[1].name, "Empty room"));
        assert(lists.nm == 2 && !strcmp(lists.m[0].channel, "52") && !strcmp(lists.m[0].user, "10") && !strcmp(lists.m[0].name, "ana"));
        assert(!strcmp(lists.m[0].flags, "m") && /* muted in the order test above */ !strcmp(lists.m[1].user, "12") && !strcmp(lists.m[1].flags, "dL"));
        static char feed[OVL_LISTS_MAX];
        static ovl_lists back;
        assert(ovl_lists_encode(feed, sizeof feed, &lists) > 0 && ovl_lists_decode(feed, &back));
        assert(back.nv == 2 && back.nm == 2 && strstr(feed, "V\t51\t0\t4\t") && strstr(feed, "U\t52\t12\tdL\tcy\n"));
        dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"12\",\"guild_id\":\"900\",\"channel_id\":null}");
    }
    // ovl35, item 5: server and channel names with accents and other scripts, sent raw (as Discord
    // does) or as \u escapes (a surrogate pair for the emoji), keep every byte up to lists.bin; a
    // 100-character name (Discord's limit) is cut on a character, never inside one.
    {
        static char ev[4096], longname[512];
        longname[0] = 0;
        for (int i = 0; i < 100; i++)
            strcat(longname, "\xce\xa9"); // 100 x Omega: 200 bytes
        snprintf(ev, sizeof ev,
                 "{\"id\":\"950\",\"owner_id\":\"1\",\"name\":\"Caf\\u00e9 \\ud83c\\udfae \xe6\x97\xa5\xe6\x9c\xac\",\"roles\":[],"
                 "\"channels\":[{\"id\":\"951\",\"type\":2,\"name\":\"\xd0\x93\xd0\xbe\xd0\xbb\xd0\xbe\xd1\x81 \xc3\xa9t\xc3\xa9\",\"position\":0}],"
                 "\"voice_states\":[]}");
        dispatch("GUILD_CREATE", ev);
        snprintf(ev, sizeof ev,
                 "{\"id\":\"960\",\"owner_id\":\"1\",\"name\":\"%s\",\"roles\":[],\"channels\":[{\"id\":\"961\",\"type\":2,"
                 "\"name\":\"%s\",\"position\":0}],\"voice_states\":[]}", longname, longname);
        dispatch("GUILD_CREATE", ev);
        static ovl_lists lists, back;
        static char feed[OVL_LISTS_MAX];
        assert(chat_lists_snapshot("950", &lists) == 1 && lists.nv == 1);
        const char *want = "Caf\xc3\xa9 \xf0\x9f\x8e\xae \xe6\x97\xa5\xe6\x9c\xac";
        int g950 = -1, g960 = -1;
        for (int i = 0; i < lists.ng; i++) {
            if (!strcmp(lists.g[i].id, "950"))
                g950 = i;
            if (!strcmp(lists.g[i].id, "960"))
                g960 = i;
        }
        assert(g950 >= 0 && g960 >= 0 && !strcmp(lists.g[g950].name, want));
        assert(!strcmp(lists.v[0].name, "\xd0\x93\xd0\xbe\xd0\xbb\xd0\xbe\xd1\x81 \xc3\xa9t\xc3\xa9"));
        assert(ovl_lists_encode(feed, sizeof feed, &lists) > 0 && utf8_valid(feed) && ovl_lists_decode(feed, &back));
        assert(!strcmp(back.g[g950].name, want) && !strcmp(back.v[0].name, lists.v[0].name));
        // The long one: char[64] in the snapshot cut it inside an Omega; lists.bin carries 24 whole ones.
        assert(!utf8_valid(lists.g[g960].name) && strlen(lists.g[g960].name) == 63);
        assert(utf8_valid(back.g[g960].name) && strlen(back.g[g960].name) == 48 && !strncmp(back.g[g960].name, longname, 48));
        assert(chat_lists_snapshot("960", &lists) == 1 && ovl_lists_encode(feed, sizeof feed, &lists) > 0 && utf8_valid(feed));
        chat_place place;
        assert(chat_place_of("961", &place) && !strncmp(place.server, longname, 62) && strlen(place.server) == 63); // the cut the chat feed gets
        dispatch("GUILD_DELETE", "{\"id\":\"950\"}");
        dispatch("GUILD_DELETE", "{\"id\":\"960\"}");
    }
    // ovl37: a server with 230 voice channels (listed in reverse position order): the first
    // OVL_MAX_CHANNELS (200) in Discord's order are kept, and the header counts all 230.
    {
        static char ev[65536];
        int at = snprintf(ev, sizeof ev, "{\"id\":\"970\",\"owner_id\":\"1\",\"name\":\"Huge\",\"roles\":[],\"channels\":[");
        for (int i = 229; i >= 0; i--)
            at += snprintf(ev + at, sizeof ev - (size_t)at, "%s{\"id\":\"%d\",\"type\":2,\"name\":\"Hall %03d\",\"position\":%d}",
                           i == 229 ? "" : ",", 971000 + i, i, i);
        snprintf(ev + at, sizeof ev - (size_t)at, "],\"voice_states\":[]}");
        dispatch("GUILD_CREATE", ev);
        static ovl_lists lists, back;
        static char feed[OVL_LISTS_MAX];
        assert(chat_lists_snapshot("970", &lists) == 1 && lists.voice_total == 230 && lists.nv == OVL_MAX_CHANNELS);
        for (int i = 0; i < OVL_MAX_CHANNELS; i++) {
            char name[16];
            snprintf(name, sizeof name, "Hall %03d", i);
            assert(!strcmp(lists.v[i].name, name)); // positions 0..199, in order
        }
        assert(ovl_lists_encode(feed, sizeof feed, &lists) > 0 && ovl_lists_decode(feed, &back));
        assert(back.nv == OVL_MAX_CHANNELS && back.voice_total == 230 && !strcmp(back.v[199].name, "Hall 199"));
        dispatch("GUILD_DELETE", "{\"id\":\"970\"}");
    }

    // Our request is accepted: friends now. Ben's request is withdrawn.
    dispatch("RELATIONSHIP_ADD", "{\"id\":\"12\",\"type\":1,\"user\":{\"id\":\"12\",\"username\":\"cy\"}}");
    dispatch("RELATIONSHIP_REMOVE", "{\"id\":\"11\",\"type\":3}");
    dispatch("RELATIONSHIP_ADD", "{\"id\":\"14\",\"type\":4,\"user\":{\"id\":\"14\",\"username\":\"dee\"}}");
    t = tree_now();
    assert(has_id(cJSON_GetObjectItem(t, "friends"), "12") && !has_id(cJSON_GetObjectItem(t, "requests_out"), "12"));
    assert(!has_id(cJSON_GetObjectItem(t, "requests_in"), "11"));
    assert(has_id(cJSON_GetObjectItem(t, "requests_out"), "14"));
    assert(cJSON_GetObjectItem(cJSON_GetObjectItem(t, "users"), "14")); // the name resolves
    cJSON_Delete(t);

    // Presence: the custom status and the listening activity with its details.
    dispatch("PRESENCE_UPDATE",
             "{\"user\":{\"id\":\"10\"},\"status\":\"dnd\",\"activities\":["
             "{\"type\":4,\"name\":\"Custom Status\",\"state\":\"brb dinner\"},"
             "{\"type\":2,\"name\":\"Spotify\",\"details\":\"Some Song\"},{\"type\":0,\"name\":\"Later game\"}]}");
    t = tree_now();
    cJSON *p = cJSON_GetObjectItem(cJSON_GetObjectItem(t, "presence"), "10");
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p, "status")), "dnd") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p, "custom")), "brb dinner") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p, "activity")), "Spotify") == 0);
    assert(cJSON_GetObjectItem(p, "activity_type")->valueint == 2);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p, "activity_details")), "Some Song") == 0);
    cJSON_Delete(t);

    // ovl35, the overlay's friends: every friend, online and recently messaged first (newest DM
    // first), then the other online ones, then offline, each in Discord's order; and the friends in
    // voice, a channel this account cannot see too (named only by its server).
    {
        dispatch("RELATIONSHIP_ADD", "{\"id\":\"15\",\"type\":1,\"user\":{\"id\":\"15\",\"username\":\"eve\"}}");
        dispatch("RELATIONSHIP_ADD", "{\"id\":\"16\",\"type\":1,\"user\":{\"id\":\"16\",\"username\":\"fay\"}}");
        dispatch("RELATIONSHIP_ADD", "{\"id\":\"17\",\"type\":1,\"user\":{\"id\":\"17\",\"username\":\"gus\"}}");
        dispatch("PRESENCE_UPDATE", "{\"user\":{\"id\":\"15\"},\"status\":\"online\",\"activities\":[{\"type\":0,\"name\":\"Hades\"}]}");
        dispatch("PRESENCE_UPDATE", "{\"user\":{\"id\":\"16\"},\"status\":\"idle\",\"activities\":[]}");
        const long long now_ms = (long long)time(NULL) * 1000;
        char ev[300];
        const long long ago[3] = {86400000LL, 30LL * 86400000, 7200000LL}; // eve 1 day, fay 30 days, ana 2 hours
        const char *who[3] = {"15", "16", "10"};
        for (int i = 0; i < 3; i++) {
            snprintf(ev, sizeof ev, "{\"id\":\"%d\",\"type\":1,\"last_message_id\":\"%llu\",\"recipients\":[{\"id\":\"%s\"}]}", 700 + i,
                     (unsigned long long)(now_ms - ago[i] - 1420070400000LL) << 22, who[i]);
            dispatch("CHANNEL_CREATE", ev);
        }
        dispatch("CALL_CREATE", "{\"channel_id\":\"701\",\"ringing\":[]}");
        dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"15\",\"guild_id\":\"900\",\"channel_id\":\"58\"}"); // not one of ours
        static ovl_lists lists;
        assert(chat_lists_snapshot("900", &lists) == 1);
        assert(lists.friends == 5 && lists.np == 5);
        const char *order[5] = {"10", "15", "16", "12", "17"};
        for (int i = 0; i < 5; i++)
            assert(!strcmp(lists.p[i].user, order[i]));
        assert(lists.p[0].status == 'd' && !strcmp(lists.p[0].flags, "rv") && !strcmp(lists.p[0].dm, "702"));
        assert(!strcmp(lists.p[0].activity, "Listening to Spotify: Some Song") && !strcmp(lists.p[0].custom, "brb dinner"));
        assert(lists.p[1].status == 'o' && !strcmp(lists.p[1].flags, "rv") && !strcmp(lists.p[1].activity, "Playing Hades"));
        assert(lists.p[2].status == 'i' && !strcmp(lists.p[2].flags, "c") && !strcmp(lists.p[2].dm, "701"));
        assert(lists.p[3].status == 'f' && !lists.p[3].dm[0] && !strcmp(lists.p[3].name, "cy") && lists.p[4].status == 'f');
        int hidden = -1, seen = -1;
        for (int i = 0; i < lists.nf; i++) {
            if (!strcmp(lists.f[i].user, "15"))
                hidden = i;
            if (!strcmp(lists.f[i].user, "10"))
                seen = i;
        }
        assert(hidden >= 0 && lists.f[hidden].kind == 'h' && !lists.f[hidden].channel[0] && !strcmp(lists.f[hidden].guild, "900"));
        assert(!strcmp(lists.f[hidden].where, "Night \xc2\xb7 In a voice channel") && !lists.f[hidden].chan_name[0]);
        assert(seen >= 0 && lists.f[seen].kind == 'g' && !strcmp(lists.f[seen].channel, "52") &&
               !strcmp(lists.f[seen].where, "Night \xc2\xb7 Busy room") && !strcmp(lists.f[seen].chan_name, "Busy room"));
        static char feed[OVL_LISTS_MAX];
        static ovl_lists back;
        assert(ovl_lists_encode(feed, sizeof feed, &lists) > 0 && ovl_lists_decode(feed, &back) && !strstr(feed, "\t58\t"));
        assert(back.np == 5 && back.friends == 5 && back.f[hidden].kind == 'h');
        dispatch("VOICE_STATE_UPDATE", "{\"user_id\":\"15\",\"guild_id\":\"900\",\"channel_id\":null}");
        // The Friends tab's chat and call: the one-to-one DM of a friend, none for one without.
        char dm[24];
        assert(chat_dm_channel("15", dm, sizeof dm) && !strcmp(dm, "700") && chat_dm_channel("10", dm, sizeof dm) && !strcmp(dm, "702"));
        assert(!chat_dm_channel("17", dm, sizeof dm) && !chat_dm_channel(NULL, dm, sizeof dm) && !chat_dm_channel("15", dm, 3));
        assert(chat_call_active("701") && !chat_call_active("700"));
    }

    // A settings update about something else keeps the folders; one with folders replaces them.
    const long before = chat_tree_version();
    char upd[2048];
    char *other = settings_b64(0, 0);
    snprintf(upd, sizeof upd, "{\"settings\":{\"type\":1,\"proto\":\"%s\"},\"partial\":true}", other);
    free(other);
    dispatch("USER_SETTINGS_PROTO_UPDATE", upd);
    assert(chat_tree_version() == before); // nothing changed: no new version for the app
    t = tree_now();
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(t, "folders")) == 2);
    cJSON_Delete(t);
    char *moved = settings_b64(1, 777);
    snprintf(upd, sizeof upd, "{\"settings\":{\"type\":1,\"proto\":\"%s\"},\"partial\":true}", moved);
    free(moved);
    dispatch("USER_SETTINGS_PROTO_UPDATE", upd);
    assert(chat_tree_version() > before);
    t = tree_now();
    assert(has_id(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(t, "folders"), 0), "guilds"), "777"));
    cJSON_Delete(t);

    // A gateway without proto settings: the JSON guild_folders.
    dispatch("READY", "{\"user\":{\"id\":\"1\"},\"relationships\":[],\"guilds\":[],\"private_channels\":[],"
                      "\"user_settings\":{\"guild_folders\":[{\"id\":null,\"guild_ids\":[\"5\"]},"
                      "{\"id\":99,\"name\":\"Work\",\"color\":255,\"guild_ids\":[\"6\",\"7\"]}]}}");
    t = tree_now();
    folders = cJSON_GetObjectItem(t, "folders");
    assert(cJSON_GetArraySize(folders) == 2);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(folders, 1), "id")), "99") == 0);
    assert(has_id(cJSON_GetObjectItem(cJSON_GetArrayItem(folders, 1), "guilds"), "7"));
    cJSON_Delete(t);
    puts("chat data: friends/requests from READY and RELATIONSHIP_ADD/REMOVE, folders from user_settings_proto and "
         "JSON, partial settings updates, presence custom status + activity type, empty voice channels kept, call people with local volume/mute and friend state passed");
}

int main(void)
{
    test_user_audio();
    test_user_audio_per_person();
    test_folders();
    test_chat();
    return 0;
}
