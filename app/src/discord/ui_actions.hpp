// ps5-discord - The UI batch's new actions (friend Ignore / Cancel, moderator actions, profile
// changes, the call grid's video plan) as client Requests.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The Request kinds these need (friend_remove, mod_member, profile_set, video_tiles) are handled in
// client.cpp. The check is a `requires` on the Request type: against a Request without them (the
// host test's stand-in) to_request() answers false and the screens say the action was not sent.
#pragma once

#include <string>

#include "discord/request.hpp"

namespace discord
{

struct UiAction
{
    enum class Kind
    {
        friend_accept, // PUT relationship: works with today's core (/api/friend {"user"})
        friend_ignore, // DELETE relationship (incoming)
        friend_cancel, // DELETE relationship (outgoing)
        mod_member,    // text = mute | deafen | move | kick; on; channel_id for move
        profile_set,   // key = global_name | status | custom_status; text = the value
        video_tiles,   // text = discord/call_grid.hpp encode_plan
    };
    Kind kind = Kind::friend_accept;
    std::string guild_id, user_id, channel_id, key, text;
    bool on = false;
};

template <class R = Request>
inline bool to_request(const UiAction &a, R &out)
{
    out = R{};
    if (a.kind == UiAction::Kind::friend_accept)
    {
        out.kind = R::Kind::add_friend; // Discord's accept is the same PUT as a new request
        out.user_id = a.user_id;
        return true;
    }
    if constexpr (requires(R r) {
                      R::Kind::friend_remove;
                      R::Kind::mod_member;
                      R::Kind::profile_set;
                      R::Kind::video_tiles;
                      r.key;
                  })
    {
        out.guild_id = a.guild_id;
        out.user_id = a.user_id;
        out.channel_id = a.channel_id;
        out.on = a.on;
        switch (a.kind)
        {
        case UiAction::Kind::friend_ignore:
        case UiAction::Kind::friend_cancel:
            out.kind = R::Kind::friend_remove;
            return true;
        case UiAction::Kind::mod_member:
            out.kind = R::Kind::mod_member;
            out.content = a.text;
            return true;
        case UiAction::Kind::profile_set:
            out.kind = R::Kind::profile_set;
            out.key = a.key;
            out.content = a.text;
            return true;
        case UiAction::Kind::video_tiles:
            out.kind = R::Kind::video_tiles;
            out.content = a.text;
            return true;
        default:
            return false;
        }
    }
    else
        return false;
}

// Whether this build's client carries the patched kinds (the screens word their notes by it).
template <class R = Request>
inline constexpr bool ui_patch_applied()
{
    return requires { R::Kind::friend_remove; };
}

inline constexpr const char *kNeedsPatch = "Needs the core update (ui-patches) to send this.";

} // namespace discord
