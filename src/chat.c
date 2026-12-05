#include "chat.h"
#include "guild_folders.h"
#include "id_set.h"
#include "user_audio.h"
#include "json_num.h"
#include "log.h"
#include "notify.h"
#include "prefs.h"

#include <pthread.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EVENT_RING 256

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t event_ready = PTHREAD_COND_INITIALIZER; // a new event, for long polls
static char token[256];
// The live account, served whole by /api/chat:
//   me, guilds[] (text channels with last_message_id, voice rooms), dms[],
//   users{id: user}, friends[ids], presence{id: {status, activity}},
//   voice{channel_id: [states]}, reads{channel_id: {last_read, mentions}},
//   calls{channel_id: {ringing[ids], message_id}} (DM calls in progress or ringing)
static cJSON *tree;
// Bumped on every change to tree (/api/chat?v= answers 304 while it holds), seeded from the
// clock at READY so a restarted core never repeats a number the app holds.
static long tree_version;
static time_t pruned; // when users was last cut down to the people still referenced
static char *events[EVENT_RING];
static long next_event; // sequence number of the next event

// Member resolution (chat_voice_member_requests), all under lock.
#define CHAT_MEMBER_BATCH 100       // Discord's cap of user_ids per op 8
#define CHAT_MEMBER_INFLIGHT CHAT_MEMBERS_INFLIGHT_MAX // op 8 requests not answered yet, at most
#define CHAT_MEMBER_PAUSE_MS 1000   // between rounds
#define CHAT_MEMBER_TIMEOUT_MS 10000 // an unanswered request gives its place back after this
#define CHAT_MEMBER_PER_MIN 40      // op 8 a minute at most: the gateway takes 120 sends in all
#define CHAT_WANT_MAX 64            // ids on screen the app names at once
#define CHAT_WANT_PANEL 100         // ... and the in-game panel's Voice tab
#define CHAT_MEMBER_ASKED_MAX 4096  // ids asked for this session
#define CHAT_MEMBER_GUILDS 128      // servers with counters
typedef struct {
    char guild[24];
    int requested, resolved, missing;
    int64_t first_ms, last_ms; // monotonic: the first ask, the latest answer
} member_stat;
static char asked[CHAT_MEMBER_ASKED_MAX][24];
static int n_asked;
static member_stat member_stats[CHAT_MEMBER_GUILDS];
static int n_member_stats;
static char focus_guild[24]; // the server the app shows: only its people are asked for
static int members_wanted;   // a round of op 8 is due
static int64_t members_round_ms;
// Who is on screen in focus_guild, as the app last said (chat_focus_members); want_listed 0: an app
// that names nobody, so the whole server is asked for.
static char want[CHAT_WANT_MAX][24];
static int n_want, want_listed;
static char want_panel[CHAT_WANT_PANEL][24]; // whose names the in-game panel would print
static char want_panel_guild[24];
static int n_want_panel;
// Requests sent and not answered yet, oldest first.
static struct {
    char guild[24];
    int64_t sent_ms;
} inflight[CHAT_MEMBER_INFLIGHT];
static int n_inflight, inflight_peak;
static int64_t minute_ms; // the start of the minute member_minute counts
static int member_minute;
static int64_t mono_ms(void);
static void asked_reset(void);
static void want_members_if_unknown(cJSON *state);
static void members_answered(cJSON *d);

void chat_set_token(const char *t)
{
    pthread_mutex_lock(&lock);
    snprintf(token, sizeof token, "%s", t);
    pthread_mutex_unlock(&lock);
}

void chat_reset(void)
{
    pthread_mutex_lock(&lock);
    cJSON_Delete(tree);
    tree = NULL;
    token[0] = 0;
    pthread_mutex_unlock(&lock);
}

void chat_token(char *out, size_t cap)
{
    pthread_mutex_lock(&lock); // chat_reset clears it from the main thread
    snprintf(out, cap, "%s", token);
    pthread_mutex_unlock(&lock);
}

static void copy(cJSON *dst, cJSON *src, const char *key)
{
    cJSON *v = cJSON_GetObjectItem(src, key);
    cJSON_AddItemToObject(dst, key, v ? cJSON_Duplicate(v, 1) : cJSON_CreateNull());
}

static const char *str(cJSON *o, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItem(o, key));
}

static cJSON *trim_user(cJSON *u)
{
    cJSON *o = cJSON_CreateObject();
    copy(o, u, "id");
    copy(o, u, "username");
    copy(o, u, "global_name");
    copy(o, u, "avatar");
    return o;
}

// Adds or refreshes a user in tree.users (lock held).
static void remember_user(cJSON *u)
{
    const char *id = str(u, "id");
    cJSON *users = cJSON_GetObjectItem(tree, "users");
    if (!id || !users)
        return;
    cJSON_DeleteItemFromObject(users, id);
    cJSON_AddItemToObject(users, id, trim_user(u));
}

static void set_presence(const char *user_id, const char *status, cJSON *activities)
{
    cJSON *presence = cJSON_GetObjectItem(tree, "presence");
    if (!user_id || !presence)
        return;
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "status", status ? status : "offline");
    // What the friends list shows under a name, as the official clients do: the custom status
    // (type 4: its "state" text, else its emoji name) and the first other activity with its type
    // (0 playing, 1 streaming, 2 listening, 3 watching, 5 competing) and, for listening/watching,
    // its details ("Song title"). "activity" stays the plain name for older apps.
    cJSON *a;
    int have = 0;
    cJSON_ArrayForEach(a, activities)
    {
        const int type = (int)json_int(a, "type", 0);
        if (type == 4) {
            const char *state = str(a, "state");
            const char *emoji = str(cJSON_GetObjectItem(a, "emoji"), "name");
            if (!cJSON_GetObjectItem(p, "custom") && ((state && *state) || (emoji && *emoji)))
                cJSON_AddStringToObject(p, "custom", state && *state ? state : emoji);
        } else if (!have && str(a, "name")) {
            have = 1;
            cJSON_AddStringToObject(p, "activity", str(a, "name"));
            cJSON_AddNumberToObject(p, "activity_type", type);
            if (str(a, "details") && *str(a, "details"))
                cJSON_AddStringToObject(p, "activity_details", str(a, "details"));
        }
    }
    cJSON_DeleteItemFromObject(presence, user_id);
    cJSON_AddItemToObject(presence, user_id, p);
}

// Moves a user's voice state to channel_id (NULL: left voice). Lock held.
static void set_voice(cJSON *state)
{
    cJSON *voice = cJSON_GetObjectItem(tree, "voice");
    const char *user_id = str(state, "user_id");
    if (!voice || !user_id)
        return;
    const char *channel = str(state, "channel_id");
    // A new state in the same channel (mute, deafen, camera, Go Live) replaces the old one where it
    // is: the call's order is the order people joined in, and nothing but a join or a leave moves a
    // row (the app's call grid and the overlay's people follow it; ovl35).
    cJSON *list, *kept = NULL, *kept_list = NULL;
    cJSON_ArrayForEach(list, voice)
    {
        for (cJSON *st = list->child, *next; st; st = next) // by the links: an index walks the list each time
        {
            next = st->next;
            const char *uid = str(st, "user_id");
            if (!uid || strcmp(uid, user_id) != 0)
                continue;
            if (!kept && channel && list->string && strcmp(list->string, channel) == 0) {
                kept = st;
                kept_list = list;
            } else
                cJSON_Delete(cJSON_DetachItemViaPointer(list, st));
        }
    }
    cJSON *member = cJSON_GetObjectItem(state, "member");
    if (member && cJSON_GetObjectItem(member, "user"))
        remember_user(cJSON_GetObjectItem(member, "user"));
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    if (me && strcmp(me, user_id) == 0)
    {
        cJSON_DeleteItemFromObject(tree, "my_voice");
        cJSON_AddItemToObject(tree, "my_voice", channel ? cJSON_CreateString(channel) : cJSON_CreateNull());
    }
    if (!channel)
        return;
    list = cJSON_GetObjectItem(voice, channel);
    if (!list)
        list = cJSON_AddArrayToObject(voice, channel);
    cJSON *s = cJSON_CreateObject();
    copy(s, state, "user_id");
    copy(s, state, "guild_id");
    copy(s, state, "self_mute");
    copy(s, state, "self_deaf");
    copy(s, state, "mute");
    copy(s, state, "deaf");
    copy(s, state, "self_stream"); // Go Live in this channel: the app's Active Now says "Live"
    copy(s, state, "self_video");  // camera on: the overlay's call view shows CAM
    if (kept && kept_list == list)
        cJSON_ReplaceItemViaPointer(list, kept, s); // frees the old state
    else {
        if (kept)
            cJSON_Delete(cJSON_DetachItemViaPointer(kept_list, kept)); // never two states of one user
        cJSON_AddItemToArray(list, s);
    }
}

// Lock held. Every user object a list of guild members carries (READY_SUPPLEMENTAL's
// merged_members, GUILD_CREATE's and GUILD_MEMBERS_CHUNK's members): voice states from
// READY_SUPPLEMENTAL carry no member of their own, so this is where the people already in a
// call when the session starts get their name and avatar hash.
static void remember_members(cJSON *members)
{
    cJSON *m;
    cJSON_ArrayForEach(m, members)
        if (cJSON_IsObject(cJSON_GetObjectItem(m, "user")))
            remember_user(cJSON_GetObjectItem(m, "user"));
}

// The text channel or DM with this id, wherever it lives. Lock held.
static cJSON *find_channel(const char *id)
{
    cJSON *g, *c;
    if (!id)
        return NULL;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
        cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, "channels"))
            if (str(c, "id") && strcmp(str(c, "id"), id) == 0)
                return c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "dms"))
        if (str(c, "id") && strcmp(str(c, "id"), id) == 0)
            return c;
    return NULL;
}

static cJSON *read_state(const char *channel_id)
{
    cJSON *reads = cJSON_GetObjectItem(tree, "reads");
    cJSON *r = cJSON_GetObjectItem(reads, channel_id);
    if (!r)
    {
        r = cJSON_AddObjectToObject(reads, channel_id);
        cJSON_AddNullToObject(r, "last_read");
        cJSON_AddNumberToObject(r, "mentions", 0);
    }
    return r;
}

static void set_string(cJSON *o, const char *key, const char *value)
{
    cJSON_DeleteItemFromObject(o, key);
    cJSON_AddItemToObject(o, key, value ? cJSON_CreateString(value) : cJSON_CreateNull());
}

// Discord permission bits used here.
#define PERM_ADMINISTRATOR (1ull << 3)
#define PERM_VIEW_CHANNEL (1ull << 10)
#define PERM_SEND_MESSAGES (1ull << 11)

static uint64_t perm_bits(cJSON *o, const char *key)
{
    const char *v = str(o, key); // permissions are decimal strings (64-bit)
    return v ? strtoull(v, NULL, 10) : 0;
}

static int has_role(cJSON *roles, const char *id)
{
    cJSON *r;
    cJSON_ArrayForEach(r, roles)
        if (cJSON_IsString(r) && strcmp(r->valuestring, id) == 0)
            return 1;
    return 0;
}

// The account's guild-wide permissions: @everyone plus its roles (Discord's
// documented order). my_roles is the member's role id list.
static uint64_t guild_permissions(cJSON *g, const char *me, cJSON *my_roles)
{
    const char *gid = str(g, "id");
    cJSON *props = cJSON_GetObjectItem(g, "properties");
    const char *owner = str(props ? props : g, "owner_id");
    if (me && owner && strcmp(me, owner) == 0)
        return ~0ull;
    uint64_t p = 0;
    cJSON *r;
    cJSON_ArrayForEach(r, cJSON_GetObjectItem(g, "roles"))
    {
        const char *id = str(r, "id");
        if (id && gid && (strcmp(id, gid) == 0 || has_role(my_roles, id)))
            p |= perm_bits(r, "permissions");
    }
    return (p & PERM_ADMINISTRATOR) ? ~0ull : p;
}

// Channel overwrites on top: @everyone, then all roles together, then the member.
static uint64_t channel_permissions(uint64_t base, cJSON *c, const char *gid, const char *me, cJSON *my_roles)
{
    if (base == ~0ull)
        return base;
    uint64_t allow = 0, deny = 0;
    cJSON *o;
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(c, "permission_overwrites"))
        if (gid && str(o, "id") && strcmp(str(o, "id"), gid) == 0)
            base = (base & ~perm_bits(o, "deny")) | perm_bits(o, "allow");
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(c, "permission_overwrites"))
    {
        const char *id = str(o, "id");
        int type = (int)json_int(o, "type", 0);
        if (id && type == 0 && strcmp(id, gid ? gid : "") != 0 && has_role(my_roles, id)) {
            allow |= perm_bits(o, "allow");
            deny |= perm_bits(o, "deny");
        }
    }
    base = (base & ~deny) | allow;
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(c, "permission_overwrites"))
    {
        const char *id = str(o, "id");
        int type = (int)json_int(o, "type", 0);
        if (id && me && type == 1 && strcmp(id, me) == 0)
            base = (base & ~perm_bits(o, "deny")) | perm_bits(o, "allow");
    }
    return base;
}

// The member's roles in guild index i: merged_members runs parallel to guilds.
static cJSON *my_roles_in(cJSON *d, int i, const char *me)
{
    cJSON *m, *members = cJSON_GetArrayItem(cJSON_GetObjectItem(d, "merged_members"), i);
    cJSON_ArrayForEach(m, members)
        if (me && str(m, "user_id") && strcmp(str(m, "user_id"), me) == 0)
            return cJSON_GetObjectItem(m, "roles");
    return NULL;
}

// Adds (or replaces) one guild channel in og, if this account can see it:
// text-like ones under "channels" (with can_send), voice and stage under "rooms".
static void put_channel(cJSON *og, cJSON *c)
{
    const char *id = str(c, "id");
    const char *lists[] = {"channels", "rooms"};
    for (int l = 0; l < 2; l++) {
        cJSON *list = cJSON_GetObjectItem(og, lists[l]), *e;
        int i = 0;
        cJSON_ArrayForEach(e, list)
        {
            if (id && str(e, "id") && strcmp(str(e, "id"), id) == 0) {
                cJSON_DeleteItemFromArray(list, i);
                break;
            }
            ++i;
        }
    }
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    const uint64_t base = perm_bits(og, "_base");
    const uint64_t perms = channel_permissions(base, c, str(og, "id"), me, cJSON_GetObjectItem(og, "_my_roles"));
    int type = (int)json_int(c, "type", 0);
    // ponytail: categories are kept regardless; their children carry their own overwrites.
    if (type != 4 && !(perms & PERM_VIEW_CHANNEL))
        return; // hidden from this account, as in the official client
    cJSON *oc = cJSON_CreateObject();
    copy(oc, c, "id");
    copy(oc, c, "name");
    copy(oc, c, "type");
    copy(oc, c, "position");
    copy(oc, c, "parent_id");
    if (type == 2 || type == 13) { // voice and stage; the in-game overlay's Voice tab shows the limit
        copy(oc, c, "user_limit");
        copy(oc, c, "bitrate");
        cJSON_AddItemToArray(cJSON_GetObjectItem(og, "rooms"), oc);
    }
    else if (type == 0 || type == 4 || type == 5) // text, category, announcement
    {
        copy(oc, c, "topic");
        copy(oc, c, "last_message_id");
        cJSON_AddBoolToObject(oc, "can_send", (perms & PERM_SEND_MESSAGES) != 0);
        cJSON_AddItemToArray(cJSON_GetObjectItem(og, "channels"), oc);
    }
    else
        cJSON_Delete(oc);
}

static cJSON *guild_of(const char *id)
{
    cJSON *g;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
        if (id && str(g, "id") && strcmp(str(g, "id"), id) == 0)
            return g;
    return NULL;
}

// A guild's own emoji or stickers, trimmed: {id, name, animated, available} or
// {id, name, format_type, available}. Lock held.
static void put_emojis(cJSON *og, cJSON *src, const char *key)
{
    cJSON *list = cJSON_CreateArray(), *e;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(src, key))
    {
        cJSON *o = cJSON_CreateObject();
        copy(o, e, "id");
        copy(o, e, "name");
        copy(o, e, strcmp(key, "emojis") == 0 ? "animated" : "format_type");
        copy(o, e, "available");
        cJSON_AddItemToArray(list, o);
    }
    cJSON_DeleteItemFromObject(og, key);
    cJSON_AddItemToObject(og, key, list);
}

// One guild as the tree keeps it: visible channels (with can_send), rooms,
// and its voice states recorded. my_roles: the account's role ids there.
static cJSON *guild_tree(cJSON *g, const char *me, cJSON *my_roles)
{
    cJSON *c;
    const uint64_t base = guild_permissions(g, me, my_roles);
    cJSON *og = cJSON_CreateObject(), *props = cJSON_GetObjectItem(g, "properties");
    copy(og, g, "id");
    copy(og, props ? props : g, "name");
    copy(og, props ? props : g, "icon");
    copy(og, props ? props : g, "banner");
    copy(og, props ? props : g, "splash");
    copy(og, g, "member_count");
    copy(og, props ? props : g, "default_message_notifications"); // 0 all messages, 1 mentions
    put_emojis(og, cJSON_GetObjectItem(g, "emojis") ? g : props, "emojis");
    put_emojis(og, cJSON_GetObjectItem(g, "stickers") ? g : props, "stickers");
    cJSON_AddArrayToObject(og, "channels");
    cJSON_AddArrayToObject(og, "rooms");
    // Role names by id, so <@&id> in a message reads as the role.
    cJSON *names = cJSON_AddObjectToObject(og, "roles"), *role;
    cJSON_ArrayForEach(role, cJSON_GetObjectItem(g, "roles"))
        if (str(role, "id") && str(role, "name"))
            cJSON_AddStringToObject(names, str(role, "id"), str(role, "name"));
    // Kept for channel events later (CHANNEL_CREATE/UPDATE need the same inputs).
    char base_text[24];
    snprintf(base_text, sizeof base_text, "%llu", (unsigned long long)base);
    cJSON_AddStringToObject(og, "_base", base_text);
    cJSON_AddItemToObject(og, "_my_roles", my_roles ? cJSON_Duplicate(my_roles, 1) : cJSON_CreateArray());
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, "channels"))
        put_channel(og, c);
    cJSON *vs;
    cJSON_ArrayForEach(vs, cJSON_GetObjectItem(g, "voice_states"))
    {
        if (!cJSON_GetObjectItem(vs, "guild_id"))
            cJSON_AddItemToObject(vs, "guild_id", cJSON_Duplicate(cJSON_GetObjectItem(g, "id"), 1));
        set_voice(vs);
    }
    return og;
}

// GUILD_CREATE (joined or created a server) and GUILD_DELETE (left it).
static void guild_changed(cJSON *d, int created)
{
    cJSON *guilds = cJSON_GetObjectItem(tree, "guilds"), *g;
    const char *id = str(d, "id");
    int i = 0;
    cJSON_ArrayForEach(g, guilds)
    {
        if (id && str(g, "id") && strcmp(str(g, "id"), id) == 0)
        {
            cJSON_DeleteItemFromArray(guilds, i);
            break;
        }
        ++i;
    }
    if (!created || cJSON_IsTrue(cJSON_GetObjectItem(d, "unavailable")))
        return;
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    cJSON *my_roles = NULL, *m;
    remember_members(cJSON_GetObjectItem(d, "members"));
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "members"))
        if (me && str(cJSON_GetObjectItem(m, "user"), "id") && strcmp(str(cJSON_GetObjectItem(m, "user"), "id"), me) == 0)
            my_roles = cJSON_GetObjectItem(m, "roles");
    cJSON_AddItemToArray(guilds, guild_tree(d, me, my_roles));
}

// ---- friends and requests (READY relationships, RELATIONSHIP_ADD/UPDATE/REMOVE) ----------------
// Lock held. Drops id from an array of id strings.
static void unlist(cJSON *array, const char *id)
{
    for (int i = cJSON_GetArraySize(array) - 1; i >= 0; i--) {
        cJSON *v = cJSON_GetArrayItem(array, i);
        if (cJSON_IsString(v) && strcmp(v->valuestring, id) == 0)
            cJSON_DeleteItemFromArray(array, i);
    }
}

// Lock held. One relationship {id, type, user?}: 1 friend, 3 request to us, 4 our request
// (2 blocked and 5/6 implicit ones are not listed). removed: RELATIONSHIP_REMOVE.
static void set_relationship(cJSON *r, int removed)
{
    const char *id = str(r, "id");
    if (!id)
        id = str(cJSON_GetObjectItem(r, "user"), "id");
    if (!id)
        id = str(r, "user_id");
    if (!id)
        return;
    if (cJSON_GetObjectItem(r, "user"))
        remember_user(cJSON_GetObjectItem(r, "user"));
    const char *lists[] = {"friends", "requests_in", "requests_out"};
    for (int i = 0; i < 3; i++)
        unlist(cJSON_GetObjectItem(tree, lists[i]), id);
    if (removed)
        return;
    const int type = (int)json_int(r, "type", 0);
    const char *to = type == 1 ? "friends" : type == 3 ? "requests_in" : type == 4 ? "requests_out" : NULL;
    if (to && cJSON_GetObjectItem(tree, to))
        cJSON_AddItemToArray(cJSON_GetObjectItem(tree, to), cJSON_CreateString(id));
}

// ---- the server list's order and folders (guild_folders.h) -------------------------------------
// Lock held. Replaces tree.folders / tree.guild_positions.
static void put_folders(cJSON *folders, cJSON *positions)
{
    cJSON_DeleteItemFromObject(tree, "folders");
    cJSON_DeleteItemFromObject(tree, "guild_positions");
    cJSON_AddItemToObject(tree, "folders", folders ? folders : cJSON_CreateArray());
    cJSON_AddItemToObject(tree, "guild_positions", positions ? positions : cJSON_CreateArray());
}

// From user_settings_proto (READY) or a USER_SETTINGS_PROTO_UPDATE's proto. Returns 1 when it
// held guild_folders (a partial update about other settings leaves the folders as they are).
static int put_folders_proto(const char *b64)
{
    if (!b64)
        return 0;
    gf_settings *s = malloc(sizeof *s);
    if (!s)
        return 0;
    const int r = gf_parse_base64(b64, s);
    if (r == 1) {
        cJSON *o = gf_json(s);
        put_folders(cJSON_DetachItemFromObject(o, "folders"), cJSON_DetachItemFromObject(o, "positions"));
        cJSON_Delete(o);
    } else if (r < 0)
        LOG("chat: user_settings_proto did not decode; the server list keeps its order");
    free(s);
    return r == 1;
}

// The JSON user_settings.guild_folders of a gateway without the proto settings:
// [{id: number|null, name, color, guild_ids: ["..."]}].
static void put_folders_json(cJSON *list)
{
    if (!cJSON_IsArray(list))
        return;
    cJSON *folders = cJSON_CreateArray(), *f, *g;
    cJSON_ArrayForEach(f, list)
    {
        cJSON *of = cJSON_CreateObject();
        cJSON *id = cJSON_GetObjectItem(f, "id");
        char text[32];
        if (cJSON_IsNumber(id)) {
            snprintf(text, sizeof text, "%.0f", id->valuedouble);
            cJSON_AddStringToObject(of, "id", text);
        } else if (cJSON_IsString(id))
            cJSON_AddStringToObject(of, "id", id->valuestring);
        else
            cJSON_AddNullToObject(of, "id");
        copy(of, f, "name");
        copy(of, f, "color");
        cJSON *guilds = cJSON_AddArrayToObject(of, "guilds");
        cJSON_ArrayForEach(g, cJSON_GetObjectItem(f, "guild_ids"))
            if (cJSON_IsString(g))
                cJSON_AddItemToArray(guilds, cJSON_CreateString(g->valuestring));
        cJSON_AddItemToArray(folders, of);
    }
    put_folders(folders, NULL);
}

static void put_notify(cJSON *e);

static void load_ready(cJSON *d)
{
    cJSON *t = cJSON_CreateObject(), *g, *c;
    tree = t; // remember_user and friends write here; the lock is held by the caller
    cJSON_AddItemToObject(t, "me", trim_user(cJSON_GetObjectItem(d, "user")));
    copy(cJSON_GetObjectItem(t, "me"), cJSON_GetObjectItem(d, "user"), "premium_type"); // Nitro: emoji from anywhere
    cJSON_AddObjectToObject(t, "users");
    cJSON_AddObjectToObject(t, "presence");
    cJSON_AddObjectToObject(t, "voice");
    cJSON_AddObjectToObject(t, "reads");
    cJSON_AddObjectToObject(t, "calls");
    cJSON_AddNullToObject(t, "my_voice");
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(d, "users"))
        remember_user(c);
    remember_user(cJSON_GetObjectItem(d, "user"));

    cJSON *guilds = cJSON_AddArrayToObject(t, "guilds");
    const char *me = str(cJSON_GetObjectItem(d, "user"), "id");
    int gi = -1;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(d, "guilds"))
    {
        ++gi; // merged_members follows READY's guild order, unavailable ones included
        if (cJSON_IsTrue(cJSON_GetObjectItem(g, "unavailable")))
            continue; // only an id; GUILD_CREATE brings it when it is back
        cJSON_AddItemToArray(guilds, guild_tree(g, me, my_roles_in(d, gi, me)));
    }

    cJSON *dms = cJSON_AddArrayToObject(t, "dms");
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(d, "private_channels"))
    {
        cJSON *oc = cJSON_CreateObject();
        copy(oc, c, "id");
        copy(oc, c, "type");
        copy(oc, c, "last_message_id");
        copy(oc, c, "recipient_ids");
        copy(oc, c, "name"); // group DMs only
        cJSON_AddItemToArray(dms, oc);
    }

    cJSON_AddArrayToObject(t, "friends");
    cJSON_AddArrayToObject(t, "requests_in");  // friend requests to us (type 3)
    cJSON_AddArrayToObject(t, "requests_out"); // ours, not answered yet (type 4): "Request sent"
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(d, "relationships"))
        set_relationship(c, 0);

    // The server list's order and folders (guild_folders.h): user_settings_proto with this
    // core's capabilities, the JSON user_settings.guild_folders from an older gateway.
    put_folders_proto(str(d, "user_settings_proto"));
    if (!cJSON_GetObjectItem(t, "folders"))
        put_folders_json(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "user_settings"), "guild_folders"));

    // Discord's own notification settings: an object with entries (or, older, a bare list).
    cJSON_AddObjectToObject(t, "notify");
    cJSON *ugs = cJSON_GetObjectItem(d, "user_guild_settings");
    cJSON *entries = cJSON_IsArray(ugs) ? ugs : cJSON_GetObjectItem(ugs, "entries");
    cJSON_ArrayForEach(c, entries)
        put_notify(c);

    cJSON_ArrayForEach(c, cJSON_GetObjectItem(cJSON_GetObjectItem(d, "read_state"), "entries"))
    {
        const char *id = str(c, "id");
        if (!id)
            continue;
        cJSON *r = read_state(id);
        set_string(r, "last_read", str(c, "last_message_id"));
        cJSON_DeleteItemFromObject(r, "mentions");
        const int64_t count = json_int(c, "mention_count", 0);
        cJSON_AddNumberToObject(r, "mentions", count >= 0 && count <= INT_MAX ? (double)count : 0);
    }
}

static void load_supplemental(cJSON *d)
{
    cJSON *p, *g, *vs;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(cJSON_GetObjectItem(d, "merged_presences"), "friends"))
        set_presence(str(p, "user_id"), str(p, "status"), cJSON_GetObjectItem(p, "activities"));
    // The members behind the voice states below (one list per guild). Their voice states
    // carry only a user_id; without this the people already in a call at sign-in have no
    // user object, and every client draws them as a blank placeholder until they rejoin.
    cJSON *list;
    cJSON_ArrayForEach(list, cJSON_GetObjectItem(d, "merged_members"))
        remember_members(list);
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(d, "guilds"))
    {
        cJSON_ArrayForEach(vs, cJSON_GetObjectItem(g, "voice_states"))
        {
            if (!cJSON_GetObjectItem(vs, "guild_id"))
                cJSON_AddItemToObject(vs, "guild_id", cJSON_Duplicate(cJSON_GetObjectItem(g, "id"), 1));
            set_voice(vs);
        }
    }
}

// Adds e to the event ring and wakes the long polls. Lock held; e stays the caller's.
static void store_event(cJSON *e)
{
    cJSON_AddNumberToObject(e, "seq", (double)next_event);
    char *s = cJSON_PrintUnformatted(e);
    free(events[next_event % EVENT_RING]);
    events[next_event % EVENT_RING] = s;
    next_event++;
    pthread_cond_broadcast(&event_ready);
}

// The message's embeds as Discord sent them (link previews, GIFs, Instagram and other cards),
// as /api/messages history already carries them, so a live message draws the same card as a
// loaded one. Bounded for the event ring (EVENT_RING events kept as text): at most
// CHAT_EMBEDS_MAX embeds, and one larger than CHAT_EMBED_BYTES printed is cut down to the
// parts the app draws (chat_embed_keep). Both are logged, never dropped silently.
#define CHAT_EMBEDS_MAX 6
#define CHAT_EMBED_BYTES 8192
static const char *const chat_embed_keep[] = {"type", "url", "title", "provider", "author", "image",
                                              "thumbnail", "video", "color"};

static void copy_embeds(cJSON *e, cJSON *d)
{
    // None in d (a partial MESSAGE_UPDATE): no key, so the app keeps the cards it has.
    if (!cJSON_IsArray(cJSON_GetObjectItem(d, "embeds")))
        return;
    cJSON *embeds = cJSON_AddArrayToObject(e, "embeds"), *em;
    const char *id = str(d, "id") ? str(d, "id") : "?";
    int n = 0, total = cJSON_GetArraySize(cJSON_GetObjectItem(d, "embeds"));
    cJSON_ArrayForEach(em, cJSON_GetObjectItem(d, "embeds"))
    {
        if (n >= CHAT_EMBEDS_MAX) {
            LOG("[CHAT] message %s: %d embeds, kept the first %d", id, total, CHAT_EMBEDS_MAX);
            break;
        }
        if (!cJSON_IsObject(em))
            continue;
        char *s = cJSON_PrintUnformatted(em);
        size_t len = s ? strlen(s) : 0;
        free(s);
        cJSON *keep;
        if (len <= CHAT_EMBED_BYTES)
            keep = cJSON_Duplicate(em, 1);
        else {
            keep = cJSON_CreateObject();
            for (size_t k = 0; k < sizeof chat_embed_keep / sizeof *chat_embed_keep; k++) {
                cJSON *v = cJSON_GetObjectItem(em, chat_embed_keep[k]);
                if (v)
                    cJSON_AddItemToObject(keep, chat_embed_keep[k], cJSON_Duplicate(v, 1));
            }
            LOG("[CHAT] message %s: embed %d is %zu bytes, kept its title, site and pictures only", id, n, len);
        }
        cJSON_AddItemToArray(embeds, keep);
        n++;
    }
}

static void push_event(const char *type, cJSON *d)
{
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "t", type);
    copy(e, d, "id");
    copy(e, d, "channel_id");
    copy(e, d, "guild_id");
    if (strncmp(type, "MESSAGE_REACTION_", 17) == 0) {
        copy(e, d, "message_id");
        copy(e, d, "user_id");
        cJSON *em = cJSON_GetObjectItem(d, "emoji");
        cJSON *oe = cJSON_AddObjectToObject(e, "emoji");
        copy(oe, em, "name");
        copy(oe, em, "id");
    }
    else if (strcmp(type, "MESSAGE_DELETE") != 0)
    {
        copy(e, d, "content");
        copy(e, d, "timestamp");
        copy(e, d, "edited_timestamp");
        copy(e, d, "nonce");
        copy(e, d, "attachments");
        copy(e, d, "mentions");
        copy(e, d, "referenced_message");
        copy(e, d, "type");
        copy(e, d, "flags"); // 8192: a voice message (the app draws a player)
        copy(e, d, "sticker_items");
        if (cJSON_GetObjectItem(d, "notify")) { // MESSAGE_CREATE: worth a banner (message_created)
            copy(e, d, "notify");
            copy(e, d, "quiet");
        }
        copy(e, d, "reactions");
        copy(e, d, "message_snapshots");
        copy_embeds(e, d);
        cJSON *a = cJSON_GetObjectItem(d, "author");
        if (a)
            cJSON_AddItemToObject(e, "author", trim_user(a));
    }
    store_event(e);
    cJSON_Delete(e);
}

// CALL_CREATE / CALL_UPDATE / CALL_DELETE. The calls entry holds who is ringing; the
// event tells the app to look (the app's ring screen does not wait for a tree refresh).
static void ring_alert(cJSON *d);

static int has_ringing(cJSON *call, const char *me)
{
    cJSON *r;
    cJSON_ArrayForEach(r, cJSON_GetObjectItem(call, "ringing"))
        if (me && cJSON_IsString(r) && strcmp(r->valuestring, me) == 0)
            return 1;
    return 0;
}

static void call_changed(cJSON *d, int gone)
{
    const char *cid = str(d, "channel_id");
    if (!cid)
        return;
    cJSON *calls = cJSON_GetObjectItem(tree, "calls");
    // The caller is kept while the ring message is the same one (CALL_UPDATE re-sends the call).
    char caller[24] = "";
    cJSON *old = cJSON_GetObjectItem(calls, cid);
    if (old && !gone && strcmp(str(old, "message_id") ? str(old, "message_id") : "", str(d, "message_id") ? str(d, "message_id") : "") == 0)
        snprintf(caller, sizeof caller, "%s", str(old, "caller") ? str(old, "caller") : "");
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    int was_ringing = old && has_ringing(old, me);
    if (!gone && !was_ringing && has_ringing(d, me))
        ring_alert(d);
    cJSON_DeleteItemFromObject(calls, cid);
    if (!gone) {
        cJSON *c = cJSON_AddObjectToObject(calls, cid), *r, *vs;
        cJSON *ringing = cJSON_AddArrayToObject(c, "ringing");
        cJSON_ArrayForEach(r, cJSON_GetObjectItem(d, "ringing"))
            if (cJSON_IsString(r))
                cJSON_AddItemToArray(ringing, cJSON_CreateString(r->valuestring));
        set_string(c, "message_id", str(d, "message_id"));
        set_string(c, "caller", caller);
        cJSON_ArrayForEach(vs, cJSON_GetObjectItem(d, "voice_states"))
            set_voice(vs);
    }
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "t", "CALL");       // docs/voice-api.md
    cJSON_AddStringToObject(e, "channel", cid);
    store_event(e);
    cJSON_Delete(e);
}

// ---- notifications ----------------------------------------------------------------
// Discord's own settings decide first (mutes, each server's "All messages / Only
// mentions / Nothing", @everyone and role mentions), then the app's (prefs.h).

static void (*alert_sink)(const char *context, const char *text, const char *icon, int urgent);
// Composed under the lock, sent after it (gateway thread only).
static char alert_title[160], alert_body[200], alert_icon[160];
static int alert_urgent;

void chat_set_alert(void (*sink)(const char *context, const char *text, const char *icon, int urgent))
{
    alert_sink = sink;
}

// One user_guild_settings entry, by guild id ("@me" for DMs). Lock held.
static void put_notify(cJSON *e)
{
    cJSON *all = cJSON_GetObjectItem(tree, "notify");
    const char *key = str(e, "guild_id") ? str(e, "guild_id") : "@me";
    cJSON *o = cJSON_CreateObject();
    copy(o, e, "muted");
    copy(o, e, "mute_config");
    copy(o, e, "message_notifications");
    copy(o, e, "suppress_everyone");
    copy(o, e, "suppress_roles");
    copy(o, e, "channel_overrides");
    cJSON_DeleteItemFromObject(all, key);
    cJSON_AddItemToObject(all, key, o);
}

// Muted, and the mute has not run out ("until 8 AM" ends; "until I turn it back on" does not).
static int muted_now(cJSON *o)
{
    if (!cJSON_IsTrue(cJSON_GetObjectItem(o, "muted")))
        return 0;
    const char *end = str(cJSON_GetObjectItem(o, "mute_config"), "end_time");
    struct tm tm = {0};
    if (!end || sscanf(end, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
                       &tm.tm_sec) != 6)
        return 1;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    return timegm(&tm) > time(NULL);
}

static cJSON *override_of(cJSON *entry, const char *channel)
{
    cJSON *o;
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(entry, "channel_overrides"))
        if (channel && str(o, "channel_id") && strcmp(str(o, "channel_id"), channel) == 0)
            return o;
    return NULL;
}

static int has_id(cJSON *list, const char *id)
{
    cJSON *x;
    cJSON_ArrayForEach(x, list)
        if (id && cJSON_GetStringValue(x) && strcmp(cJSON_GetStringValue(x), id) == 0)
            return 1;
    return 0;
}

// The message mentions us as Discord counts it: by name, @everyone/@here (unless the server
// suppresses it for us), or one of our roles (unless suppressed).
static int mentions_me(cJSON *d, const char *me)
{
    cJSON *m, *e = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "notify"), str(d, "guild_id") ? str(d, "guild_id") : "");
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "mentions"))
        if (me && str(m, "id") && strcmp(str(m, "id"), me) == 0)
            return 1;
    if (cJSON_IsTrue(cJSON_GetObjectItem(d, "mention_everyone")) && !cJSON_IsTrue(cJSON_GetObjectItem(e, "suppress_everyone")))
        return 1;
    if (!cJSON_IsTrue(cJSON_GetObjectItem(e, "suppress_roles")))
        cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "mention_roles"))
            if (has_id(cJSON_GetObjectItem(guild_of(str(d, "guild_id")), "_my_roles"), cJSON_GetStringValue(m)))
                return 1;
    return 0;
}

// A new message from someone else that counts as a mention: it mentions us, or it is a DM (the
// rule message_created counts mentions by). Lock held.
static int msg_counts_as_mention(cJSON *d)
{
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id"), *author = str(cJSON_GetObjectItem(d, "author"), "id");
    const int t = (int)json_int(d, "type", 0);
    if (!me || !author || strcmp(me, author) == 0 || (t != 0 && t != 19))
        return 0;
    return !str(d, "guild_id") || mentions_me(d, me);
}

// What a new message is worth: 0 nothing, 1 a server message, 2 a mention, 3 a DM.
// ponytail: a thread's parent channel is not looked up, so a muted channel's threads still alert.
static int notify_kind(cJSON *d, const char *me)
{
    int type = (int)json_int(d, "type", 0);
    if (type != 0 && type != 19) // plain messages and replies; not joins, pins, calls
        return 0;
    const char *channel = str(d, "channel_id"), *guild = str(d, "guild_id");
    cJSON *notify = cJSON_GetObjectItem(tree, "notify");
    if (!guild)
        return muted_now(override_of(cJSON_GetObjectItem(notify, "@me"), channel)) || !prefs_get("notify_dm") ? 0 : 3;
    cJSON *e = cJSON_GetObjectItem(notify, guild), *g = guild_of(guild), *c = find_channel(channel);
    cJSON *chain[3] = {override_of(e, channel), override_of(e, c ? str(c, "parent_id") : NULL), e};
    int level = 3; // 3: as the next one up says
    for (int i = 0; i < 3; i++) {
        if (muted_now(chain[i]))
            return 0;
        cJSON *n = cJSON_GetObjectItem(chain[i], "message_notifications");
        if (level == 3 && cJSON_IsNumber(n))
            level = n->valueint;
    }
    if (level == 3) {
        cJSON *n = cJSON_GetObjectItem(g, "default_message_notifications");
        level = cJSON_IsNumber(n) ? n->valueint : 1;
    }
    if (mentions_me(d, me))
        return level != 2 && prefs_get("notify_dm") ? 2 : 0;
    int server = prefs_get("notify_server"); // 0 off, 1 as set in Discord, 2 every message
    return server == 2 || (server == 1 && level == 0) ? 1 : 0;
}

// Discord's markup as text: <@id> as @name, <@&id> as @role, <#id> as #channel, <:name:id> as :name:.
static void plain_text(const char *in, cJSON *guild, char *out, size_t cap)
{
    size_t n = 0;
    while (in && *in && n + 1 < cap) {
        const char *end = *in == '<' ? strchr(in, '>') : NULL;
        char tok[96], name[128] = "";
        if (end && end - in - 1 < (long)sizeof tok) {
            memcpy(tok, in + 1, (size_t)(end - in - 1));
            tok[end - in - 1] = 0;
            const char *u = NULL;
            if (tok[0] == '@' && tok[1] == '&')
                u = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(guild, "roles"), tok + 2));
            else if (tok[0] == '@') {
                cJSON *who = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), tok + (tok[1] == '!' ? 2 : 1));
                u = str(who, "global_name") ? str(who, "global_name") : str(who, "username");
            } else if (tok[0] == '#')
                u = str(find_channel(tok + 1), "name");
            if (u)
                snprintf(name, sizeof name, "%c%s", tok[0], u);
            else if (tok[0] == ':' || (tok[0] == 'a' && tok[1] == ':')) {
                const char *s = strchr(tok, ':') + 1, *t = strchr(s, ':');
                if (t)
                    snprintf(name, sizeof name, ":%.*s:", (int)(t - s), s);
            }
        }
        if (name[0]) {
            int w = snprintf(out + n, cap - n, "%s", name);
            n = w < 0 ? n : n + (size_t)w < cap ? n + (size_t)w : cap - 1;
            in = end + 1;
        } else
            out[n++] = *in++;
    }
    out[n] = 0;
}

// The PS5 alert: who and where, what, and the sender's avatar.
static void alert_text(cJSON *d)
{
    cJSON *author = cJSON_GetObjectItem(d, "author"), *g = guild_of(str(d, "guild_id"));
    const char *who = str(cJSON_GetObjectItem(d, "member"), "nick");
    if (!who)
        who = str(author, "global_name") ? str(author, "global_name") : str(author, "username");
    plain_text(str(d, "content"), g, alert_body, sizeof alert_body);
    if (!alert_body[0])
        snprintf(alert_body, sizeof alert_body, "%s",
                 cJSON_GetArraySize(cJSON_GetObjectItem(d, "sticker_items")) > 0 ? "sent a sticker"
                                                                                : "sent an attachment");
    cJSON *c = find_channel(str(d, "channel_id"));
    if (g)
        snprintf(alert_title, sizeof alert_title, "%s · %s #%s", who ? who : "Someone",
                 str(g, "name") ? str(g, "name") : "a server", str(c, "name") ? str(c, "name") : "");
    else
        snprintf(alert_title, sizeof alert_title, "%s", who ? who : "Someone");
    if (str(author, "id") && str(author, "avatar"))
        snprintf(alert_icon, sizeof alert_icon, "https://cdn.discordapp.com/avatars/%s/%s.png?size=128",
                 str(author, "id"), str(author, "avatar"));
    else
        snprintf(alert_icon, sizeof alert_icon, "https://cdn.discordapp.com/embed/avatars/0.png");
}

// A DM call starts ringing us: "Incoming call", who, their avatar; at once, quiet hours or not.
static void ring_alert(cJSON *d)
{
    if (!alert_sink)
        return;
    cJSON *dm = find_channel(str(d, "channel_id"));
    cJSON *ids = cJSON_GetObjectItem(dm, "recipient_ids");
    cJSON *who = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), cJSON_GetStringValue(cJSON_GetArrayItem(ids, 0)));
    const char *name = str(dm, "name");
    if (!name || !*name)
        name = str(who, "global_name") ? str(who, "global_name") : str(who, "username");
    snprintf(alert_title, sizeof alert_title, "Incoming call");
    snprintf(alert_body, sizeof alert_body, "%s is calling", name ? name : "Someone");
    if (cJSON_GetArraySize(ids) == 1 && str(who, "id") && str(who, "avatar"))
        snprintf(alert_icon, sizeof alert_icon, "https://cdn.discordapp.com/avatars/%s/%s.png?size=128", str(who, "id"),
                 str(who, "avatar"));
    else
        snprintf(alert_icon, sizeof alert_icon, "https://cdn.discordapp.com/embed/avatars/0.png");
    alert_urgent = 1;
}

static void message_created(cJSON *d)
{
    const char *channel_id = str(d, "channel_id");
    const char *id = str(d, "id");
    if (!channel_id || !id)
        return;
    // A call's ring message (type 3) names who started the call.
    cJSON *call = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "calls"), channel_id);
    if (call && (int)json_int(d, "type", 0) == 3 &&
        strcmp(str(call, "message_id") ? str(call, "message_id") : "", id) == 0) {
        const char *who = str(cJSON_GetObjectItem(d, "author"), "id");
        set_string(call, "caller", who ? who : "");
    }
    cJSON *c = find_channel(channel_id);
    if (c)
        set_string(c, "last_message_id", id);
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    const char *author = str(cJSON_GetObjectItem(d, "author"), "id");
    cJSON *r = read_state(channel_id);
    if (me && author && strcmp(me, author) == 0)
    {
        set_string(r, "last_read", id); // your own message reads the channel
        return;
    }
    const int t = (int)json_int(d, "type", 0); // 1, 2, 4-6: a group DM's members, name, icon, pins
    const int notice = t == 1 || t == 2 || (t >= 4 && t <= 6);
    if ((!str(d, "guild_id") && !notice) || mentions_me(d, me)) // every DM message counts, as in Discord
    {
        const double n = (double)json_int(r, "mentions", 0);
        cJSON_DeleteItemFromObject(r, "mentions");
        cJSON_AddNumberToObject(r, "mentions", n + 1);
    }
    // For the app's banner (notify, quiet) and, sent after the lock, the PS5 alert.
    const int kind = notify_kind(d, me), quiet = kind && notify_quiet_now();
    cJSON_AddNumberToObject(d, "notify", kind);
    cJSON_AddBoolToObject(d, "quiet", quiet);
    if (kind && !quiet && alert_sink)
        alert_text(d);
}

static int dm_listed(const char *id)
{
    cJSON *c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "dms"))
        if (id && str(c, "id") && strcmp(str(c, "id"), id) == 0)
            return 1;
    return 0;
}

static void (*msg_sink)(const char *type, cJSON *d, int mention);

void chat_set_message_sink(void (*sink)(const char *type, cJSON *d, int mention))
{
    msg_sink = sink;
}

void chat_dispatch(const char *type, cJSON *d)
{
    int changed = 1; // the tree changed (tree_version): not for typing, edits, reactions and the rest
    int mention = 0; // a new message that counts as a mention (see message_created)
    pthread_mutex_lock(&lock);
    if (strcmp(type, "READY") == 0)
    {
        cJSON_Delete(tree);
        tree = NULL;
        asked_reset(); // a new session: nobody asked for yet
        load_ready(d);
        tree_version = (long)time(NULL) << 16;
    }
    else if (!tree)
    {
        // Nothing to update before READY.
    }
    else if (strcmp(type, "READY_SUPPLEMENTAL") == 0) {
        load_supplemental(d);
        members_wanted = 1; // voice states with ids only: a round of op 8
    }
    else if (strcmp(type, "PRESENCE_UPDATE") == 0 && !cJSON_GetObjectItem(d, "guild_id"))
        set_presence(str(cJSON_GetObjectItem(d, "user"), "id"), str(d, "status"), cJSON_GetObjectItem(d, "activities"));
    else if (strcmp(type, "VOICE_STATE_UPDATE") == 0) {
        set_voice(d);
        want_members_if_unknown(d); // a join without its member object
    }
    else if (strcmp(type, "CALL_CREATE") == 0 || strcmp(type, "CALL_UPDATE") == 0)
        call_changed(d, 0);
    else if (strcmp(type, "CALL_DELETE") == 0)
        call_changed(d, 1);
    else if (strcmp(type, "GUILD_CREATE") == 0 || strcmp(type, "GUILD_DELETE") == 0) {
        guild_changed(d, type[6] == 'C');
        members_wanted |= type[6] == 'C'; // its voice states may name people without a member
    }
    else if (strcmp(type, "GUILD_MEMBERS_CHUNK") == 0) // the answer to chat_voice_member_requests
    {
        remember_members(cJSON_GetObjectItem(d, "members"));
        members_answered(d);
        // The app refreshes the tree now, not at its next 3 s poll: names and faces land at once.
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "t", "MEMBERS");
        copy(e, d, "guild_id");
        store_event(e);
        cJSON_Delete(e);
    }
    else if ((strcmp(type, "CHANNEL_CREATE") == 0 || strcmp(type, "CHANNEL_UPDATE") == 0) && guild_of(str(d, "guild_id")))
        put_channel(guild_of(str(d, "guild_id")), d);
    else if (strcmp(type, "CHANNEL_DELETE") == 0 && guild_of(str(d, "guild_id")))
    {
        cJSON *gone = cJSON_Duplicate(d, 1); // same id, nothing visible: put_channel only removes
        cJSON_DeleteItemFromObject(gone, "permission_overwrites"); // replacing a missing key leaks
        cJSON_AddArrayToObject(gone, "permission_overwrites");
        cJSON_DeleteItemFromObject(gone, "type");
        cJSON_AddNumberToObject(gone, "type", 99);
        put_channel(guild_of(str(d, "guild_id")), gone);
        cJSON_Delete(gone);
    }
    // ponytail: role and member updates (permission changes) show after a reconnect.
    else if (strcmp(type, "MESSAGE_ACK") == 0 && str(d, "channel_id"))
    {
        cJSON *r = read_state(str(d, "channel_id"));
        set_string(r, "last_read", str(d, "message_id"));
        cJSON_DeleteItemFromObject(r, "mentions");
        cJSON_AddNumberToObject(r, "mentions", 0);
    }
    else if (strcmp(type, "CHANNEL_CREATE") == 0 && (json_int(d, "type", 0) == 1 || json_int(d, "type", 0) == 3) &&
             !dm_listed(str(d, "id"))) // a DM (1) or group DM (3), once: Discord resends a known one
    {
        cJSON *oc = cJSON_CreateObject(), *r;
        copy(oc, d, "id");
        copy(oc, d, "type");
        copy(oc, d, "last_message_id");
        copy(oc, d, "name"); // group DMs only
        cJSON *ids = cJSON_AddArrayToObject(oc, "recipient_ids");
        cJSON_ArrayForEach(r, cJSON_GetObjectItem(d, "recipients"))
        {
            remember_user(r);
            cJSON_AddItemToArray(ids, cJSON_CreateString(str(r, "id") ? str(r, "id") : ""));
        }
        cJSON_AddItemToArray(cJSON_GetObjectItem(tree, "dms"), oc);
    }
    else if (strncmp(type, "MESSAGE_", 8) == 0 &&
             (strcmp(type + 8, "CREATE") == 0 || strcmp(type + 8, "UPDATE") == 0 || strcmp(type + 8, "DELETE") == 0 ||
              strcmp(type + 8, "REACTION_ADD") == 0 || strcmp(type + 8, "REACTION_REMOVE") == 0))
    {
        changed = strcmp(type, "MESSAGE_CREATE") == 0; // a new last message, unread counts
        if (changed) {
            message_created(d);
            mention = msg_counts_as_mention(d);
        }
        push_event(type, d);
    }
    else if (strcmp(type, "RELATIONSHIP_ADD") == 0 || strcmp(type, "RELATIONSHIP_UPDATE") == 0)
        set_relationship(d, 0);
    else if (strcmp(type, "RELATIONSHIP_REMOVE") == 0)
        set_relationship(d, 1);
    else if (strcmp(type, "USER_SETTINGS_PROTO_UPDATE") == 0 &&
             json_int(cJSON_GetObjectItem(d, "settings"), "type", 0) == 1) // 1: PreloadedUserSettings
        changed = put_folders_proto(str(cJSON_GetObjectItem(d, "settings"), "proto"));
    else if (strcmp(type, "USER_GUILD_SETTINGS_UPDATE") == 0)
        put_notify(d);
    else if ((strcmp(type, "GUILD_EMOJIS_UPDATE") == 0 || strcmp(type, "GUILD_STICKERS_UPDATE") == 0) &&
             guild_of(str(d, "guild_id")))
        put_emojis(guild_of(str(d, "guild_id")), d, type[6] == 'E' ? "emojis" : "stickers");
    else
        changed = 0;
    if (tree && changed)
        tree_version++;
    pthread_mutex_unlock(&lock);
    if (alert_title[0]) {
        alert_sink(alert_title, alert_body, alert_icon, alert_urgent);
        alert_title[0] = 0;
        alert_urgent = 0;
    }
    if (msg_sink && strncmp(type, "MESSAGE_", 8) == 0 &&
        (strcmp(type + 8, "CREATE") == 0 || strcmp(type + 8, "UPDATE") == 0 || strcmp(type + 8, "DELETE") == 0))
        msg_sink(type, d, mention);
}

int chat_me_id(char *out, size_t cap)
{
    int ok = 0;
    pthread_mutex_lock(&lock);
    const char *id = tree ? str(cJSON_GetObjectItem(tree, "me"), "id") : NULL;
    if (id) {
        snprintf(out, cap, "%s", id);
        ok = 1;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

int chat_call_active(const char *channel_id)
{
    pthread_mutex_lock(&lock);
    int on = tree && cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "calls"), channel_id) != NULL;
    pthread_mutex_unlock(&lock);
    return on;
}

// Lock held. The name a person shows: their display name, else their username.
static const char *display_name(const char *user_id)
{
    cJSON *u = user_id ? cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), user_id) : NULL;
    return str(u, "global_name") ? str(u, "global_name") : str(u, "username") ? str(u, "username") : "Someone";
}

static int listed(cJSON *array, const char *id); // below

int chat_call_people(const char *channel_id, char *name, size_t name_cap, chat_person *out, int max)
{
    int n = 0;
    name[0] = 0;
    pthread_mutex_lock(&lock);
    if (!tree || !channel_id) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    cJSON *g, *c;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
        cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, "rooms"))
            if (str(c, "id") && strcmp(str(c, "id"), channel_id) == 0 && str(c, "name"))
                snprintf(name, name_cap, "%s", str(c, "name"));
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "dms"))
    {
        if (!str(c, "id") || strcmp(str(c, "id"), channel_id) != 0)
            continue;
        cJSON *r = cJSON_GetArrayItem(cJSON_GetObjectItem(c, "recipient_ids"), 0);
        snprintf(name, name_cap, "%s", str(c, "name") ? str(c, "name") : display_name(cJSON_GetStringValue(r)));
    }
    cJSON *s;
    cJSON_ArrayForEach(s, cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "voice"), channel_id))
    {
        const char *id = str(s, "user_id");
        if (!id || (me && strcmp(id, me) == 0) || n >= max)
            continue;
        snprintf(out[n].id, sizeof out[n].id, "%s", id);
        snprintf(out[n].name, sizeof out[n].name, "%s", display_name(id));
        cJSON *u = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), id);
        snprintf(out[n].avatar, sizeof out[n].avatar, "%s", str(u, "avatar") ? str(u, "avatar") : "");
        out[n].muted = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_mute")) || cJSON_IsTrue(cJSON_GetObjectItem(s, "mute"));
        out[n].deaf = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_deaf")) || cJSON_IsTrue(cJSON_GetObjectItem(s, "deaf"));
        ua_get(id, &out[n].volume, &out[n].local_mute); // its own lock, never taken around ours
        out[n].is_friend = listed(cJSON_GetObjectItem(tree, "friends"), id);
        out[n].request_out = listed(cJSON_GetObjectItem(tree, "requests_out"), id);
        out[n].live = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_stream"));
        out[n].cam = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_video"));
        n++;
    }
    pthread_mutex_unlock(&lock);
    return n;
}

int chat_voice_media(const char *user_id, int *live, int *cam)
{
    int found = 0, l = 0, c = 0;
    pthread_mutex_lock(&lock);
    const char *channel = tree ? cJSON_GetStringValue(cJSON_GetObjectItem(tree, "my_voice")) : NULL;
    cJSON *s;
    if (channel && user_id)
        cJSON_ArrayForEach(s, cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "voice"), channel))
            if (str(s, "user_id") && strcmp(str(s, "user_id"), user_id) == 0) {
                found = 1;
                l = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_stream"));
                c = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_video"));
                break;
            }
    pthread_mutex_unlock(&lock);
    if (live)
        *live = l;
    if (cam)
        *cam = c;
    return found;
}

static int listed(cJSON *array, const char *id)
{
    cJSON *v;
    cJSON_ArrayForEach(v, array)
        if (cJSON_IsString(v) && strcmp(v->valuestring, id) == 0)
            return 1;
    return 0;
}

static void keep_ids(id_set *keep, cJSON *array)
{
    cJSON *v;
    cJSON_ArrayForEach(v, array)
        idset_add(keep, cJSON_GetStringValue(v));
}

// Lock held. users gains everyone seen (authors, voice, presence) and would only grow: keep
// me, friends, DM recipients, people in voice and ringing calls. Messages carry their
// author themselves, so the app needs no others.
static void prune_users(void)
{
    cJSON *users = cJSON_GetObjectItem(tree, "users"), *x, *y;
    id_set keep;
    idset_init(&keep);
    idset_add(&keep, str(cJSON_GetObjectItem(tree, "me"), "id"));
    keep_ids(&keep, cJSON_GetObjectItem(tree, "friends"));
    keep_ids(&keep, cJSON_GetObjectItem(tree, "requests_in"));
    keep_ids(&keep, cJSON_GetObjectItem(tree, "requests_out"));
    cJSON_ArrayForEach(x, cJSON_GetObjectItem(tree, "dms"))
        keep_ids(&keep, cJSON_GetObjectItem(x, "recipient_ids"));
    cJSON_ArrayForEach(x, cJSON_GetObjectItem(tree, "voice"))
        cJSON_ArrayForEach(y, x)
            idset_add(&keep, str(y, "user_id"));
    cJSON_ArrayForEach(x, cJSON_GetObjectItem(tree, "calls"))
        keep_ids(&keep, cJSON_GetObjectItem(x, "ringing"));
    for (cJSON *u = users && keep.ok ? users->child : NULL, *next; u; u = next) { // no memory: nobody goes
        next = u->next;
        if (u->string && !idset_has(&keep, u->string))
            cJSON_Delete(cJSON_DetachItemViaPointer(users, u));
    }
    idset_free(&keep);
}

// ---- member resolution (op 8 Request Guild Members by user_ids) -------------------------------
// Only for people somebody is looking at: those the app names in the server it shows
// (chat_focus_members: its viewport and a screen ahead), the call we are in, and the names the
// in-game panel's Voice tab prints. Never another server: the user objects would only grow the
// tree every client then copies and searches. Each id is asked for once a session (asked[]: reset
// at READY); requests are batches of up to CHAT_MEMBER_BATCH ids of one server, at most
// CHAT_MEMBER_INFLIGHT unanswered at any moment and CHAT_MEMBER_PER_MIN a minute. Per server:
// members_requested, members_resolved and resolve_ms (first ask to last answer), logged.
static void asked_reset(void)
{
    n_asked = 0;
    n_member_stats = 0;
    members_wanted = 0;
    members_round_ms = 0;
    n_want_panel = 0; // focus_guild and want stay: the app still shows them after a reconnect
    n_inflight = inflight_peak = 0;
    minute_ms = 0;
    member_minute = 0;
}

static int was_asked(const char *uid)
{
    for (int i = 0; i < n_asked; i++)
        if (strcmp(asked[i], uid) == 0)
            return 1;
    return 0;
}

static member_stat *stat_of(const char *gid, int add)
{
    for (int i = 0; i < n_member_stats; i++)
        if (strcmp(member_stats[i].guild, gid) == 0)
            return &member_stats[i];
    if (!add || n_member_stats >= CHAT_MEMBER_GUILDS)
        return NULL;
    member_stat *s = &member_stats[n_member_stats++];
    memset(s, 0, sizeof *s);
    snprintf(s->guild, sizeof s->guild, "%s", gid);
    return s;
}

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Lock held. Whether a voice state of server gid, in channel, is one to resolve without being named:
// the call we are in, or the server on screen with an app that names nobody.
static int in_scope(const char *gid, const char *channel)
{
    const char *mine = cJSON_GetStringValue(cJSON_GetObjectItem(tree, "my_voice"));
    return (channel && mine && strcmp(channel, mine) == 0) ||
           (!want_listed && focus_guild[0] && strcmp(gid, focus_guild) == 0);
}

// Lock held. Somebody to resolve in a server's voice channel has no user object: a round is due.
// Our own move makes one due too: the people already in the channel come into scope.
static void want_members_if_unknown(cJSON *state)
{
    const char *uid = str(state, "user_id"), *gid = str(state, "guild_id"), *channel = str(state, "channel_id");
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    if (!uid || !gid)
        return;
    if ((me && channel && strcmp(uid, me) == 0) ||
        (in_scope(gid, channel) && !was_asked(uid) && !cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), uid)))
        members_wanted = 1;
}

// Lock held. Requests nobody answered in CHAT_MEMBER_TIMEOUT_MS give their place back.
static void inflight_expire(int64_t now)
{
    int kept = 0;
    for (int i = 0; i < n_inflight; i++)
        if (now - inflight[i].sent_ms < CHAT_MEMBER_TIMEOUT_MS)
            inflight[kept++] = inflight[i];
    n_inflight = kept;
}

// Lock held. A GUILD_MEMBERS_CHUNK: count the asked ids it answers (found or not_found).
static void members_answered(cJSON *d)
{
    const char *gid = str(d, "guild_id");
    // The last chunk of an answer (there is one, for up to 100 ids) frees the server's oldest request.
    if (gid && json_int(d, "chunk_index", 0) + 1 >= json_int(d, "chunk_count", 1))
        for (int i = 0; i < n_inflight; i++)
            if (strcmp(inflight[i].guild, gid) == 0) {
                n_inflight--;
                memmove(&inflight[i], &inflight[i + 1], sizeof inflight[0] * (size_t)(n_inflight - i));
                break;
            }
    member_stat *s = gid ? stat_of(gid, 0) : NULL;
    if (!s)
        return;
    cJSON *m, *id;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "members"))
    {
        const char *uid = str(cJSON_GetObjectItem(m, "user"), "id");
        if (uid && was_asked(uid))
            s->resolved++;
    }
    cJSON_ArrayForEach(id, cJSON_GetObjectItem(d, "not_found"))
        if (cJSON_IsString(id) && was_asked(id->valuestring))
            s->missing++;
    s->last_ms = mono_ms();
    LOG("chat: members guild=%s requested=%d resolved=%d not_found=%d resolve_ms=%lld in_flight=%d peak=%d cap=%d",
        s->guild, s->requested, s->resolved, s->missing, (long long)(s->last_ms - s->first_ms), n_inflight,
        inflight_peak, CHAT_MEMBER_INFLIGHT);
}

// A round being put together.
typedef struct {
    cJSON *out;
    id_set known; // ids with a user object, and asked[]
    int room;     // requests this round may still open
    int left;     // ids that did not fit
} member_round;

// Lock held. Adds one id of server gid to the round, if it is unknown and not asked for yet.
static void round_add(member_round *r, const char *gid, const char *uid)
{
    if (!gid || !uid || !*gid || !*uid || strlen(uid) >= sizeof asked[0] || idset_has(&r->known, uid))
        return;
    // The server's last request while it is not full, else a new one while there is room.
    cJSON *req = NULL, *q;
    cJSON_ArrayForEach(q, r->out)
        if (strcmp(str(q, "guild_id"), gid) == 0)
            req = q;
    if (req && cJSON_GetArraySize(cJSON_GetObjectItem(req, "user_ids")) >= CHAT_MEMBER_BATCH)
        req = NULL;
    if ((!req && r->room <= 0) || n_asked >= CHAT_MEMBER_ASKED_MAX) {
        r->left++;
        return;
    }
    if (!req) {
        req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "guild_id", gid);
        cJSON_AddArrayToObject(req, "user_ids");
        cJSON_AddFalseToObject(req, "presences");
        cJSON_AddItemToArray(r->out, req);
        r->room--;
        snprintf(inflight[n_inflight].guild, sizeof inflight[0].guild, "%s", gid);
        inflight[n_inflight++].sent_ms = mono_ms();
        if (n_inflight > inflight_peak)
            inflight_peak = n_inflight;
        member_minute++;
    }
    cJSON_AddItemToArray(cJSON_GetObjectItem(req, "user_ids"), cJSON_CreateString(uid));
    snprintf(asked[n_asked], sizeof asked[0], "%s", uid);
    idset_add(&r->known, asked[n_asked++]);
    member_stat *s = stat_of(gid, 1);
    if (s) {
        if (!s->requested)
            s->first_ms = mono_ms();
        s->requested++;
    }
}

cJSON *chat_voice_member_requests(void)
{
    member_round r = {.out = cJSON_CreateArray()};
    pthread_mutex_lock(&lock);
    if (!tree) { // before READY
        pthread_mutex_unlock(&lock);
        return r.out;
    }
    const int64_t now = mono_ms();
    inflight_expire(now);
    if (!minute_ms || now - minute_ms >= 60000) {
        minute_ms = now;
        member_minute = 0;
    }
    r.room = CHAT_MEMBER_INFLIGHT - n_inflight;
    if (r.room > CHAT_MEMBER_PER_MIN - member_minute)
        r.room = CHAT_MEMBER_PER_MIN - member_minute;
    idset_init(&r.known);
    cJSON *u, *list, *st;
    cJSON_ArrayForEach(u, cJSON_GetObjectItem(tree, "users"))
        idset_add(&r.known, u->string);
    for (int i = 0; i < n_asked; i++)
        idset_add(&r.known, asked[i]);
    if (r.known.ok) {
        // On screen first, then the call we are in (or, with an app that names nobody, the whole
        // server on screen), then the in-game panel's names.
        for (int i = 0; want_listed && i < n_want; i++)
            round_add(&r, focus_guild, want[i]);
        cJSON_ArrayForEach(list, cJSON_GetObjectItem(tree, "voice"))
            cJSON_ArrayForEach(st, list)
            {
                const char *gid = str(st, "guild_id"); // none: a DM call, its people are DM recipients
                if (!gid || !in_scope(gid, list->string))
                    break; // a channel's states are all of one server
                round_add(&r, gid, str(st, "user_id"));
            }
        for (int i = 0; i < n_want_panel; i++)
            round_add(&r, want_panel_guild, want_panel[i]);
    }
    idset_free(&r.known);
    // More than fits now: the next round goes after a pause, as answers come (chat_members_wanted).
    members_wanted = r.left > 0 && n_asked < CHAT_MEMBER_ASKED_MAX;
    members_round_ms = mono_ms();
    pthread_mutex_unlock(&lock);
    return r.out;
}

void chat_focus_guild(const char *guild_id)
{
    if (!guild_id)
        return;
    pthread_mutex_lock(&lock);
    if (strcmp(focus_guild, guild_id) != 0) {
        snprintf(focus_guild, sizeof focus_guild, "%s", guild_id);
        n_want = want_listed = 0;
        members_wanted = 1; // its unknown voice members are asked for in the next round
    }
    pthread_mutex_unlock(&lock);
}

void chat_focus_members(const char *guild_id, const char *ids)
{
    if (!guild_id || !ids)
        return;
    pthread_mutex_lock(&lock);
    snprintf(focus_guild, sizeof focus_guild, "%s", guild_id);
    want_listed = 1;
    n_want = 0;
    for (const char *p = ids; *p && n_want < CHAT_WANT_MAX;) {
        const size_t n = strcspn(p, ",");
        if (n > 0 && n < sizeof want[0] && strspn(p, "0123456789") >= n) {
            memcpy(want[n_want], p, n);
            want[n_want++][n] = 0;
        }
        p += n + (p[n] == ',');
    }
    members_wanted |= n_want > 0;
    pthread_mutex_unlock(&lock);
}

int chat_members_in_flight(int *peak)
{
    pthread_mutex_lock(&lock);
    inflight_expire(mono_ms());
    const int n = n_inflight;
    if (peak)
        *peak = inflight_peak;
    pthread_mutex_unlock(&lock);
    return n;
}

int chat_members_wanted(void)
{
    pthread_mutex_lock(&lock);
    // A round at most every CHAT_MEMBER_PAUSE_MS, and only with a place free: a flood of voice joins
    // (or a list scrolled end to end) never floods op 8.
    const int64_t now = mono_ms();
    inflight_expire(now);
    int due = tree && members_wanted && now - members_round_ms >= CHAT_MEMBER_PAUSE_MS &&
              n_inflight < CHAT_MEMBER_INFLIGHT && (member_minute < CHAT_MEMBER_PER_MIN || now - minute_ms >= 60000);
    pthread_mutex_unlock(&lock);
    return due;
}

int chat_member_counts(const char *guild_id, int *requested, int *resolved, long long *resolve_ms)
{
    pthread_mutex_lock(&lock);
    member_stat *s = guild_id ? stat_of(guild_id, 0) : NULL;
    if (requested)
        *requested = s ? s->requested : 0;
    if (resolved)
        *resolved = s ? s->resolved : 0;
    if (resolve_ms)
        *resolve_ms = s && s->last_ms ? (long long)(s->last_ms - s->first_ms) : -1;
    pthread_mutex_unlock(&lock);
    return s != NULL;
}

long chat_tree_version(void)
{
    pthread_mutex_lock(&lock);
    long v = tree ? tree_version : -1;
    pthread_mutex_unlock(&lock);
    return v;
}

char *chat_tree_json(void)
{
    pthread_mutex_lock(&lock);
    char *s = NULL;
    if (tree) {
        if (time(NULL) - pruned >= 60) { // ponytail: a full scan, once a minute at most
            prune_users();
            pruned = time(NULL);
        }
        cJSON_DeleteItemFromObject(tree, "version");
        cJSON_AddNumberToObject(tree, "version", (double)tree_version);
        s = cJSON_PrintUnformatted(tree);
    }
    pthread_mutex_unlock(&lock);
    return s;
}

char *chat_events_json(long since, int wait_ms)
{
    pthread_mutex_lock(&lock);
    // Long poll: with nothing new, wait for the next event (or the time limit).
    // A cursor past the end (the core restarted) answers at once so the app resyncs.
    if (wait_ms > 0 && since == next_event) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += wait_ms / 1000;
        until.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
        while (since == next_event)
            if (pthread_cond_timedwait(&event_ready, &lock, &until) != 0)
                break;
    }
    long first = next_event > EVENT_RING ? next_event - EVENT_RING : 0;
    int gap = since < first; // the app missed events (suspended in a game): it reloads
    if (gap)
        since = first;
    size_t cap = 64;
    for (long i = since; i < next_event; i++)
        cap += strlen(events[i % EVENT_RING]) + 1;
    char *out = malloc(cap);
    if (out)
    {
        size_t n = (size_t)snprintf(out, cap, "{\"next\":%ld,%s\"events\":[", next_event, gap ? "\"gap\":true," : "");
        for (long i = since; i < next_event; i++)
            n += (size_t)snprintf(out + n, cap - n, "%s%s", i > since ? "," : "", events[i % EVENT_RING]);
        snprintf(out + n, cap - n, "]}");
    }
    pthread_mutex_unlock(&lock);
    return out;
}

char *chat_message_json(const char *channel_id, const char *content, const char *nonce, const char *sticker,
                        const char *reply_to)
{
    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "mobile_network_type", "unknown");
    cJSON_AddStringToObject(out, "content", content ? content : "");
    if (nonce)
        cJSON_AddStringToObject(out, "nonce", nonce);
    cJSON_AddFalseToObject(out, "tts");
    cJSON_AddNumberToObject(out, "flags", 0);
    if (sticker)
        cJSON_AddItemToArray(cJSON_AddArrayToObject(out, "sticker_ids"), cJSON_CreateString(sticker));
    if (reply_to) {
        cJSON *ref = cJSON_AddObjectToObject(out, "message_reference");
        cJSON_AddStringToObject(ref, "channel_id", channel_id);
        cJSON_AddStringToObject(ref, "message_id", reply_to);
    }
    char *json = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return json;
}

int chat_place_of(const char *channel_id, chat_place *out)
{
    memset(out, 0, sizeof *out);
    int found = 0;
    pthread_mutex_lock(&lock);
    if (tree && channel_id) {
        cJSON *g, *c;
        cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
            for (int pass = 0; pass < 2 && !found; pass++)
                cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, pass ? "rooms" : "channels"))
                    if (str(c, "id") && strcmp(str(c, "id"), channel_id) == 0 && !found) {
                        snprintf(out->server, sizeof out->server, "%s", str(g, "name") ? str(g, "name") : "");
                        snprintf(out->name, sizeof out->name, "%s", str(c, "name") ? str(c, "name") : "");
                        out->voice = pass;
                        found = 1;
                    }
        cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "dms"))
            if (!found && str(c, "id") && strcmp(str(c, "id"), channel_id) == 0) {
                cJSON *ids = cJSON_GetObjectItem(c, "recipient_ids");
                const char *first = cJSON_GetStringValue(cJSON_GetArrayItem(ids, 0));
                snprintf(out->name, sizeof out->name, "%s", str(c, "name") && *str(c, "name") ? str(c, "name") : display_name(first));
                out->dm = 1;
                if (cJSON_GetArraySize(ids) == 1 && first) {
                    cJSON *u = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), first);
                    snprintf(out->user, sizeof out->user, "%s", first);
                    snprintf(out->avatar, sizeof out->avatar, "%s", str(u, "avatar") ? str(u, "avatar") : "");
                }
                found = 1;
            }
    }
    pthread_mutex_unlock(&lock);
    return found;
}

// ---- the in-game overlay's Voice tab (overlay_lists.h) ---------------------------------------------
// Lock held. A room's sort key: its category's position, then its own (as Discord lists them).
static long room_order(cJSON *g, cJSON *room)
{
    const char *parent = str(room, "parent_id");
    long cat = -1;
    cJSON *c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, "channels"))
        if (parent && str(c, "id") && strcmp(str(c, "id"), parent) == 0)
            cat = (long)json_int(c, "position", 0);
    return (cat + 1) * 100000 + (long)json_int(room, "position", 0);
}

// Lock held. People in each listed server's voice channels: one pass over the voice lists (a
// channel's states are all of one server), not one per server.
static void count_in_voice(ovl_lists *out, cJSON *voice)
{
    cJSON *list;
    cJSON_ArrayForEach(list, voice)
    {
        const char *gid = str(list->child, "guild_id");
        for (int i = 0; gid && i < out->ng; i++)
            if (strcmp(out->g[i].id, gid) == 0) {
                out->g[i].in_voice += cJSON_GetArraySize(list);
                break;
            }
    }
}

// ---- the overlay's Friends tab (ovl35): every friend, sorted -----------------------------------
// A snowflake's time, ms since the epoch (Discord's epoch is 2015-01-01).
static int64_t snowflake_ms(const char *id)
{
    return id && *id ? (int64_t)(strtoull(id, NULL, 10) >> 22) + 1420070400000LL : 0;
}

// Lock held. The one-to-one DM with user (its channel id), or NULL.
static cJSON *dm_with(const char *user)
{
    cJSON *c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "dms"))
    {
        cJSON *ids = cJSON_GetObjectItem(c, "recipient_ids");
        const char *one = cJSON_GetStringValue(cJSON_GetArrayItem(ids, 0));
        if (cJSON_GetArraySize(ids) == 1 && one && user && strcmp(one, user) == 0 && json_int(c, "type", 1) == 1)
            return c;
    }
    return NULL;
}

// What a presence's first activity reads as, the way the clients word it ("" when none).
static void activity_line(cJSON *p, char *out, size_t cap)
{
    const char *name = str(p, "activity");
    out[0] = 0;
    if (!name || !*name)
        return;
    static const char *const verbs[] = {"Playing", "Streaming", "Listening to", "Watching", "", "Competing in"};
    const int type = (int)json_int(p, "activity_type", 0);
    const char *verb = type >= 0 && type <= 5 && type != 4 ? verbs[type] : "";
    const char *details = type == 2 || type == 3 ? str(p, "activity_details") : NULL; // a song, a show
    snprintf(out, cap, "%s%s%s%s%s", verb, *verb ? " " : "", name, details && *details ? ": " : "", details && *details ? details : "");
}

typedef struct {
    int group;     // 0 online and a recent DM, 1 online, 2 offline
    int64_t dm_ms; // the DM's last message (0: none)
    int order;     // the API's order
    const char *id;
} roster_key;

static int roster_cmp(const void *a, const void *b)
{
    const roster_key *x = a, *y = b;
    if (x->group != y->group)
        return x->group - y->group;
    if (x->group == 0 && x->dm_ms != y->dm_ms) // the most recent conversation first
        return x->dm_ms > y->dm_ms ? -1 : 1;
    return x->order - y->order; // else the order Discord gave
}

// Lock held. out->p: every friend, online and recently messaged first (DM recency), then the rest
// online in Discord's order, then offline in Discord's order; out->friends: how many there are.
static void roster(ovl_lists *out, const char *me)
{
    static roster_key keys[1000]; // Discord's friend cap; the lock serialises callers
    int n = 0;
    out->np = 0;
    cJSON *v, *presence = cJSON_GetObjectItem(tree, "presence"), *voice = cJSON_GetObjectItem(tree, "voice");
    const int64_t now = (int64_t)time(NULL) * 1000;
    cJSON_ArrayForEach(v, cJSON_GetObjectItem(tree, "friends"))
    {
        const char *id = cJSON_GetStringValue(v);
        if (!id || (me && strcmp(id, me) == 0) || strlen(id) >= sizeof out->p[0].user || n >= (int)(sizeof keys / sizeof *keys))
            continue;
        const char *status = str(cJSON_GetObjectItem(presence, id), "status");
        const int online = status && strcmp(status, "offline") != 0 && strcmp(status, "invisible") != 0;
        const int64_t dm_ms = snowflake_ms(str(dm_with(id), "last_message_id"));
        const int recent = dm_ms && now - dm_ms < (int64_t)OVL_RECENT_DAYS * 86400000;
        keys[n] = (roster_key){online ? (recent ? 0 : 1) : 2, dm_ms, n, id};
        n++;
    }
    out->friends = n;
    qsort(keys, (size_t)n, sizeof *keys, roster_cmp);
    for (int i = 0; i < n && out->np < OVL_MAX_ROSTER; i++) {
        const char *id = keys[i].id;
        ovl_person *p = &out->p[out->np++];
        memset(p, 0, sizeof *p);
        snprintf(p->user, sizeof p->user, "%s", id);
        cJSON *pr = cJSON_GetObjectItem(presence, id);
        const char *status = str(pr, "status");
        p->status = keys[i].group == 2 ? 'f' : status && strcmp(status, "idle") == 0 ? 'i'
                                               : status && strcmp(status, "dnd") == 0  ? 'd' : 'o';
        cJSON *dm = dm_with(id);
        const char *dm_id = str(dm, "id");
        if (dm_id && strlen(dm_id) < sizeof p->dm)
            snprintf(p->dm, sizeof p->dm, "%s", dm_id);
        int f = 0;
        if (keys[i].dm_ms && now - keys[i].dm_ms < (int64_t)OVL_RECENT_DAYS * 86400000)
            p->flags[f++] = 'r';
        if (dm_id && cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "calls"), dm_id))
            p->flags[f++] = 'c';
        cJSON *list, *s;
        int in_voice = 0;
        cJSON_ArrayForEach(list, voice)
            cJSON_ArrayForEach(s, list)
                in_voice |= str(s, "user_id") && strcmp(str(s, "user_id"), id) == 0;
        if (in_voice)
            p->flags[f++] = 'v';
        snprintf(p->name, sizeof p->name, "%s", display_name(id));
        if (p->status != 'f') { // an offline friend shows no stale activity
            activity_line(pr, p->activity, sizeof p->activity);
            snprintf(p->custom, sizeof p->custom, "%s", str(pr, "custom") ? str(pr, "custom") : "");
        }
        cJSON *u = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), id);
        snprintf(p->ahash, sizeof p->ahash, "%s", str(u, "avatar") ? str(u, "avatar") : "");
    }
}

int chat_dm_channel(const char *user_id, char *out, size_t cap)
{
    int found = 0;
    pthread_mutex_lock(&lock);
    const char *id = tree && user_id ? str(dm_with(user_id), "id") : NULL;
    if (id && strlen(id) < cap) {
        snprintf(out, cap, "%s", id);
        found = 1;
    }
    pthread_mutex_unlock(&lock);
    return found;
}

int chat_lists_snapshot(const char *guild_id, ovl_lists *out)
{
    out->ng = out->nv = out->nf = out->nm = out->np = out->nk = out->friends = out->voice_total = 0;
    out->guild[0] = 0;
    pthread_mutex_lock(&lock);
    if (!tree) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
    cJSON *voice = cJSON_GetObjectItem(tree, "voice"), *g, *c, *s, *list;
    // The servers, and how many people are in their voice channels.
    cJSON *asked = NULL, *first = NULL;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
    {
        const char *id = str(g, "id");
        if (!id || strlen(id) >= sizeof out->g[0].id)
            continue;
        if (guild_id && strcmp(id, guild_id) == 0)
            asked = g;
        if (!first)
            first = g;
        if (out->ng >= OVL_MAX_GUILDS)
            continue;
        ovl_guild *o = &out->g[out->ng++];
        snprintf(o->id, sizeof o->id, "%s", id);
        snprintf(o->icon, sizeof o->icon, "%s", str(g, "icon") ? str(g, "icon") : "");
        snprintf(o->name, sizeof o->name, "%s", str(g, "name") ? str(g, "name") : "Server");
        o->in_voice = 0;
    }
    count_in_voice(out, voice);
    // Who the panel would print without a name: the resolver's, only for a server it was asked for
    // (its own pick or our call's, not the first one by default).
    snprintf(want_panel_guild, sizeof want_panel_guild, "%s", guild_id ? guild_id : "");
    n_want_panel = 0;
    id_set named, friends; // ids with a user object; friends
    idset_init(&named);
    idset_init(&friends);
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "users"))
        idset_add(&named, c->string);
    keep_ids(&friends, cJSON_GetObjectItem(tree, "friends"));
    // The shown server's voice channels, in Discord's order, with who is in each. Every room the
    // account can see is a candidate, empty ones too; when there are more than OVL_MAX_CHANNELS the
    // first ones in Discord's order are kept (ovl35: before, the cap fell on the tree's order).
    long order[OVL_MAX_CHANNELS];
    cJSON *shown = asked ? asked : first; // the asked server, else the first one
    if (shown) {
        snprintf(out->guild, sizeof out->guild, "%s", str(shown, "id"));
        cJSON_ArrayForEach(c, cJSON_GetObjectItem(shown, "rooms"))
        {
            const char *id = str(c, "id");
            if (!id || strlen(id) >= sizeof out->v[0].id)
                continue;
            const long key = room_order(shown, c);
            out->voice_total++; // ovl37: every one counts, kept or not (the panel says "N of M")
            if (out->nv >= OVL_MAX_CHANNELS) {
                if (order[out->nv - 1] <= key)
                    continue; // after the last one kept
                out->nv--;    // the last one kept gives its place
            }
            int at = out->nv++;
            for (; at > 0 && order[at - 1] > key; at--) { // insertion sort: a few dozen rooms at most
                order[at] = order[at - 1];
                out->v[at] = out->v[at - 1];
            }
            order[at] = key;
            ovl_channel *o = &out->v[at];
            memset(o, 0, sizeof *o);
            snprintf(o->id, sizeof o->id, "%s", id);
            snprintf(o->name, sizeof o->name, "%s", str(c, "name") ? str(c, "name") : "Voice");
            o->limit = (int)json_int(c, "user_limit", 0);
            o->bitrate = (int)json_int(c, "bitrate", 0);
        }
        // Who is in each (the count, the short "who" line, and one U record a person, in join order).
        for (int i = 0; i < out->nv; i++) {
            ovl_channel *o = &out->v[i];
            size_t used = 0;
            int names = 0, full = 0; // shown in who; the rest are "+N"
            cJSON_ArrayForEach(s, cJSON_GetObjectItem(voice, o->id))
            {
                o->users++;
                const char *uid = str(s, "user_id");
                if (asked && n_want_panel < CHAT_WANT_PANEL && uid && strlen(uid) < sizeof want_panel[0] && named.ok &&
                    !idset_has(&named, uid) && !was_asked(uid)) {
                    snprintf(want_panel[n_want_panel++], sizeof want_panel[0], "%s", uid);
                    members_wanted = 1;
                }
                if (uid && out->nm < OVL_MAX_MEMBERS && strlen(uid) < sizeof out->m[0].user) {
                    ovl_member *m = &out->m[out->nm++];
                    memset(m, 0, sizeof *m);
                    _Static_assert(sizeof m->channel == sizeof o->id, "ids of one size");
                    memcpy(m->channel, o->id, sizeof m->channel); // both in *out: no snprintf (-Werror=restrict, ASan build)
                    snprintf(m->user, sizeof m->user, "%s", uid);
                    snprintf(m->name, sizeof m->name, "%s", display_name(uid));
                    const int deaf = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_deaf")) || cJSON_IsTrue(cJSON_GetObjectItem(s, "deaf"));
                    const int mute = cJSON_IsTrue(cJSON_GetObjectItem(s, "self_mute")) || cJSON_IsTrue(cJSON_GetObjectItem(s, "mute"));
                    snprintf(m->flags, sizeof m->flags, "%c%s%s", deaf ? 'd' : mute ? 'm' : '-',
                             cJSON_IsTrue(cJSON_GetObjectItem(s, "self_stream")) ? "L" : "",
                             cJSON_IsTrue(cJSON_GetObjectItem(s, "self_video")) ? "C" : "");
                }
                if (full)
                    continue; // only the count goes on
                const int w = snprintf(o->who + used, sizeof o->who - used, "%s%s", names ? ", " : "", display_name(uid));
                if (w > 0 && used + (size_t)w + 5 < sizeof o->who) { // room left for " +NN"
                    used += (size_t)w;
                    names++;
                } else {
                    o->who[used] = 0;
                    full = 1;
                }
            }
            if (o->users > names)
                snprintf(o->who + used, sizeof o->who - used, "%s+%d", names ? " " : "", o->users - names);
        }
    }
    // Friends in a call: a server's voice channel we can see, or a DM call.
    cJSON_ArrayForEach(list, voice)
    {
        const char *chan = list->string;
        if (!chan || strlen(chan) >= sizeof out->f[0].channel)
            continue;
        cJSON_ArrayForEach(s, list)
        {
            const char *uid = str(s, "user_id");
            if (out->nf >= OVL_MAX_FRIENDS || !uid || (me && strcmp(uid, me) == 0) || !idset_has(&friends, uid) ||
                strlen(uid) >= sizeof out->f[0].user)
                continue;
            char where[168] = "", guild[24] = "", server[208] = "", room[208] = ""; // ovl37: whole long names
            char kind = 0;
            cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
                cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, "rooms"))
                    if (!kind && str(c, "id") && strcmp(str(c, "id"), chan) == 0 && str(g, "id") &&
                        strlen(str(g, "id")) < sizeof guild) {
                        snprintf(server, sizeof server, "%s", str(g, "name") ? str(g, "name") : "Server");
                        snprintf(room, sizeof room, "%s", str(c, "name") ? str(c, "name") : "Voice");
                        snprintf(where, sizeof where, "%s \xc2\xb7 %s", str(g, "name") ? str(g, "name") : "Server",
                                 str(c, "name") ? str(c, "name") : "Voice");
                        snprintf(guild, sizeof guild, "%s", str(g, "id"));
                        kind = 'g';
                    }
            cJSON_ArrayForEach(c, cJSON_GetObjectItem(tree, "dms"))
                if (!kind && str(c, "id") && strcmp(str(c, "id"), chan) == 0) {
                    snprintf(where, sizeof where, "%s", str(c, "name") && *str(c, "name") ? str(c, "name") : "Direct call");
                    kind = 'd';
                }
            if (!kind) {
                // ovl35: a channel this account cannot see. Shown, never joinable, and without its name:
                // the server's name when the account is in it, else just "In a voice channel".
                const char *gid = str(s, "guild_id");
                cJSON *in = gid ? guild_of(gid) : NULL;
                const char *sname = in ? str(in, "name") : NULL;
                if (sname)
                    snprintf(server, sizeof server, "%s", sname);
                if (gid && strlen(gid) < sizeof guild)
                    snprintf(guild, sizeof guild, "%s", gid);
                snprintf(where, sizeof where, "%s%sIn a voice channel", sname ? sname : "", sname ? " \xc2\xb7 " : "");
                kind = 'h';
            }
            ovl_friend *f = &out->f[out->nf++];
            memset(f, 0, sizeof *f);
            snprintf(f->user, sizeof f->user, "%s", uid);
            snprintf(f->guild, sizeof f->guild, "%s", guild);
            snprintf(f->channel, sizeof f->channel, "%s", kind == 'h' ? "" : chan);
            snprintf(f->name, sizeof f->name, "%s", display_name(uid));
            snprintf(f->where, sizeof f->where, "%s", where);
            f->kind = kind;
            snprintf(f->server, sizeof f->server, "%s", server);
            snprintf(f->chan_name, sizeof f->chan_name, "%s", room);
            cJSON *u = cJSON_GetObjectItem(cJSON_GetObjectItem(tree, "users"), uid);
            snprintf(f->ahash, sizeof f->ahash, "%s", str(u, "avatar") ? str(u, "avatar") : "");
        }
    }
    roster(out, me);
    idset_free(&named);
    idset_free(&friends);
    pthread_mutex_unlock(&lock);
    return 1;
}

// "2026-11-06T18:14:03.123000+00:00" as seconds since the epoch; 0 when it is not one.
static time_t iso_time(const char *s)
{
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    return timegm(&tm); // Discord's timestamps are UTC (an offset of +00:00)
}

int chat_msg_read(cJSON *m, chat_msg *out)
{
    memset(out, 0, sizeof *out);
    const char *id = str(m, "id"), *channel = str(m, "channel_id"), *at = str(m, "timestamp");
    cJSON *author = cJSON_GetObjectItem(m, "author");
    const int type = (int)json_int(m, "type", 0);
    if (!id || !channel || !str(author, "id") || (type != 0 && type != 19) || strlen(id) >= sizeof out->id ||
        strlen(channel) >= sizeof out->channel || strlen(str(author, "id")) >= sizeof out->author)
        return 0;
    snprintf(out->id, sizeof out->id, "%s", id);
    snprintf(out->channel, sizeof out->channel, "%s", channel);
    snprintf(out->author, sizeof out->author, "%s", str(author, "id"));
    const char *name = str(cJSON_GetObjectItem(m, "member"), "nick");
    if (!name)
        name = str(author, "global_name") ? str(author, "global_name") : str(author, "username");
    snprintf(out->name, sizeof out->name, "%s", name ? name : "Someone");
    snprintf(out->avatar, sizeof out->avatar, "%s", str(author, "avatar") ? str(author, "avatar") : "");
    out->at = iso_time(at);
    pthread_mutex_lock(&lock);
    if (tree) {
        const char *guild = str(m, "guild_id");
        char own[24] = "";
        if (!guild) { // REST messages carry no server: the channel's tells
            cJSON *g, *c;
            cJSON_ArrayForEach(g, cJSON_GetObjectItem(tree, "guilds"))
                for (int pass = 0; pass < 2; pass++) // text channels, then voice rooms (their own text chat)
                    cJSON_ArrayForEach(c, cJSON_GetObjectItem(g, pass ? "rooms" : "channels"))
                        if (str(c, "id") && strcmp(str(c, "id"), channel) == 0 && str(g, "id"))
                            snprintf(own, sizeof own, "%s", str(g, "id"));
            guild = own[0] ? own : NULL;
            if (guild) // the checks below (roles, suppressed mentions) read it from the message
                cJSON_AddStringToObject(m, "guild_id", guild);
        }
        const char *me = str(cJSON_GetObjectItem(tree, "me"), "id");
        out->mine = me && strcmp(me, str(author, "id")) != 0 && mentions_me(m, me);
        // Our own mention is the "@you" chip, not part of the text.
        char *content = strdup(str(m, "content") ? str(m, "content") : "");
        char tag[40];
        for (int form = 0; content && out->mine && form < 2; form++) {
            snprintf(tag, sizeof tag, form ? "<@!%s>" : "<@%s>", me);
            for (char *at; (at = strstr(content, tag));) {
                const size_t cut = strlen(tag) + (at[strlen(tag)] == ' '); // and the space after it
                memmove(at, at + cut, strlen(at + cut) + 1);
            }
        }
        plain_text(content, guild_of(guild), out->text, sizeof out->text);
        free(content);
    } else
        snprintf(out->text, sizeof out->text, "%s", str(m, "content") ? str(m, "content") : "");
    pthread_mutex_unlock(&lock);
    if (!out->text[0])
        snprintf(out->text, sizeof out->text, "%s",
                 cJSON_GetArraySize(cJSON_GetObjectItem(m, "sticker_items")) > 0 ? "Sticker"
                 : cJSON_GetArraySize(cJSON_GetObjectItem(m, "attachments")) > 0 ? "Attachment" : "Embed");
    return 1;
}
