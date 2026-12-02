// ps5-discord - Moderator actions on a server member: server mute, server deafen, move to another
// voice channel, kick. Offered only from the guild's own permission bits (the core computes them:
// chat.c guild_permissions -> the tree's guild "_base", @everyone + the account's roles, owner and
// Administrator = all). Never assumed: without those bits (an older client) nothing is offered.
// Pure: tests/ui_batch.cpp checks the gating and the flow.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// REST (Discord API v9, through the core's /api/mod, src/web.c):
//   server mute    PATCH  /guilds/{g}/members/{u}  {"mute": bool}        MUTE_MEMBERS   (1 << 22)
//   server deafen  PATCH  /guilds/{g}/members/{u}  {"deaf": bool}        DEAFEN_MEMBERS (1 << 23)
//   move           PATCH  /guilds/{g}/members/{u}  {"channel_id": id}    MOVE_MEMBERS   (1 << 24)
//   kick           DELETE /guilds/{g}/members/{u}                        KICK_MEMBERS   (1 << 1)
// Mute, deafen and move need the member connected to voice in that server. Discord still enforces
// role hierarchy and channel overwrites (a 403 comes back as the row's error).
//
// Flow:
//   closed --open--> menu --mute/deafen--> pending --result ok--> done --any key--> menu
//                         --move-------> channels --pick--> pending       --fail--> failed --any key--> menu
//                         --kick-------> confirm --Cross--> pending
//   channels/confirm --Circle--> menu;  menu --Circle--> closed;  pending: kTimeoutMs -> failed
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "discord/model.hpp"

namespace discord::mod
{

inline constexpr std::uint64_t kKick = 1ull << 1;
inline constexpr std::uint64_t kAdministrator = 1ull << 3;
inline constexpr std::uint64_t kMute = 1ull << 22;
inline constexpr std::uint64_t kDeafen = 1ull << 23;
inline constexpr std::uint64_t kMove = 1ull << 24;

// The account's guild-wide permission bits, as the client parsed them (Guild::permissions, added
// by the ui-patches client diff); 0 when this client does not carry them: nothing is offered.
template <class G>
inline std::uint64_t permissions_of(const G &g)
{
    if constexpr (requires { g.permissions; })
        return static_cast<std::uint64_t>(g.permissions);
    else
        return 0;
}
inline bool has(std::uint64_t perms, std::uint64_t bit)
{
    return (perms & kAdministrator) || (perms & bit) == bit;
}

template <class SeatT>
inline bool server_muted(const SeatT &seat)
{
    if constexpr (requires { seat.server_mute; })
        return seat.server_mute;
    else
        return false;
}
template <class SeatT>
inline bool server_deafened(const SeatT &seat)
{
    if constexpr (requires { seat.server_deaf; })
        return seat.server_deaf;
    else
        return false;
}

enum class Act : std::uint8_t
{
    mute,
    deafen,
    move,
    kick,
};

struct Item
{
    Act act;
    std::string label; // "Server mute" / "Remove server mute", ...
    bool on = false;   // mute / deafen: what pressing it asks for
};

// Where the member is in voice in guild g ("" not in voice there).
template <class G>
inline std::string voice_channel_in(const Snapshot &s, const G &g, const std::string &user, const VoiceSeat **seat_out = nullptr)
{
    for (const Room &r : g.rooms)
        if (const auto it = s.seats.find(r.id); it != s.seats.end())
            for (const VoiceSeat &seat : it->second)
                if (seat.user_id == user)
                {
                    if (seat_out)
                        *seat_out = &seat;
                    return r.id;
                }
    return {};
}

// What the menu offers for user in g. Empty: no moderator rights here (or nothing applies).
template <class G>
inline std::vector<Item> items(const Snapshot &s, const G &g, const std::string &user)
{
    std::vector<Item> out;
    const std::uint64_t p = permissions_of(g);
    if (p == 0 || user.empty())
        return out;
    const VoiceSeat *seat = nullptr;
    const std::string channel = voice_channel_in(s, g, user, &seat);
    if (!channel.empty() && seat)
    {
        if (has(p, kMute))
        {
            const bool m = server_muted(*seat);
            out.push_back({Act::mute, m ? "Remove server mute" : "Server mute", !m});
        }
        if (has(p, kDeafen))
        {
            const bool d = server_deafened(*seat);
            out.push_back({Act::deafen, d ? "Remove server deafen" : "Server deafen", !d});
        }
        if (has(p, kMove) && g.rooms.size() > 1)
            out.push_back({Act::move, "Move to…", false});
    }
    if (has(p, kKick) && user != s.me.id)
        out.push_back({Act::kick, "Kick from server", false});
    return out;
}

// The voice channels a member can be moved to: the guild's rooms but the one they are in.
template <class G>
inline std::vector<const Room *> move_targets(const Snapshot &s, const G &g, const std::string &user)
{
    std::vector<const Room *> out;
    const std::string here = voice_channel_in(s, g, user);
    for (const Room &r : g.rooms)
        if (r.id != here)
            out.push_back(&r);
    return out;
}

// One action to send (the screen turns it into a Request through discord/ui_actions.hpp).
struct Command
{
    Act act = Act::mute;
    std::string guild_id, user_id, channel_id; // channel_id: move's destination
    bool on = false;
    const char *verb() const
    {
        switch (act)
        {
        case Act::mute: return "mute";
        case Act::deafen: return "deafen";
        case Act::move: return "move";
        case Act::kick: return "kick";
        }
        return "";
    }
};

class Flow
{
  public:
    static constexpr std::int64_t kTimeoutMs = 10000;
    enum class Stage : std::uint8_t
    {
        closed,
        menu,
        channels,
        confirm, // kick
        pending,
        done,
        failed,
    };

    void open(const std::string &guild, const std::string &user)
    {
        guild_ = guild;
        user_ = user;
        stage_ = Stage::menu;
        row_ = 0;
        message_.clear();
    }
    void close() { stage_ = Stage::closed; }
    // Cross on a menu row. Returns a command to send now (mute / deafen), or none.
    bool pick(const Item &it, Command &out, std::int64_t now)
    {
        if (stage_ != Stage::menu)
            return false;
        if (it.act == Act::move)
        {
            stage_ = Stage::channels;
            row_ = 0;
            return false;
        }
        if (it.act == Act::kick)
        {
            stage_ = Stage::confirm;
            return false;
        }
        out = {it.act, guild_, user_, {}, it.on};
        begin(now);
        return true;
    }
    // Cross on a destination channel.
    bool pick_channel(const std::string &channel, Command &out, std::int64_t now)
    {
        if (stage_ != Stage::channels || channel.empty())
            return false;
        out = {Act::move, guild_, user_, channel, false};
        begin(now);
        return true;
    }
    // Cross on the kick question.
    bool confirm(Command &out, std::int64_t now)
    {
        if (stage_ != Stage::confirm)
            return false;
        out = {Act::kick, guild_, user_, {}, false};
        begin(now);
        return true;
    }
    // Circle: one step back.
    void back()
    {
        switch (stage_)
        {
        case Stage::channels:
        case Stage::confirm:
        case Stage::done:
        case Stage::failed:
            stage_ = Stage::menu;
            row_ = 0;
            break;
        default:
            stage_ = Stage::closed; // pending too: the request carries on, the sheet goes
            break;
        }
    }
    // The core's answer (ok, or Discord's message).
    void finish(bool ok, const std::string &why)
    {
        if (stage_ != Stage::pending)
            return;
        stage_ = ok ? Stage::done : Stage::failed;
        message_ = ok ? "Done." : (why.empty() ? std::string("Discord refused it.") : why);
    }
    // No answer channel in this build (unpatched client): sent, not confirmed.
    void sent_unconfirmed()
    {
        if (stage_ == Stage::pending)
        {
            stage_ = Stage::done;
            message_ = "Sent.";
        }
    }
    void tick(std::int64_t now)
    {
        if (stage_ == Stage::pending && now - since_ >= kTimeoutMs)
        {
            stage_ = Stage::failed;
            message_ = "Discord did not answer.";
        }
    }

    Stage stage() const { return stage_; }
    bool open_now() const { return stage_ != Stage::closed; }
    const std::string &guild() const { return guild_; }
    const std::string &user() const { return user_; }
    const std::string &message() const { return message_; }
    int &row() { return row_; }
    int row() const { return row_; }

  private:
    void begin(std::int64_t now)
    {
        stage_ = Stage::pending;
        since_ = now;
        message_.clear();
    }
    Stage stage_ = Stage::closed;
    std::string guild_, user_, message_;
    std::int64_t since_ = 0;
    int row_ = 0;
};

} // namespace discord::mod
