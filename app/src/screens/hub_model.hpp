// ps5-discord - What the Hub's three columns list, worked out from a snapshot (no drawing, so
// host tests check it): the server rail, the channel or DM column, and the friends list.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The information architecture of Discord's tablet layout, in this app's own look:
//   rail     Home, then the servers in the account's order; a folder is one entry that opens
//            in place to show its servers (folders from settings guild_folders);
//   column   on Home: Friends, then every DM latest first; on a server: its channels by
//            category in Discord's order, text and voice, empty voice channels included, each
//            voice channel followed by who is in it;
//   content  on Home: friends grouped Online / Idle / Do Not Disturb, each with the line Discord
//            shows under a name; friend requests and offline friends as sections, closed at first.

#pragma once

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "discord/friend_requests.hpp"
#include "discord/mod_actions.hpp"
#include "discord/model.hpp"
#include "discord/occupant_badges.hpp"
#include "discord/order.hpp"
#include "screens/hub_view.hpp"

namespace screens::hub
{

// Everyone the snapshot knows, by id. find_user walks Snapshot::friends (which holds everyone seen
// in voice, not only friends): with hundreds of people in a server's voice channels a lookup per
// row is quadratic. Keeps pointers into the snapshot: built for one and dropped with it.
class People
{
  public:
    People() = default;
    explicit People(const discord::Snapshot &s)
    {
        by_id_.reserve(s.friends.size() + 1);
        by_id_.emplace(s.me.id, &s.me);
        for (const discord::User &u : s.friends)
            by_id_.emplace(u.id, &u); // the first of an id stays, as find_user answers
    }
    const discord::User *find(std::string_view id) const
    {
        const auto it = by_id_.find(id);
        return it == by_id_.end() ? nullptr : it->second;
    }

  private:
    std::unordered_map<std::string_view, const discord::User *> by_id_;
};

// ---- the rail ----
struct RailItem
{
    enum class Kind
    {
        home,
        folder, // a folder of servers; open shows them below it
        guild,
    };
    Kind kind = Kind::home;
    std::string id;          // the server's or the folder's id
    int guild = -1;          // index into Snapshot::guilds (guild)
    int folder = -1;         // index into Snapshot::folders (folder, and a server inside one)
    bool in_folder = false;  // a server shown inside an open folder
    bool open = false;       // a folder: open
};

// Home, then folders and servers in the account's order (Snapshot::guilds is already in it).
// Servers no folder names (joined since the settings were saved) come where order_guilds put
// them. A folder with a single server and no name still counts as a folder when it has an id.
inline std::vector<RailItem> rail_items(const discord::Snapshot &s, const std::set<std::string> &open_folders)
{
    std::vector<RailItem> out;
    out.push_back({RailItem::Kind::home, {}, -1, -1, false, false});
    auto guild_index = [&](const std::string &id) {
        for (int i = 0; i < static_cast<int>(s.guilds.size()); ++i)
            if (s.guilds[static_cast<std::size_t>(i)].id == id)
                return i;
        return -1;
    };
    std::set<std::string> placed;
    // Servers before the first folder entry that names them: the unlisted ones order_guilds put first.
    std::set<std::string> listed;
    for (const discord::GuildFolder &f : s.folders)
        listed.insert(f.guild_ids.begin(), f.guild_ids.end());
    for (int i = 0; i < static_cast<int>(s.guilds.size()); ++i)
    {
        const discord::Guild &g = s.guilds[static_cast<std::size_t>(i)];
        if (!listed.count(g.id))
        {
            out.push_back({RailItem::Kind::guild, g.id, i, -1, false, false});
            placed.insert(g.id);
        }
    }
    for (int fi = 0; fi < static_cast<int>(s.folders.size()); ++fi)
    {
        const discord::GuildFolder &f = s.folders[static_cast<std::size_t>(fi)];
        std::vector<int> members;
        for (const std::string &id : f.guild_ids)
            if (const int gi = guild_index(id); gi >= 0 && !placed.count(id))
            {
                members.push_back(gi);
                placed.insert(id);
            }
        if (members.empty())
            continue; // a folder of servers since left
        if (f.id.empty())
        {
            for (int gi : members) // lone servers
                out.push_back({RailItem::Kind::guild, s.guilds[static_cast<std::size_t>(gi)].id, gi, -1, false, false});
            continue;
        }
        const bool open = open_folders.count(f.id) > 0;
        out.push_back({RailItem::Kind::folder, f.id, -1, fi, false, open});
        if (open)
            for (int gi : members)
                out.push_back({RailItem::Kind::guild, s.guilds[static_cast<std::size_t>(gi)].id, gi, fi, true, false});
    }
    return out;
}

// A folder's name as the rail labels it: its own, else its first servers' names.
inline std::string folder_label(const discord::Snapshot &s, const discord::GuildFolder &f)
{
    if (!f.name.empty())
        return f.name;
    std::string out;
    int n = 0;
    for (const std::string &id : f.guild_ids)
        if (const discord::Guild *g = discord::find_guild(s, id))
        {
            if (n == 3)
            {
                out += ", …";
                break;
            }
            out += (n++ ? ", " : "") + g->name;
        }
    return out.empty() ? std::string("Folder") : out;
}

// Unread mentions across a folder's servers, for its badge.
inline int folder_unread(const discord::Snapshot &s, const discord::GuildFolder &f)
{
    int n = 0;
    for (const std::string &id : f.guild_ids)
        if (const discord::Guild *g = discord::find_guild(s, id))
            n += g->unread;
    return n;
}

// ---- voice activity on the rail ----
// People in a server's voice channels, for the badge on its icon; mine: we are in one of them.
struct GuildVoice
{
    int people = 0;
    bool mine = false;
    std::string channel_id; // where we are, when mine
    bool active() const
    {
        return people > 0;
    }
};

inline GuildVoice guild_voice(const discord::Snapshot &s, const discord::Guild &g)
{
    GuildVoice out;
    for (const discord::Room &r : g.rooms)
    {
        if (const auto seats = s.seats.find(r.id); seats != s.seats.end())
            out.people += static_cast<int>(seats->second.size());
        if (s.voice.active() && s.voice.channel_id == r.id)
        {
            out.mine = true;
            out.channel_id = r.id;
        }
    }
    return out;
}

// A closed folder: everyone in voice across its servers.
inline GuildVoice folder_voice(const discord::Snapshot &s, const discord::GuildFolder &f)
{
    GuildVoice out;
    for (const std::string &id : f.guild_ids)
        if (const discord::Guild *g = discord::find_guild(s, id))
        {
            const GuildVoice v = guild_voice(s, *g);
            out.people += v.people;
            if (v.mine)
            {
                out.mine = true;
                out.channel_id = v.channel_id;
            }
        }
    return out;
}

// The rail's tooltip for a server with people in voice: "3 in voice", "In call · 4 in voice".
inline std::string voice_tooltip(const GuildVoice &v)
{
    if (!v.active())
        return {};
    const std::string people = std::to_string(v.people) + " in voice";
    return v.mine ? "In call · " + people : people;
}

// ---- the channel column of a server ----
struct ChannelRow
{
    enum class Kind
    {
        category,
        text, // text or announcement
        voice,
        member, // someone in the voice channel above
    };
    Kind kind = Kind::text;
    std::string id;   // channel or category id; a member's user id
    std::string name;
    std::string channel_id; // a member's voice channel
    int count = 0;    // voice: people in it; category: its channels
    int limit = 0;    // voice: user limit, 0 none
    bool collapsed = false; // category
    bool announcement = false;
    bool unread = false, mention = false;
    int mentions = 0;
    bool connected = false; // voice: the call we are in; member: that person is us
    bool loading = false;   // member: not known yet (the core is asking): "Loading…", not a name
    bool camera = false;    // member: camera on (discord/occupant_badges.hpp), drawn after the name
    bool screen = false;    // member: screen share or Go Live
    bool moderatable = false; // member: the guild's bits give us moderator actions on them
    bool speaking = false;  // member: heard lately
    bool muted = false;     // member: muted or deafened (their own, or a moderator's)
    const discord::User *user = nullptr; // member: their user object, null while unknown
    bool focusable() const
    {
        return kind != Kind::member || moderatable; // occupants are skipped unless there is something to do
    }
};

// Whether mod::items would offer anything on someone seated in g, without its search for the seat.
inline bool seat_moderatable(const discord::Snapshot &s, const discord::Guild &g, const std::string &user_id)
{
    using namespace discord::mod;
    const std::uint64_t p = permissions_of(g);
    return p != 0 && !user_id.empty() &&
           (has(p, kMute) || has(p, kDeafen) || (has(p, kMove) && g.rooms.size() > 1) ||
            (has(p, kKick) && user_id != s.me.id));
}

// discord::occupant_marks for a seat whose user is already looked up (the same rules: the voice
// state's flags, our call's video list, a friend's Go Live there).
inline discord::OccupantMarks seat_marks(const discord::Snapshot &s, const std::string &channel_id,
                                         const discord::VoiceSeat &seat, const discord::User *u)
{
    discord::OccupantMarks m;
    m.camera = discord::seat_flag_video(seat);
    m.screen = discord::seat_flag_stream(seat);
    const bool our_call = s.voice.active() && s.voice.channel_id == channel_id;
    const bool shared = our_call && s.voice.screens.count(seat.user_id) > 0;
    if (our_call)
    {
        m.camera = m.camera || s.voice.cameras.count(seat.user_id) > 0;
        m.screen = m.screen || shared;
    }
    if (u && u->streaming && u->voice_channel_id == channel_id)
        m.screen = true;
    if (m.screen && m.camera && shared && !discord::seat_flag_video(seat))
        m.camera = false;
    return m;
}

// One server's channels as Discord lists them: channels without a category first, then each
// category by position; in each, text before voice, by position. A collapsed category hides its
// channels except the voice channel we are connected to, as the official client does. Voice
// channels list everyone in them below (their count is shown even when empty: 0).
inline std::vector<ChannelRow> channel_rows(const discord::Snapshot &s, const discord::Guild &g,
                                            const std::set<std::string> &collapsed, const People &people)
{
    struct Item
    {
        discord::ChannelKey key;
        const discord::Channel *text = nullptr;
        const discord::Room *room = nullptr;
    };
    std::vector<Item> items;
    for (const discord::Channel &c : g.channels)
        if (c.kind != discord::ChannelKind::voice)
            items.push_back({discord::key_of(c), &c, nullptr});
    for (const discord::Room &r : g.rooms)
        items.push_back({discord::key_of(r), nullptr, &r});
    std::stable_sort(items.begin(), items.end(),
                     [](const Item &a, const Item &b) { return discord::key_before(a.key, b.key); });

    std::vector<ChannelRow> out;
    std::string current = "\x01"; // no category row yet
    std::size_t header = 0;
    for (const Item &it : items)
    {
        const std::string &cat = it.key.category_id;
        if (cat != current)
        {
            current = cat;
            if (!cat.empty())
            {
                ChannelRow row;
                row.kind = ChannelRow::Kind::category;
                row.id = cat;
                for (const discord::Category &c : g.categories)
                    if (c.id == cat)
                        row.name = c.name;
                row.collapsed = collapsed.count(cat) > 0;
                header = out.size();
                out.push_back(row);
            }
        }
        const bool hidden = !cat.empty() && out[header].collapsed;
        if (!cat.empty())
            ++out[header].count;
        if (it.text)
        {
            if (hidden && !it.text->mentioned)
                continue; // a collapsed category still shows channels with mentions
            ChannelRow row;
            row.kind = ChannelRow::Kind::text;
            row.id = it.text->id;
            row.name = it.text->name;
            row.announcement = it.text->kind == discord::ChannelKind::announcement;
            row.unread = it.text->has_unread;
            row.mention = it.text->mentioned;
            row.mentions = it.text->unread;
            out.push_back(row);
            continue;
        }
        const discord::Room &r = *it.room;
        const bool connected = s.voice.active() && s.voice.channel_id == r.id;
        if (hidden && !connected)
            continue;
        ChannelRow row;
        row.kind = ChannelRow::Kind::voice;
        row.id = r.id;
        row.name = r.name;
        row.limit = r.user_limit;
        row.connected = connected;
        const auto seats = s.seats.find(r.id);
        row.count = seats == s.seats.end() ? 0 : static_cast<int>(seats->second.size());
        out.push_back(row);
        if (seats != s.seats.end())
            for (const discord::VoiceSeat &seat : seats->second)
            {
                ChannelRow m;
                m.kind = ChannelRow::Kind::member;
                m.id = seat.user_id;
                m.channel_id = r.id;
                const discord::User *u = people.find(seat.user_id);
                m.user = u;
                m.loading = seat.user_id != s.me.id && (!u || u->loading || u->name.empty());
                m.name = m.loading ? discord::loading_user(seat.user_id).name : u ? u->name : s.me.name;
                m.connected = seat.user_id == s.me.id;
                m.speaking = seat.speaking || s.voice.speaking.count(seat.user_id) > 0;
                m.muted = seat.muted || seat.deafened;
                const discord::OccupantMarks marks = seat_marks(s, r.id, seat, u);
                m.camera = marks.camera;
                m.screen = marks.screen;
                m.moderatable = seat_moderatable(s, g, seat.user_id);
                out.push_back(std::move(m));
            }
    }
    return out;
}
inline std::vector<ChannelRow> channel_rows(const discord::Snapshot &s, const discord::Guild &g,
                                            const std::set<std::string> &collapsed)
{
    return channel_rows(s, g, collapsed, People(s));
}

// ---- Home: the DM column and the friends list ----
struct DmRow
{
    std::string channel_id;
    std::string user_id; // the other person (a one-to-one DM), for the avatar and status
    std::string title;
    int unread = 0;
    bool group = false;   // a group DM (no single other person)
    bool in_call = false; // a call is going on in it
    std::int64_t time_ms = 0;
};

// Every DM, latest activity first (Snapshot::dms is in that order). A DM with a call going on
// says so, the way the clients mark it, without moving.
inline std::vector<DmRow> dm_rows(const discord::Snapshot &s)
{
    std::vector<DmRow> out;
    std::set<std::string_view> direct; // one-to-one DMs
    for (const auto &[user, channel] : s.dm_by_user)
        direct.insert(channel);
    for (const discord::Conversation &c : s.dms)
    {
        DmRow row;
        row.channel_id = c.channel_id;
        row.title = c.title;
        row.unread = c.unread;
        row.time_ms = c.time_ms;
        const bool one_to_one = direct.count(c.channel_id) > 0;
        row.group = !one_to_one;
        row.user_id = one_to_one ? c.user_id : std::string();
        const auto seats = s.seats.find(c.channel_id);
        row.in_call = seats != s.seats.end() && !seats->second.empty();
        for (const discord::Call &call : s.calls)
            row.in_call |= call.channel_id == c.channel_id;
        out.push_back(row);
    }
    return out;
}

// The line under a friend's name, as Discord shows it: their custom status first, then where
// they are in voice, then what they are doing, else nothing (the group says the status).
inline std::string activity_line(const discord::User &u)
{
    if (!u.custom_status.empty())
        return u.custom_status;
    if (!u.voice_room.empty())
        return "In voice · " + u.voice_room;
    return u.activity;
}

struct FriendGroup
{
    discord::Presence presence = discord::Presence::online;
    const char *label = "";
    std::vector<const discord::User *> people;
};

inline std::string folded(const std::string &name)
{
    std::string out = name;
    for (char &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Friends by status in Discord's order (Online, Idle, Do Not Disturb, Offline), names A to Z
// within each (ties by id, so a refresh never swaps two). Empty groups are left out.
inline std::vector<FriendGroup> friend_groups(const discord::Snapshot &s)
{
    std::vector<FriendGroup> out = {{discord::Presence::online, "Online", {}},
                                    {discord::Presence::idle, "Idle", {}},
                                    {discord::Presence::dnd, "Do Not Disturb", {}},
                                    {discord::Presence::offline, "Offline", {}}};
    for (const discord::User &u : s.friends)
        if (u.is_friend)
            for (FriendGroup &g : out)
                if (g.presence == u.presence)
                    g.people.push_back(&u);
    for (FriendGroup &g : out)
        std::stable_sort(g.people.begin(), g.people.end(), [](const discord::User *a, const discord::User *b) {
            const std::string fa = folded(a->name), fb = folded(b->name);
            return fa != fb ? fa < fb : discord::id_before(a->id, b->id);
        });
    std::erase_if(out, [](const FriendGroup &g) { return g.people.empty(); });
    return out;
}

// The friends list as rows: a header per group, then its people.
struct FriendRow
{
    bool header = false;
    const char *label = "";
    int count = 0;
    const discord::User *user = nullptr;
};

inline std::vector<FriendRow> friend_rows(const discord::Snapshot &s)
{
    std::vector<FriendRow> out;
    for (const FriendGroup &g : friend_groups(s))
    {
        out.push_back({true, g.label, static_cast<int>(g.people.size()), nullptr});
        for (const discord::User *u : g.people)
            out.push_back({false, "", 0, u});
    }
    return out;
}

// ---- Home: Active Now ----
// A friend doing something right now, as Discord's Home lists them: in a voice channel (which
// one, on which server, with a one-press Join), sharing their screen there, streaming, playing,
// listening (Spotify and the like), watching or competing. From what the tree already holds:
// the voice states (User::voice_* and Snapshot::seats) and the presence activity
// (User::activity_type / activity_name / activity_details).
struct ActiveRow
{
    const discord::User *user = nullptr;
    std::string line;       // "In Lounge · Alpha", "Listening to Spotify · Song title"
    std::string guild_id;   // the voice channel Cross joins (a server's); both empty: not joinable
    std::string channel_id;
    bool in_voice = false;  // in a voice channel or DM call
    bool live = false;      // sharing their screen there (Go Live)
    bool joinable() const
    {
        return !guild_id.empty() && !channel_id.empty();
    }
};

// What an activity reads as: "Listening to Spotify · Song title". Older snapshots without the
// raw fields fall back to the worded User::activity.
inline std::string activity_words(const discord::User &u)
{
    if (u.activity_type < 0 || u.activity_name.empty())
        return u.activity;
    std::string out = discord::activity_text(u.activity_type, u.activity_name);
    if (!u.activity_details.empty() && (u.activity_type == 1 || u.activity_type == 2 || u.activity_type == 3))
        out += " · " + u.activity_details;
    return out;
}

inline std::vector<ActiveRow> active_now(const discord::Snapshot &s)
{
    struct Ranked
    {
        int rank;
        std::string place; // voice rows: server and channel, so a channel's people sit together
        ActiveRow row;
    };
    std::vector<Ranked> found;
    // Where each person sits: one pass, not a search of every voice channel for every friend.
    std::unordered_map<std::string_view, const std::string *> seated;
    for (const auto &[ch, seats] : s.seats)
        for (const discord::VoiceSeat &seat : seats)
            seated[seat.user_id] = &ch;
    for (const discord::User &u : s.friends)
    {
        if (!u.is_friend)
            continue;
        ActiveRow row;
        row.user = &u;
        // Where they are in voice: the tree's own fields, else the seats (snapshots built by hand).
        std::string channel = u.voice_channel_id, guild = u.voice_guild_id;
        std::string room = u.voice_room, server = u.voice_guild_name;
        if (channel.empty())
            if (const auto at = seated.find(u.id); at != seated.end())
                channel = *at->second;
        if (!channel.empty() && (guild.empty() || room.empty()))
            for (const discord::Guild &g : s.guilds)
                for (const discord::Room &r : g.rooms)
                    if (r.id == channel)
                    {
                        guild = g.id;
                        room = r.name;
                        server = g.name;
                    }
        const std::string doing = u.presence == discord::Presence::offline ? std::string() : activity_words(u);
        int rank = 0;
        if (!channel.empty())
        {
            row.in_voice = true;
            row.live = u.streaming;
            if (!guild.empty())
            {
                row.guild_id = guild;
                row.channel_id = channel;
                row.line = (row.live ? "Live in " : "In ") + (room.empty() ? std::string("a voice channel") : room) +
                           (server.empty() ? std::string() : " · " + server);
            }
            else
                row.line = "In a call"; // a DM call: Cross shows them (their DM rings from the chat)
            if (!doing.empty())
                row.line += " — " + doing;
        }
        else if (!doing.empty())
        {
            row.line = doing;
            switch (u.activity_type)
            {
            case 1: rank = 1; break; // streaming
            case 0: rank = 2; break; // playing
            case 2: rank = 3; break; // listening
            case 3: rank = 4; break; // watching
            default: rank = 5; break;
            }
        }
        else
            continue;
        found.push_back({rank, row.in_voice ? server + "\x01" + room + "\x01" + channel : std::string(), row});
    }
    std::stable_sort(found.begin(), found.end(), [](const Ranked &a, const Ranked &b) {
        if (a.rank != b.rank)
            return a.rank < b.rank;
        if (a.place != b.place)
            return folded(a.place) < folded(b.place);
        const std::string fa = folded(a.row.user->name), fb = folded(b.row.user->name);
        return fa != fb ? fa < fb : discord::id_before(a.row.user->id, b.row.user->id);
    });
    std::vector<ActiveRow> out;
    for (Ranked &r : found)
        out.push_back(std::move(r.row));
    return out;
}

// Home's content as rows: the Friend requests section (one header row while collapsed), "Active
// Now" and its people (or one quiet line when nobody is up to anything), the friends who are online
// by status (friend_rows), and the Offline section, collapsed too until it is opened.
struct HomeRow
{
    enum class Kind
    {
        header,       // a section: Active Now, Online, Idle, ...
        section,      // one that opens and closes with Cross: Friend requests, Offline
        request,      // a friend request, incoming or ours (Accept / Ignore, or Cancel)
        active,       // someone in Active Now
        active_empty, // Active Now with nobody in it
        person,       // a friend in a status group
    };
    Kind kind = Kind::person;
    const char *label = "";
    int count = 0;
    const discord::User *user = nullptr;
    ActiveRow active; // kind active
    discord::FriendRequestRow request = {}; // kind request
    Section section = Section::requests;    // kind section
    bool open = false;                      // kind section
    bool focusable() const
    {
        return kind == Kind::active || kind == Kind::person || kind == Kind::request || kind == Kind::section;
    }
};

inline HomeRow section_row(Section section, const char *label, int count, bool open)
{
    HomeRow row;
    row.kind = HomeRow::Kind::section;
    row.label = label;
    row.count = count;
    row.section = section;
    row.open = open;
    return row;
}

inline std::vector<HomeRow> home_rows(const discord::Snapshot &s, const HomeSections &sections = {})
{
    std::vector<HomeRow> out;
    const std::vector<discord::FriendRequestRow> requests = discord::friend_request_rows(s);
    if (const int total = static_cast<int>(requests.size()); total > 0)
    {
        out.push_back(section_row(Section::requests, "Friend requests", total, sections.requests_open));
        const RowRange shown = sections.request_window(total);
        for (int i = shown.first; i < shown.last; ++i)
        {
            const discord::FriendRequestRow &r = requests[static_cast<std::size_t>(i)];
            HomeRow row;
            row.kind = HomeRow::Kind::request;
            row.user = discord::find_user(s, r.user_id);
            row.request = r;
            out.push_back(row);
        }
    }
    const std::vector<ActiveRow> active = active_now(s);
    out.push_back({HomeRow::Kind::header, "Active Now", static_cast<int>(active.size()), nullptr, {}});
    if (active.empty())
        out.push_back({HomeRow::Kind::active_empty, "", 0, nullptr, {}});
    for (const ActiveRow &a : active)
        out.push_back({HomeRow::Kind::active, "", 0, a.user, a});
    for (const FriendRow &f : friend_rows(s))
    {
        if (f.header && std::string_view(f.label) == "Offline") // the last group
        {
            out.push_back(section_row(Section::offline, f.label, f.count, sections.offline_open));
            if (!sections.offline_open)
                break;
            continue;
        }
        out.push_back({f.header ? HomeRow::Kind::header : HomeRow::Kind::person, f.label, f.count, f.user, {}});
    }
    return out;
}

} // namespace screens::hub
