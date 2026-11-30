// ps5-discord - Discord's own list orders, so the app matches desktop and web:
//   - servers: the account's guild_folders (settings), folders flattened in order; servers in no
//     folder first (Discord puts newly joined servers at the top), then the legacy
//     guild_positions; with neither, the order the core sent (stable);
//   - channels in a server: no category first, then each category by position; inside each,
//     text-like channels before voice ones, each by position; ties by id (creation order).
// Every key is a value Discord sent (positions, ids), never activity: a message arriving or
// someone joining a room does not move anything; only a position change does.
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "discord/model.hpp"

namespace discord
{

// A snowflake's order: longer ids are newer; equal lengths compare as text.
inline bool id_before(const std::string &a, const std::string &b)
{
    return a.size() != b.size() ? a.size() < b.size() : a < b;
}

// The sort key Discord's client uses for a channel row: category position (-1 above all), the
// category's id, then voice after text, the position, the id.
struct ChannelKey
{
    double category_pos = -1.0;
    std::string category_id;
    bool voice = false;
    double position = 0.0;
    std::string id;
};

inline bool key_before(const ChannelKey &a, const ChannelKey &b)
{
    if (a.category_pos != b.category_pos)
        return a.category_pos < b.category_pos;
    if (a.category_id != b.category_id)
        return id_before(a.category_id, b.category_id);
    if (a.voice != b.voice)
        return !a.voice;
    if (a.position != b.position)
        return a.position < b.position;
    return id_before(a.id, b.id);
}

inline ChannelKey key_of(const Channel &c)
{
    return {c.category_pos, c.category_id, false, c.position, c.id};
}

inline ChannelKey key_of(const Room &r)
{
    return {r.category_pos, r.category_id, true, r.position, r.id};
}

inline void order_channels(Guild &g)
{
    std::stable_sort(g.channels.begin(), g.channels.end(),
                     [](const Channel &a, const Channel &b) { return key_before(key_of(a), key_of(b)); });
    std::stable_sort(g.rooms.begin(), g.rooms.end(),
                     [](const Room &a, const Room &b) { return key_before(key_of(a), key_of(b)); });
    std::stable_sort(g.categories.begin(), g.categories.end(), [](const Category &a, const Category &b) {
        return a.position != b.position ? a.position < b.position : id_before(a.id, b.id);
    });
}

// The server list's order (see the top). Servers named in folders but not joined are skipped.
inline void order_guilds(std::vector<Guild> &guilds, const std::vector<GuildFolder> &folders,
                         const std::vector<std::string> &positions)
{
    std::map<std::string, std::size_t> rank;
    std::size_t next = 0;
    for (const GuildFolder &f : folders)
        for (const std::string &id : f.guild_ids)
            rank.emplace(id, next++);
    if (rank.empty())
        for (const std::string &id : positions)
            rank.emplace(id, next++);
    if (rank.empty())
        return; // nothing from Discord: keep the order the core sent
    std::map<std::string, std::size_t> arrival;
    for (std::size_t i = 0; i < guilds.size(); ++i)
        arrival[guilds[i].id] = i;
    auto key = [&](const Guild &g) {
        const auto r = rank.find(g.id);
        // Unlisted servers first, in arrival order; then the listed ones by rank.
        return r == rank.end() ? std::make_tuple(0, arrival[g.id]) : std::make_tuple(1, r->second);
    };
    std::stable_sort(guilds.begin(), guilds.end(), [&](const Guild &a, const Guild &b) { return key(a) < key(b); });
}

// "Playing X", "Listening to Spotify": an activity as the friends list words it.
inline std::string activity_text(int type, const std::string &name)
{
    if (name.empty())
        return {};
    switch (type)
    {
    case 1:
        return "Streaming " + name;
    case 2:
        return "Listening to " + name;
    case 3:
        return "Watching " + name;
    case 5:
        return "Competing in " + name;
    default:
        return "Playing " + name;
    }
}

} // namespace discord
