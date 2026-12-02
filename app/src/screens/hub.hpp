// ps5-discord - The Hub: the app's main screen in a wide tablet layout.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   rail (left)      Home, then servers and folders in the account's order;
//   column (middle)  Home: Friends and every DM; a server: its channels by category, voice
//                    channels with who is in them (empty ones too);
//   content (rest)   Home: Active Now (friends in voice with a one-press Join, live, playing,
//                    listening; hub_model.hpp active_now), then friends by status; a server: the focused
//                    channel (the last lines of a text channel, who is in a voice channel).
// Focus moves rail -> column -> content with Right and back with Left (or Circle). Moving on
// the rail selects the server at once, as a tap would; Cross on a folder opens or closes it.
// Cross on a text channel or DM opens the chat, on a voice channel joins it, on a category
// collapses it. In the friends list Cross messages, Triangle joins the voice channel they are in.

#pragma once

#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/tween.hpp"
#include "screens/draw.hpp"
#include "screens/home.hpp" // HomeOpen
#include "screens/hub_model.hpp"
#include "screens/mod_sheet.hpp"
#include "discord/friend_requests.hpp"
#include "discord/request.hpp"

namespace screens
{

class Hub
{
  public:
    explicit Hub(const Ink &ink) : ink_(ink) {}

    void update(const discord::Snapshot &snapshot, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void draw(const discord::Snapshot &snapshot, DrawList &list) const;
    // Where Cross asked to go during the last update, once (the app opens or joins it).
    std::optional<HomeOpen> take_open()
    {
        std::optional<HomeOpen> out = std::move(open_);
        open_.reset();
        return out;
    }
    // What the last update asked of the client (friend request answers, moderator actions), once.
    std::vector<discord::Request> take_requests()
    {
        return std::exchange(requests_, {});
    }
    // On the rail: Circle there is the app's (Quit?), elsewhere it moves focus left.
    bool on_rail() const
    {
        return zone_ == Zone::rail;
    }
    // The server shown ("" for Home).
    const std::string &selected() const
    {
        return selected_;
    }
    // Shows a server (or Home with "") with the focus on its channel list, e.g. coming back from a chat.
    void show(const std::string &guild_id);
    // The voice tooltip beside the focused rail item ("3 in voice", "In call · 4 in voice · 1:05"),
    // "" when the rail has no focus or nobody is in voice there. now_ms: the steady clock.
    std::string rail_tooltip(const discord::Snapshot &snapshot, std::int64_t now_ms) const;

    enum class Zone
    {
        rail,
        column,
        content,
    };
    Zone zone() const
    {
        return zone_;
    }

  private:
    // The rows the column can focus: their index in the column's row list.
    std::vector<int> column_focusables(const discord::Snapshot &s) const;
    int column_count(const discord::Snapshot &s) const; // rows drawn in the column
    std::vector<int> content_focusables(const discord::Snapshot &s) const;
    void select_rail(const discord::Snapshot &s, int index);

    void draw_rail(const discord::Snapshot &s, DrawList &list) const;
    void draw_column(const discord::Snapshot &s, DrawList &list) const;
    void draw_home_column(const discord::Snapshot &s, DrawList &list) const;
    void draw_guild_column(const discord::Snapshot &s, const discord::Guild &g, DrawList &list) const;
    void draw_content(const discord::Snapshot &s, DrawList &list) const;
    void draw_friends(const discord::Snapshot &s, DrawList &list) const;
    void draw_channel(const discord::Snapshot &s, const discord::Guild &g, DrawList &list) const;
    void draw_me(const discord::Snapshot &s, DrawList &list) const;

    const Ink &ink_;
    Zone zone_ = Zone::column;
    std::string selected_;           // "" Home, else a server id
    int rail_at_ = 0;                // focused rail item
    std::set<std::string> open_folders_;
    std::map<std::string, std::set<std::string>> collapsed_; // server -> collapsed category ids
    std::map<std::string, int> column_at_; // per server ("" Home): focused focusable index
    int friend_at_ = 0;              // focused person in the friends list
    hui::tween::Spring rail_scroll_, column_scroll_, content_scroll_;
    std::optional<HomeOpen> open_;
    std::vector<discord::Request> requests_;   // see take_requests
    discord::FriendRequests friend_requests_;  // Home's Friend requests: pending / failed per person
    ModSheet mod_;                             // moderator actions on a voice occupant
    std::int64_t clock_ms_ = 0;                // update()'s own clock (dt summed)
    std::string note_;                         // a short line under the friends list
    float note_left_ = 0.0f;
};

} // namespace screens
