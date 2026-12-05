// Chat state for the UI: guild/channel/DM lists from READY and recent message events.
// Thread-safe: the gateway thread writes, the web thread reads.
#pragma once
#include <cJSON.h>
#include <time.h>

void chat_set_token(const char *token);
void chat_token(char *out, size_t cap); // a copy: "" once the session is reset
// The JSON body of a new message in channel_id (content, nonce, tts false, flags 0, mobile_network_type;
// nonce, sticker and reply_to optional, NULL to leave out). Caller frees. Shared by the web API and the overlay.
char *chat_message_json(const char *channel_id, const char *content, const char *nonce, const char *sticker,
                        const char *reply_to);
void chat_reset(void);        // the account is gone (another console user's is next)

// Every gateway dispatch: READY builds the account, the rest keep it current
// (presence, voice states, read state, DMs) and feed the message event ring.
void chat_dispatch(const char *type, cJSON *d);
// Op 8 (Request Guild Members) bodies for people in a server voice channel whose user object the
// tree lacks and somebody is looking at: those the app named (chat_focus_members), the call we are
// in, the in-game panel's Voice tab; of no other server. [{"guild_id", "user_ids": [...],
// "presences": false}], batches of up to 100 ids of one server. At most CHAT_MEMBERS_INFLIGHT_MAX
// requests are unanswered at once (an answer, or 10 s, frees the place) and 40 go a minute. An id
// is asked for once a session (READY starts over). Empty when nobody new is unknown. The
// GUILD_MEMBERS_CHUNK answers fill users, count toward the server's members_resolved (logged with
// members_requested, resolve_ms and in_flight) and raise a "MEMBERS" event so the app refreshes at
// once. Caller frees.
#define CHAT_MEMBERS_INFLIGHT_MAX 8
cJSON *chat_voice_member_requests(void);
// The app shows this server (selected on its rail). Until it names people with chat_focus_members
// (an app that cannot), all of the server's unknown voice members are asked for.
void chat_focus_guild(const char *guild_id);
// ... and shows these people of it: user ids, comma separated, anything else (or none) names nobody.
void chat_focus_members(const char *guild_id, const char *ids);
// Op 8 requests sent and not answered yet; peak (may be NULL): the most at once this session.
int chat_members_in_flight(int *peak);
// 1 when a round of op 8 is due (new unknown people on screen, a focus, more than fitted), paced
// 1 s apart and only with a place free. The gateway thread asks between reads.
int chat_members_wanted(void);
// A server's counters: ids asked for, answered, and ms from the first ask to the latest answer
// (-1 before one). Returns 0 when nothing was asked for it this session.
int chat_member_counts(const char *guild_id, int *requested, int *resolved, long long *resolve_ms);

// {"me", "guilds", "dms", "users", "friends", "presence", "voice", "reads", "calls", "my_voice"}; caller frees
char *chat_tree_json(void); // with "version": chat_tree_version() when it was made
long chat_tree_version(void); // -1 before READY
// The account's id into out. 0 until READY: the "not signed in" check of the voice routes.
int chat_me_id(char *out, size_t cap);
// 1 when a call exists in this DM (ringing or running), from the calls entries.
int chat_call_active(const char *channel_id);
// The one-to-one DM with user_id (its channel id into out). 0 when there is none yet (ovl35: the
// overlay's Friends tab opens one first).
int chat_dm_channel(const char *user_id, char *out, size_t cap);
// The call in channel_id for the in-game overlay: its name (the room, a group DM's name, or
// the other person) into name, and the others in it (not us) into out. Returns how many.
typedef struct {
    char id[24];
    char name[64];
    char avatar[40]; // the avatar hash, "" for Discord's default picture
    int muted, deaf; // self or server
    // The participant actions (the app's call view and the overlay panel): this console's own
    // playback of them (user_audio.h: ua_set changes it) and whether Add friend applies.
    int volume;     // 0..200 %, 100 as received
    int local_mute; // muted for me
    int is_friend, request_out; // a friend already; our request waits for them
    int live, cam; // their voice state's self_stream (Go Live) and self_video (camera on)
} chat_person;
int chat_call_people(const char *channel_id, char *name, size_t name_cap, chat_person *out, int max);
// Go Live (self_stream) and camera (self_video) of user_id in our current voice channel (my_voice),
// from the same voice state records chat_call_people reads. Returns 1 when user_id is in that
// channel; 0 (and both 0) when not, or before READY. live or cam may be NULL.
int chat_voice_media(const char *user_id, int *live, int *cam);
// Where a message worth an alert goes (not quiet, not muted), and a ring: who and where,
// what, the sender's avatar URL, urgent for a ring. main.c: app_alert (notify.h).
void chat_set_alert(void (*sink)(const char *context, const char *text, const char *icon, int urgent));
char *chat_events_json(long since, int wait_ms); // {"next":N, "events":[...]}; waits up to wait_ms for one; caller frees

// Every new, edited or deleted message after the tree took it (gateway thread, no lock held; d is only
// valid during the call). mention: a new message that counts as a mention (we are mentioned, or a DM).
void chat_set_message_sink(void (*sink)(const char *type, cJSON *d, int mention));
// Where a channel is, for the in-game overlay: the server's name ("" for a DM), the channel's name (a DM:
// the other person, or the group's name), voice for a voice channel's own text chat, and for a one-to-one
// DM the person's id and avatar hash. 0 when the channel is not in the tree.
typedef struct {
    char server[64], name[64];
    int dm, voice;
    char user[24], avatar[40];
} chat_place;
int chat_place_of(const char *channel_id, chat_place *out);
// A message object (REST or gateway) as the overlay lists it: plain text (mentions as names), the sender,
// the time, and mine: it mentions the account (not our own message). 0 for what is not a plain message.
typedef struct {
    char id[24], channel[24], author[24], name[48], avatar[40], text[160];
    time_t at;
    int mine;
} chat_msg;
int chat_msg_read(cJSON *m, chat_msg *out);

// The in-game overlay's Voice tab, in one pass under the lock (no JSON of the whole tree): the servers
// (with how many people are in their voice), the voice channels of guild_id (the first server when
// guild_id is NULL or not one of ours; its id into out->guild) in Discord's order with who is in each,
// and the friends in a call we can see (avatar hashes in ahash). out->rev, current and status are the
// caller's. 0 before READY.
#include "overlay_lists.h"
int chat_lists_snapshot(const char *guild_id, ovl_lists *out);
