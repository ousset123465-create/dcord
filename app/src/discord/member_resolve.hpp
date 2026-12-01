// ps5-discord - How long the people in a server's voice channels stay "Loading…" after the
// server is opened, measured where the user sees it (the snapshot), for the log.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The core asks Discord for unknown voice members (op 8, src/chat.c) and logs its side; this is
// the app's: from the moment a server is focused until every face in its voice channels has a
// name, as members_requested / members_resolved / resolve_ms per server.

#pragma once

#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "discord/model.hpp"

namespace discord
{

// The people in a server's voice channels the snapshot has no user for.
inline std::vector<std::string> unknown_voice_members(const Snapshot &s, const std::string &guild_id)
{
    std::vector<std::string> out;
    const Guild *g = find_guild(s, guild_id);
    if (!g)
        return out;
    for (const Room &r : g->rooms)
        if (const auto seats = s.seats.find(r.id); seats != s.seats.end())
            for (const VoiceSeat &seat : seats->second)
            {
                const User *u = find_user(s, seat.user_id);
                if (!seat.user_id.empty() && (!u || u->loading || u->name.empty()))
                    out.push_back(seat.user_id);
            }
    return out;
}

class MemberTracker
{
  public:
    // The server now on screen ("" Home). The clock restarts for a different one.
    void focus(const std::string &guild_id, std::int64_t now_ms)
    {
        if (guild_id == guild_)
            return;
        guild_ = guild_id;
        start_ms_ = now_ms;
        waiting_.clear();
        requested_ = resolved_ = 0;
        reported_ = false;
        first_ = true;
    }
    // After each snapshot: a log line when the focused server's faces settle, else "".
    std::string update(const Snapshot &s, std::int64_t now_ms)
    {
        if (guild_.empty() || !find_guild(s, guild_))
            return {};
        const std::vector<std::string> unknown = unknown_voice_members(s, guild_);
        const std::set<std::string> now_unknown(unknown.begin(), unknown.end());
        for (const std::string &id : now_unknown)
            if (waiting_.insert(id).second)
            {
                ++requested_;
                reported_ = false; // someone new to wait for
            }
        for (auto it = waiting_.begin(); it != waiting_.end();)
            if (!now_unknown.count(*it))
            {
                ++resolved_;
                it = waiting_.erase(it);
            }
            else
                ++it;
        char line[192];
        if (first_ && requested_ == 0)
        {
            first_ = false;
            reported_ = true;
            std::snprintf(line, sizeof line, "members guild=%s members_requested=0 members_resolved=0 resolve_ms=0 (all known)",
                          guild_.c_str());
            return line;
        }
        first_ = false;
        if (reported_ || requested_ == 0 || !waiting_.empty())
            return {};
        reported_ = true;
        resolve_ms_ = now_ms - start_ms_;
        std::snprintf(line, sizeof line, "members guild=%s members_requested=%d members_resolved=%d resolve_ms=%lld",
                      guild_.c_str(), requested_, resolved_, static_cast<long long>(resolve_ms_));
        return line;
    }
    int requested() const { return requested_; }
    int resolved() const { return resolved_; }
    int waiting() const { return static_cast<int>(waiting_.size()); }
    std::int64_t resolve_ms() const { return resolve_ms_; }

  private:
    std::string guild_;
    std::int64_t start_ms_ = 0, resolve_ms_ = -1;
    std::set<std::string> waiting_;
    int requested_ = 0, resolved_ = 0;
    bool reported_ = false, first_ = false;
};

} // namespace discord
