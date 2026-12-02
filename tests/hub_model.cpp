// SPDX-License-Identifier: AGPL-3.0-or-later
// The Hub's lists from the core's tree, through the client's apply_tree (as on the console):
// server order from folders / guild_positions / arrival, folders open and closed, channels by
// category and position with empty voice channels, collapse, stability across refreshes and
// unrelated changes, friends by status with Discord's activity line, DMs latest first.
#include "../app/src/discord/client.cpp"
#include "../app/src/screens/hub_model.hpp"
#include "../app/src/audio/voice_note_player.hpp"

#include <cassert>
#include <cstdio>

namespace hui::sys
{
void log(const char *, ...) {}
} // namespace hui::sys

namespace discord
{
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    if (snapshot.me.id == id)
        return &snapshot.me;
    for (const User &user : snapshot.friends)
        if (user.id == id)
            return &user;
    return nullptr;
}
const Guild *find_guild(const Snapshot &snapshot, const std::string &id)
{
    for (const Guild &g : snapshot.guilds)
        if (g.id == id)
            return &g;
    return nullptr;
}
std::size_t emoji_length(std::string_view, std::size_t) { return 0; }
bool render_lottie(const std::string &, int, FrameSheet &, int) { return false; }
bool decode_gif(const std::string &, FrameSheet &) { return false; }
} // namespace discord

extern "C"
{
stbi_uc *stbi_load_from_memory(stbi_uc const *, int, int *, int *, int *, int) { return nullptr; }
void stbi_image_free(void *) {}
}

using discord::json;
using screens::hub::ChannelRow;
using screens::hub::RailItem;

namespace
{

// Snowflakes whose timestamps order as n does.
std::string flake(int n)
{
    return std::to_string((static_cast<unsigned long long>(1000000 + n) << 22));
}

json channel(const std::string &id, int type, const std::string &name, double position, const std::string &parent = {},
             int last = 0)
{
    json c = {{"id", id}, {"type", type}, {"name", name}, {"position", position}};
    c["parent_id"] = parent.empty() ? json(nullptr) : json(parent);
    if (type != 2 && type != 4)
        c["last_message_id"] = last ? json(flake(last)) : json(nullptr);
    return c;
}

// The server "100" with two categories out of position order, channels shuffled, an empty and
// an occupied voice channel. reversed: the same data in another array order.
json guild_a(bool reversed, double chat_pos = 0, int general_last = 10)
{
    json channels = json::array({
        channel("11", 4, "Category X", 1),
        channel("12", 4, "Category Y", 0),
        channel("21", 0, "general", 5, "", general_last),
        channel("22", 0, "x-text", 2, "11", 3),
        channel("23", 0, "rules", 1, "12", 2),
        channel("24", 0, "chat", chat_pos, "12", 4),
        channel("25", 5, "news", 3, "12", 1),
    });
    json rooms = json::array({
        channel("31", 2, "Empty VC", 0, "11"),
        channel("32", 2, "Lounge", 0, "12"),
        channel("33", 2, "Top VC", 9, ""),
    });
    rooms[0]["user_limit"] = 4;
    if (reversed)
    {
        std::reverse(channels.begin(), channels.end());
        std::reverse(rooms.begin(), rooms.end());
    }
    return {{"id", "100"}, {"name", "Alpha"}, {"channels", channels}, {"rooms", rooms}};
}

json tree(bool reversed = false, double chat_pos = 0, int general_last = 10, bool folders = true)
{
    json t;
    t["me"] = {{"id", "1"}, {"username", "me"}};
    t["users"] = {{"2", {{"id", "2"}, {"username", "zed"}}},
                  {"3", {{"id", "3"}, {"username", "amy"}}},
                  {"4", {{"id", "4"}, {"username", "Bob"}}},
                  {"5", {{"id", "5"}, {"username", "cat"}}},
                  {"6", {{"id", "6"}, {"username", "dan"}}},
                  {"7", {{"id", "7"}, {"username", "eve"}}}};
    t["friends"] = {"2", "3", "4", "5", "6"};
    t["requests_in"] = {"7"};
    t["requests_out"] = json::array();
    t["presence"] = {{"2", {{"status", "online"}, {"activity", "Spotify"}, {"activity_type", 2}}},
                     {"3", {{"status", "online"}, {"custom", "brb"}, {"activity", "Game"}}},
                     {"4", {{"status", "idle"}}},
                     {"5", {{"status", "dnd"}, {"activity", "Chess"}}}};
    t["voice"] = {{"32", json::array({{{"user_id", "3"}}})}};
    json g200 = {{"id", "200"}, {"name", "Beta"}, {"channels", json::array()}, {"rooms", json::array()}};
    json g300 = {{"id", "300"}, {"name", "Gamma"}, {"channels", json::array()}, {"rooms", json::array()}};
    json g400 = {{"id", "400"}, {"name", "Delta"}, {"channels", json::array()}, {"rooms", json::array()}};
    t["guilds"] = reversed ? json::array({g400, g300, g200, guild_a(true, chat_pos, general_last)})
                           : json::array({guild_a(false, chat_pos, general_last), g200, g300, g400});
    if (folders)
    {
        t["folders"] = json::array({{{"id", nullptr}, {"name", nullptr}, {"color", nullptr}, {"guilds", {"300"}}},
                                    {{"id", "77"}, {"name", "Games"}, {"color", 0x33aa55}, {"guilds", {"100", "200"}}}});
        t["guild_positions"] = json::array();
    }
    t["dms"] = json::array({
        {{"id", "501"}, {"type", 1}, {"last_message_id", flake(5)}, {"recipient_ids", {"2"}}},
        {{"id", "502"}, {"type", 3}, {"last_message_id", flake(9)}, {"recipient_ids", {"3", "4"}}, {"name", "Squad"}},
        {{"id", "503"}, {"type", 1}, {"last_message_id", flake(7)}, {"recipient_ids", {"5"}}},
    });
    t["reads"] = json::object();
    t["calls"] = {{"503", {{"ringing", json::array()}}}};
    return t;
}

std::vector<std::string> ids(const std::vector<ChannelRow> &rows)
{
    std::vector<std::string> out;
    for (const ChannelRow &r : rows)
        out.push_back(r.id);
    return out;
}

std::vector<std::string> guild_ids(const discord::Snapshot &s)
{
    std::vector<std::string> out;
    for (const discord::Guild &g : s.guilds)
        out.push_back(g.id);
    return out;
}

} // namespace

int main()
{
    discord::Snapshot s;
    discord::apply_tree(s, tree());

    // Servers: Delta (in no folder: first), Gamma (a lone server), the Games folder (Alpha, Beta).
    assert((guild_ids(s) == std::vector<std::string>{"400", "300", "100", "200"}));
    std::vector<RailItem> rail = screens::hub::rail_items(s, {});
    assert(rail.size() == 4 && rail[0].kind == RailItem::Kind::home && rail[1].id == "400" && rail[2].id == "300");
    assert(rail[3].kind == RailItem::Kind::folder && rail[3].id == "77" && !rail[3].open);
    assert(screens::hub::folder_label(s, s.folders[1]) == "Games" && s.folders[1].has_color &&
           s.folders[1].color == 0x33aa55);
    rail = screens::hub::rail_items(s, {"77"});
    assert(rail.size() == 6 && rail[3].open && rail[4].id == "100" && rail[4].in_folder && rail[5].id == "200");
    // The same data in another order: the same list.
    discord::Snapshot again;
    discord::apply_tree(again, tree(true));
    assert(guild_ids(again) == guild_ids(s));
    // Without folders: guild_positions; with neither, the order the core sent.
    json legacy = tree(false, 0, 10, false);
    legacy["guild_positions"] = {"200", "400", "100", "300"};
    discord::Snapshot old;
    discord::apply_tree(old, legacy);
    assert((guild_ids(old) == std::vector<std::string>{"200", "400", "100", "300"}));
    discord::apply_tree(old, tree(false, 0, 10, false));
    assert((guild_ids(old) == std::vector<std::string>{"100", "200", "300", "400"}));
    puts("hub rail: folders in order, servers in no folder first, folder open/closed, legacy guild_positions, "
         "arrival order fallback, stable under reordered input passed");

    // Channels: no category first (general, then the voice Top VC), then Category Y (position 0):
    // chat, rules, news (text by position), Lounge with Amy in it; then Category X: x-text, the
    // empty voice channel.
    const discord::Guild *alpha = discord::find_guild(s, "100");
    assert(alpha);
    std::vector<ChannelRow> rows = screens::hub::channel_rows(s, *alpha, {});
    const std::vector<std::string> expected = {"21", "33", "12", "24", "23", "25", "32", "3", "11", "22", "31"};
    assert(ids(rows) == expected);
    assert(rows[1].kind == ChannelRow::Kind::voice && rows[1].count == 0);
    assert(rows[2].kind == ChannelRow::Kind::category && rows[2].name == "Category Y" && rows[2].count == 4);
    assert(rows[5].announcement);
    assert(rows[6].kind == ChannelRow::Kind::voice && rows[6].count == 1 && rows[7].kind == ChannelRow::Kind::member &&
           rows[7].name == "amy" && !rows[7].focusable());
    assert(rows[10].kind == ChannelRow::Kind::voice && rows[10].name == "Empty VC" && rows[10].count == 0 &&
           rows[10].limit == 4);
    // Reordered input, and a new message in #general: nothing moves.
    discord::apply_tree(again, tree(true, 0, 99));
    assert(ids(screens::hub::channel_rows(again, *discord::find_guild(again, "100"), {})) == expected);
    // Someone leaves the Lounge: only their row goes.
    json left = tree();
    left["voice"] = json::object();
    discord::apply_tree(again, left);
    std::vector<std::string> no_amy = expected;
    no_amy.erase(no_amy.begin() + 7);
    assert(ids(screens::hub::channel_rows(again, *discord::find_guild(again, "100"), {})) == no_amy);
    // A real position change does move it: chat to position 9 goes after news.
    discord::apply_tree(again, tree(false, 9));
    rows = screens::hub::channel_rows(again, *discord::find_guild(again, "100"), {});
    assert((ids(rows) == std::vector<std::string>{"21", "33", "12", "23", "25", "24", "32", "3", "11", "22", "31"}));
    // Collapsed Category Y hides its channels; the voice channel we are in stays.
    rows = screens::hub::channel_rows(s, *alpha, {"12"});
    assert((ids(rows) == std::vector<std::string>{"21", "33", "12", "11", "22", "31"}));
    assert(rows[2].collapsed);
    s.voice.state = discord::VoiceState::connected;
    s.voice.channel_id = "32";
    rows = screens::hub::channel_rows(s, *alpha, {"12"});
    assert((ids(rows) == std::vector<std::string>{"21", "33", "12", "32", "3", "11", "22", "31"}));
    assert(rows[3].connected);
    s.voice = {};
    puts("hub channels: categories by position, text before voice by position, uncategorised on top, empty voice "
         "channels with counts and limits, occupants listed, collapse keeps the connected call, stable across "
         "reordered input / new messages / leaves, moves only on a position change passed");

    // Friends: Online (amy, zed), Idle (Bob), Do Not Disturb (cat), Offline (dan), names A to Z.
    std::vector<screens::hub::FriendGroup> groups = screens::hub::friend_groups(s);
    assert(groups.size() == 4);
    assert(std::string(groups[0].label) == "Online" && groups[0].people.size() == 2);
    assert(groups[0].people[0]->name == "amy" && groups[0].people[1]->name == "zed");
    assert(std::string(groups[1].label) == "Idle" && groups[1].people[0]->name == "Bob");
    assert(std::string(groups[2].label) == "Do Not Disturb" && groups[2].people[0]->name == "cat");
    assert(std::string(groups[3].label) == "Offline" && groups[3].people[0]->name == "dan");
    // The line under the name: custom status first, then voice, then the activity in its words.
    assert(screens::hub::activity_line(*groups[0].people[0]) == "brb");
    assert(screens::hub::activity_line(*groups[0].people[1]) == "Listening to Spotify");
    assert(screens::hub::activity_line(*groups[2].people[0]) == "Playing Chess");
    discord::User in_voice = *groups[1].people[0];
    in_voice.voice_room = "Lounge";
    assert(screens::hub::activity_line(in_voice) == "In voice · Lounge");
    assert(screens::hub::friend_rows(s).size() == 4 + 5);
    assert(s.requests_in.count("7") && s.requests_out.empty());
    puts("hub friends: Online/Idle/Do Not Disturb/Offline groups, A-Z within, custom status > voice > activity "
         "(Listening to/Playing), friend requests passed");

    // Active Now: amy in the Lounge (joinable, with her game), then cat playing, then zed listening;
    // Bob (idle, nothing) and dan (offline) are not in it.
    std::vector<screens::hub::ActiveRow> active = screens::hub::active_now(s);
    assert(active.size() == 3);
    assert(active[0].user->name == "amy" && active[0].in_voice && active[0].joinable() && active[0].guild_id == "100" &&
           active[0].channel_id == "32" && active[0].line.rfind("In Lounge", 0) == 0 &&
           active[0].line.find("Playing Game") != std::string::npos);
    assert(active[1].user->name == "cat" && !active[1].joinable() && active[1].line == "Playing Chess");
    assert(active[2].user->name == "zed" && active[2].line == "Listening to Spotify");
    std::vector<screens::hub::HomeRow> home = screens::hub::home_rows(s);
    // Friend requests first, one closed row (the tree has one request to us, from 7), then Active Now
    // and the friends who are online; dan, offline, is behind the closed Offline row.
    using Kind = screens::hub::HomeRow::Kind;
    assert(home.size() == 1 + 1 + 3 + 4 + 4 && home[0].kind == Kind::section &&
           std::string(home[0].label) == "Friend requests" && home[0].count == 1 && !home[0].open &&
           home[0].focusable() && home[1].kind == Kind::header && home[2].kind == Kind::active &&
           home[5].kind == Kind::header && home.back().kind == Kind::section &&
           std::string(home.back().label) == "Offline" && home.back().count == 1);
    screens::hub::HomeSections open;
    open.toggle(screens::hub::Section::requests);
    open.toggle(screens::hub::Section::offline);
    home = screens::hub::home_rows(s, open);
    assert(home.size() == 2 + 1 + 3 + 4 + 5 && home[1].kind == Kind::request && home[1].request.user_id == "7" &&
           home[1].request.incoming && home[1].focusable() && home.back().kind == Kind::person);
    // Song details and Go Live come through from the core's fields.
    json richer = tree();
    richer["presence"]["2"]["activity_details"] = "Song title";
    richer["voice"]["32"][0]["self_stream"] = true;
    discord::Snapshot rich;
    discord::apply_tree(rich, richer);
    active = screens::hub::active_now(rich);
    assert(active[0].live && active[0].line.rfind("Live in Lounge", 0) == 0);
    assert(active[2].line == "Listening to Spotify · Song title");
    // Nobody up to anything: one quiet row, not an empty section.
    json quiet = tree();
    quiet["voice"] = json::object();
    quiet["presence"] = json::object();
    discord::Snapshot calm;
    discord::apply_tree(calm, quiet);
    assert(screens::hub::active_now(calm).empty());
    home = screens::hub::home_rows(calm);
    assert(home[1].count == 0 && home[2].kind == screens::hub::HomeRow::Kind::active_empty && !home[2].focusable());
    puts("hub active now: voice first with Join (server, channel), live, playing, listening with details, quiet "
         "state passed");

    // DMs: latest first (Squad 9, cat 7, zed 5); the group DM has no single avatar; the call shows.
    std::vector<screens::hub::DmRow> dms = screens::hub::dm_rows(s);
    assert(dms.size() == 3 && dms[0].channel_id == "502" && dms[1].channel_id == "503" && dms[2].channel_id == "501");
    assert(dms[0].group && dms[0].title == "Squad" && dms[0].user_id.empty());
    assert(!dms[1].group && dms[1].user_id == "5" && dms[1].in_call);
    assert(!dms[2].in_call);
    puts("hub DMs: latest activity first, group DMs, calls marked passed");

    // ---- 1. people in voice not known yet: "Loading…", then their name; the app's counters ----
    {
        json t = tree();
        t["voice"]["32"] = json::array({{{"user_id", "3"}}, {{"user_id", "900"}}, {{"user_id", "901"}}});
        discord::Snapshot v;
        discord::apply_tree(v, t);
        discord::MemberTracker tracker;
        tracker.focus("100", 1000);
        assert(tracker.update(v, 1100).empty()); // two waiting: nothing to log yet
        assert(tracker.requested() == 2 && tracker.waiting() == 2);
        std::vector<ChannelRow> rows = screens::hub::channel_rows(v, v.guilds[2], {});
        int loading = 0;
        for (const ChannelRow &r : rows)
            if (r.kind == ChannelRow::Kind::member && (r.id == "900" || r.id == "901"))
            {
                assert(r.loading && r.name == "Loading…"); // not "Someone", not another person's name
                ++loading;
            }
            else if (r.kind == ChannelRow::Kind::member)
                assert(!r.loading && r.name == "amy");
        assert(loading == 2);
        assert(discord::unknown_voice_members(v, "100").size() == 2);
        // One arrives (the core's GUILD_MEMBERS_CHUNK filled users): its row repaints with the name.
        t["users"]["900"] = {{"id", "900"}, {"username", "nina"}, {"global_name", "Nina"}, {"avatar", "abc"}};
        discord::apply_tree(v, t);
        assert(tracker.update(v, 1300).empty() && tracker.resolved() == 1 && tracker.waiting() == 1);
        rows = screens::hub::channel_rows(v, v.guilds[2], {});
        for (const ChannelRow &r : rows)
            if (r.id == "900")
                assert(!r.loading && r.name == "Nina");
        const discord::User *nina = discord::find_user(v, "900");
        assert(nina && nina->username == "nina" && nina->avatar_url.find("/avatars/900/abc.png") != std::string::npos);
        // The last one: logged with members_requested / members_resolved / resolve_ms.
        t["users"]["901"] = {{"id", "901"}, {"username", "omar"}};
        discord::apply_tree(v, t);
        const std::string line = tracker.update(v, 1750);
        assert(line == "members guild=100 members_requested=2 members_resolved=2 resolve_ms=750");
        assert(tracker.update(v, 1800).empty()); // once
        // A server whose people are all known (the people cache, or the tree): logged at once.
        discord::MemberTracker known;
        known.focus("100", 0);
        assert(known.update(v, 5) ==
               "members guild=100 members_requested=0 members_resolved=0 resolve_ms=0 (all known)");
        puts("hub members: unknown voice members as Loading… (not Someone), repaint with name and avatar as each "
             "arrives, members_requested/members_resolved/resolve_ms logged once passed");
    }

    // ---- 2. the rail's voice badge: people in a server's voice channels, live ----
    {
        json t = tree();
        discord::Snapshot v;
        discord::apply_tree(v, t);
        const discord::Guild &alpha = v.guilds[2]; // amy in Lounge
        assert(alpha.id == "100" && screens::hub::guild_voice(v, alpha).people == 1);
        assert(screens::hub::guild_voice(v, alpha).active() && !screens::hub::guild_voice(v, alpha).mine);
        assert(!screens::hub::guild_voice(v, v.guilds[0]).active()); // Delta: nobody, no badge
        assert(screens::hub::folder_voice(v, v.folders[1]).people == 1); // the closed Games folder shows it
        assert(screens::hub::voice_tooltip(screens::hub::guild_voice(v, alpha)) == "1 in voice");
        // We join Lounge: green ("mine"), the tooltip says so.
        t["voice"]["32"].push_back({{"user_id", "1"}});
        discord::apply_tree(v, t);
        v.voice.state = discord::VoiceState::connected;
        v.voice.channel_id = "32";
        v.voice.guild_id = "100";
        const screens::hub::GuildVoice mine = screens::hub::guild_voice(v, v.guilds[2]);
        assert(mine.people == 2 && mine.mine && mine.channel_id == "32");
        assert(screens::hub::voice_tooltip(mine) == "In call · 2 in voice");
        // Everyone leaves: no badge.
        t["voice"] = json::object();
        discord::apply_tree(v, t);
        v.voice = discord::Voice{};
        assert(!screens::hub::guild_voice(v, v.guilds[2]).active() && !screens::hub::folder_voice(v, v.folders[1]).active());
        assert(screens::hub::voice_tooltip(screens::hub::guild_voice(v, v.guilds[2])).empty());
        puts("hub rail voice badge: counts per server and closed folder, mine when we are in, gone when empty, "
             "tooltip text passed");
    }

    // ---- 5. the call timer: local clock from the connection, reset on leave or move ----
    {
        discord::CallClock clock;
        discord::Voice v;
        v.channel_id = "32";
        v.state = discord::VoiceState::joining;
        assert(clock.observe(v, 1000) == 0); // not connected yet: no timer
        v.state = discord::VoiceState::connected;
        v.since_ms = 1; // a server/core time is ignored
        assert(clock.observe(v, 5000) == 5000);
        v.connected_steady_ms = 5000;
        assert(discord::call_timer(v, 5000 + 7000) == "0:07");
        assert(discord::call_timer(v, 5000 + 61000) == "1:01");
        assert(discord::call_timer(v, 5000 + 3723000) == "1:02:03");
        assert(discord::call_timer(v, 12000, "32") == "0:07" && discord::call_timer(v, 12000, "33").empty());
        // A voice reconnect in the same channel keeps counting.
        v.state = discord::VoiceState::connecting;
        assert(clock.observe(v, 9000) == 0);
        v.state = discord::VoiceState::connected;
        assert(clock.observe(v, 9500) == 5000);
        // Leave and rejoin: from zero again.
        v.state = discord::VoiceState::idle;
        assert(clock.observe(v, 20000) == 0);
        v.state = discord::VoiceState::connected;
        assert(clock.observe(v, 30000) == 30000);
        // Moved to another channel: from zero.
        v.channel_id = "31";
        assert(clock.observe(v, 40000) == 40000);
        v.connected_steady_ms = 0;
        assert(discord::call_timer(v, 50000).empty()); // the client clears it when not connected
        puts("call timer: local steady clock from connected, ignores server time, survives reconnect, resets on "
             "leave/move, m:ss and h:mm:ss passed");
    }

    // ---- 4. received voice messages: parsed as such, with length and waveform; the player ----
    {
        json m = {{"id", flake(50)}, {"channel_id", "501"}, {"content", ""}, {"flags", 8192},
                  {"author", {{"id", "2"}, {"username", "zed"}}},
                  {"attachments", json::array({{{"filename", "voice-message.ogg"},
                                                {"url", "https://cdn.discordapp.com/attachments/1/2/voice-message.ogg"},
                                                {"proxy_url", "https://media.discordapp.net/attachments/1/2/voice-message.ogg"},
                                                {"content_type", "audio/ogg"}, {"size", 4096},
                                                {"duration_secs", 3.48}, {"waveform", "AP8A/w=="}}})}};
        discord::Message msg = discord::message_from(m, "1");
        assert(msg.attachments.size() == 1);
        const discord::Attachment &a = msg.attachments[0];
        assert(a.voice && !a.image && a.duration_s > 3.47 && a.duration_s < 3.49);
        assert((a.waveform == std::vector<std::uint8_t>{0, 255, 0, 255}));
        assert(a.url == "https://cdn.discordapp.com/attachments/1/2/voice-message.ogg"); // the file, not the proxy
        // A live event without flags (older cores): an Ogg with a length still is one.
        m.erase("flags");
        assert(discord::message_from(m, "1").attachments[0].voice);
        // A plain Ogg file without a length is a file.
        m["attachments"][0].erase("duration_secs");
        assert(!discord::message_from(m, "1").attachments[0].voice);
        // The player: mono S16 into the stereo ring as it has room, then done.
        hui::audio::StreamRing ring(1024);
        hui::audio::VoiceNotePlayer player;
        player.play("u", std::vector<std::int16_t>(1500, 16384));
        assert(player.playing() == "u");
        player.pump(ring);
        assert(ring.available() == 1024 && player.playing() == "u"); // the rest waits for room
        float out[2 * 1024];
        ring.read(out, 1024);
        assert(out[0] == 0.5f && out[1] == 0.5f);
        player.pump(ring);
        assert(ring.available() == 476 && player.playing().empty()); // all of it queued: done
        player.play("v", {});
        assert(player.playing().empty()); // nothing decoded: nothing plays
        puts("voice messages: flag 8192 / audio/ogg + length parsed with duration and waveform, file URL kept, "
             "player feeds the ring and finishes passed");
    }
    return 0;
}
