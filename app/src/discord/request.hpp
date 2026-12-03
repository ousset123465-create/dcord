// ps5-discord - What screens ask the client to do. The app passes these on to
// the core client (console) or applies them to the sample account (host).
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace discord
{

struct Request
{
    enum class Kind
    {
        browser_login, // open Discord and import its session on-console
        browser_cancel,
        open_channel, // load history and subscribe to the guild
        load_older,   // the next page of history above what is loaded
        send,         // post content to channel_id, or a sticker (sticker_id) on its own
        react,        // add (or remove) emoji to message_id in channel_id: Unicode, or a server's name:id
        open_dm,      // find or create the DM with user_id (Snapshot::dm_by_user)
        prefetch,     // load history ahead of an open, without marking it read
        edit,         // replace message_id's content (the account's own message)
        remove,       // delete message_id (the account's own message)
        load_sticker_packs, // Discord's own sticker packs, for the picker (Snapshot::sticker_packs)
        remoteplay_pair, // pair Go Live's Remote Play for console user user_id ("" on screen): content = the PIN or ""
        remoteplay_unpair, // forget user_id's pairing
        remoteplay_use, // Go Live runs as console user user_id
        relay_pick, // enable in-game voice: content = output or input; core commits the preference
        overlay_reload, // restart the system UI and load the in-game overlay again
        bt, // the headset: content = power (on), scan, connect or forget (user_id = the address), disconnect
        voice_join,   // join a server voice channel: guild_id, channel_id
        voice_call,   // join a DM's call, ringing the other side: channel_id
        voice_answer, // join a DM's call that rings us: channel_id
        voice_decline,// stop ringing us in channel_id
        voice_leave,  // leave whatever we are in
        voice_set,    // self mute and deafen: mute, deaf
        voice_output, // the call's audio while the app is on screen: tv, or the USB controller
        voice_broadcast, // Go Live on or off: on
        voice_user,   // one participant, for this console only: user_id, value = volume 0..200, mute = muted for me
        video_watch,  // the call view shows user_id's camera (sent every frame while it does; "" stops)
        add_friend,   // send user_id a friend request
        focus_guild,  // the server now on screen (guild_id, "" for Home): its voice members are resolved first
        voice_note_start,  // L2 went down in a chat: start recording a voice message (the mic, main.cpp)
        voice_note_cancel, // the recording is dropped (Circle, too short)
        voice_note_send,   // L2 let go: send the recording (pcm, filled in by main.cpp) to channel_id
        voice_note_play,   // play (or stop, when it is the one playing) the voice message at content (its URL)
        mic_test,     // Settings' microphone test: on, sent every frame while it runs; off ends it. main.cpp only
        audio_scan,   // a screen with the USB audio status was entered, or Refresh: the core scans USB now
        audio_watch,  // a screen shows the USB audio status: /api/voice each second (sent every frame, no queue)
        set_pref,     // a console-side setting (Prefs): content = its key, value
        sign_out,     // end the session with Discord and forget it on the console
        quit,         // stop the core (no alerts or calls) and close the app
        reconnect,    // Retry now: the core ends its wait before the next attempt
        update_check, // ask the core to look for a new version: on = from Settings (force)
        update_start, // download and unpack the offered version
        update_apply, // swap the files in; the core answers 200 and the app closes itself
        update_restore, // the previous version back: as update_apply
        // UI batch (discord/ui_actions.hpp builds these):
        friend_remove, // ignore a request to us or cancel ours: user_id (core: /api/friend {"remove": true})
        mod_member,    // moderator action: guild_id, user_id, content = mute|deafen|move|kick, on, channel_id (move)
        profile_set,   // the account's profile: key = global_name|status|custom_status, content = the value
        video_tiles,   // the call grid's video plan "id:w:h;..." in content (discord/call_grid.hpp); taken by submit
    };
    Kind kind = Kind::open_channel;
    std::string guild_id; // empty for a DM
    std::string channel_id;
    std::string content;
    std::string reply_to; // message id this answers, or empty
    std::string message_id;
    std::string emoji;    // a Unicode emoji, for react
    std::string user_id;  // for open_dm
    std::string nonce;    // set by the client for send: matches the gateway's echo
    bool mute = false;    // voice_set
    bool deaf = false;    // voice_set
    bool tv = false;      // voice_output
    bool on = false;      // voice_broadcast
    bool remove = false;  // react: take this account's reaction off
    std::string sticker_id;   // send: a sticker instead of text
    std::string sticker_name;
    int sticker_format = 1;
    int value = 0;        // set_pref
    std::string key;      // profile_set: which field
    std::shared_ptr<const std::vector<std::int16_t>> pcm; // voice_note_send: mono S16 48 kHz
};

} // namespace discord
