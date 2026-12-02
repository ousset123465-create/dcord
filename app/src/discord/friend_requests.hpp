// ps5-discord - Home's Friend requests section: incoming and outgoing requests from the tree the
// core keeps (chat.c set_relationship: requests_in / requests_out), and what each row's actions
// do while Discord answers. Pure: tests/ui_batch.cpp checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   rows:    incoming first, then outgoing, each by name (folded), ties by id.
//   actions: incoming  Accept (Cross)  -> Request::Kind::add_friend (PUT /users/@me/relationships/{id},
//                                         Discord's accept; already in the core's /api/friend)
//                      Ignore (Triangle) -> friend_remove (DELETE /users/@me/relationships/{id}, the core's
//                                         /api/friend {"user", "remove": true})
//            outgoing  Cancel (Cross)  -> friend_remove (same DELETE)
//   state per user:
//     idle --act--> pending --(the id leaves the list: RELATIONSHIP_ADD/REMOVE landed)--> idle (row gone)
//                   pending --(still listed kTimeoutMs, or friend_error set)--> failed --act--> pending
//     a pending row ignores further presses (no double send).
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "discord/model.hpp"

namespace discord
{

struct FriendRequestRow
{
    std::string user_id;
    std::string name;
    std::string username;
    bool incoming = false;
    bool loading = false; // nobody told the core who this is yet
};

inline std::vector<FriendRequestRow> friend_request_rows(const Snapshot &s)
{
    std::vector<FriendRequestRow> in, out;
    auto row = [&](const std::string &id, bool incoming) {
        FriendRequestRow r;
        r.user_id = id;
        r.incoming = incoming;
        const User *u = find_user(s, id);
        r.loading = !u || u->loading || u->name.empty();
        r.name = r.loading ? loading_user(id).name : u->name;
        if (u)
            r.username = u->username;
        return r;
    };
    for (const std::string &id : s.requests_in)
        in.push_back(row(id, true));
    for (const std::string &id : s.requests_out)
        if (!s.requests_in.count(id))
            out.push_back(row(id, false));
    auto fold = [](std::string t) {
        for (char &c : t)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return t;
    };
    auto by_name = [&](const FriendRequestRow &a, const FriendRequestRow &b) {
        const std::string fa = fold(a.name), fb = fold(b.name);
        if (fa != fb)
            return fa < fb;
        return a.user_id.size() != b.user_id.size() ? a.user_id.size() < b.user_id.size() : a.user_id < b.user_id;
    };
    std::sort(in.begin(), in.end(), by_name);
    std::sort(out.begin(), out.end(), by_name);
    in.insert(in.end(), out.begin(), out.end());
    return in;
}

enum class FriendAct : std::uint8_t
{
    accept,
    ignore,
    cancel,
};

class FriendRequests
{
  public:
    static constexpr std::int64_t kTimeoutMs = 10000;
    enum class State : std::uint8_t
    {
        idle,
        pending,
        failed,
    };
    struct Entry
    {
        State state = State::idle;
        FriendAct act = FriendAct::accept;
        std::int64_t since = 0;
        std::string why; // failed: what to say
        std::string before; // friend_error already up when pressed: an older failure, not this one's
    };

    // Whether this press may send; when true the row is pending until the tree answers.
    bool act(const std::string &user, FriendAct a, bool incoming, std::int64_t now)
    {
        if ((a == FriendAct::cancel) == incoming) // cancel is for ours; accept / ignore for theirs
            return false;
        Entry &e = entries_[user];
        if (e.state == State::pending)
            return false;
        e = {State::pending, a, now, {}, error_};
        return true;
    }
    // Each frame, against the snapshot: requests that left the lists are done.
    void sync(const Snapshot &s, std::int64_t now)
    {
        error_ = s.friend_error;
        for (auto it = entries_.begin(); it != entries_.end();)
        {
            const bool listed = s.requests_in.count(it->first) || s.requests_out.count(it->first);
            Entry &e = it->second;
            if (!listed)
            {
                it = entries_.erase(it); // accepted (now a friend) or removed: the row goes
                continue;
            }
            if (s.friend_error.empty())
                e.before.clear(); // the client took the request and cleared it: the next one is news
            const bool refused = !s.friend_error.empty() && s.friend_error != e.before;
            if (e.state == State::pending && (now - e.since >= kTimeoutMs || refused))
            {
                e.state = State::failed;
                e.why = refused ? s.friend_error : std::string("Discord did not answer. Try again.");
            }
            ++it;
        }
    }
    State state(const std::string &user) const
    {
        const auto it = entries_.find(user);
        return it == entries_.end() ? State::idle : it->second.state;
    }
    const Entry *entry(const std::string &user) const
    {
        const auto it = entries_.find(user);
        return it == entries_.end() ? nullptr : &it->second;
    }
    // The row's status words ("" when idle).
    std::string status(const std::string &user) const
    {
        const Entry *e = entry(user);
        if (!e || e->state == State::idle)
            return {};
        if (e->state == State::failed)
            return e->why;
        switch (e->act)
        {
        case FriendAct::accept: return "Accepting…";
        case FriendAct::ignore: return "Ignoring…";
        case FriendAct::cancel: return "Cancelling…";
        }
        return {};
    }

  private:
    std::map<std::string, Entry> entries_;
    std::string error_; // friend_error at the last sync
};

} // namespace discord
