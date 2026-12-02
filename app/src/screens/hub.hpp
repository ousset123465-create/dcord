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
// collapses it. In the friends list Cross messages, Triangle joins the voice channel they are in;
// on Friend requests or Offline it opens or closes the section.
//
// The lists are worked out once per snapshot (model()), not per frame: hub_view.hpp says why.

#pragma once

#include <cstdint>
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
#include "screens/hub_view.hpp"
#include "screens/mod_sheet.hpp"
#include "discord/friend_requests.hpp"
#include "discord/request.hpp"

namespace screens
{

class Hub
{
  public:
    explicit Hub(const Ink &ink);
    Hub(const Hub &) = delete; // pictures_ is reached through this object
    Hub &operator=(const Hub &) = delete;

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
    // The moderator sheet is up: it has the buttons.
    bool sheet_open() const
    {
        return mod_.active();
    }
    // The people of the server shown who have no name yet and are on screen, then those a screen
    // away: whom the app has the core ask Discord about (hub_view.hpp MemberAsk).
    std::vector<std::string> unnamed_in_view(const discord::Snapshot &snapshot) const;
    // The last frame's line for the log ("" mostly): hub_view.hpp FrameTiming.
    std::string take_timing()
    {
        return std::exchange(timing_line_, {});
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
    // Everything the three columns list, worked out once for a snapshot and what is open in it.
    struct RailMark
    {
        int unread = 0;
        bool dot = false; // something unread
        hub::GuildVoice voice;
    };
    struct Model
    {
        hub::People people;
        std::vector<hub::RailItem> rail;
        std::vector<RailMark> marks; // per rail item
        // The middle column: a server's channels, or on Home Friends, the label and the DMs.
        std::vector<hub::ChannelRow> channels;
        std::vector<hub::DmRow> dms;
        std::vector<hub::RowSpan> column;
        std::vector<int> column_focus; // the rows that take the focus
        // Home's content.
        std::vector<hub::HomeRow> home;
        std::vector<hub::RowSpan> content;
        std::vector<int> content_focus;
    };
    // What the model was built from. now_ms changes with every snapshot the client publishes; the
    // rest catches what could leave a stale pointer or index, and a snapshot changed by hand.
    struct Key
    {
        const discord::Snapshot *snapshot = nullptr;
        const discord::User *friends = nullptr;
        std::int64_t now_ms = 0, second = 0;
        std::size_t users = 0, guilds = 0, folders = 0, dms = 0, seats = 0, asks = 0, speaking = 0;
        int voice_state = 0, ui = 0;
        std::string voice_channel, selected;
        bool operator==(const Key &) const = default;
    };
    const Model &model(const discord::Snapshot &s) const;
    void build(const discord::Snapshot &s) const;
    int column_row(const Model &m) const;  // the focused row of the column, -1 none
    int content_row(const Model &m) const; // ... of Home's content
    void select_rail(const Model &m, int index);

    void draw_rail(const discord::Snapshot &s, DrawList &list) const;
    void draw_column(const discord::Snapshot &s, DrawList &list) const;
    void draw_home_column(const discord::Snapshot &s, DrawList &list) const;
    void draw_guild_column(const discord::Snapshot &s, const discord::Guild &g, DrawList &list) const;
    void draw_content(const discord::Snapshot &s, DrawList &list) const;
    void draw_friends(const discord::Snapshot &s, DrawList &list) const;
    void draw_channel(const discord::Snapshot &s, const discord::Guild &g, DrawList &list) const;
    void draw_me(const discord::Snapshot &s, DrawList &list) const;
    void fetch_ahead(const discord::Snapshot &s) const;

    mutable hub::PictureGate pictures_;
    hui::app::ArtSet art_; // the app's, its pictures through pictures_
    const Ink ink_;
    mutable Model model_;
    mutable Key key_;
    mutable bool built_ = false;
    mutable hub::FrameTiming timing_;
    mutable hub::FrameTiming::Frame frame_; // being measured
    mutable std::string timing_line_;
    Zone zone_ = Zone::column;
    std::string selected_;           // "" Home, else a server id
    int rail_at_ = 0;                // focused rail item
    std::set<std::string> open_folders_;
    std::map<std::string, std::set<std::string>> collapsed_; // server -> collapsed category ids
    hub::HomeSections sections_;     // Home: Friend requests and Offline, open or closed (this session)
    bool had_requests_ = false;      // Home has a Friend requests row
    int ui_ = 0;                     // counts changes to the three above: the model follows
    std::map<std::string, int> column_at_; // per server ("" Home): focused focusable index
    int friend_at_ = 0;              // focused row in Home's content, among the focusable
    hui::tween::Spring rail_scroll_, column_scroll_, content_scroll_;
    std::optional<HomeOpen> open_;
    std::vector<discord::Request> requests_;   // see take_requests
    discord::FriendRequests friend_requests_;  // Home's Friend requests: pending / failed per person
    ModSheet mod_;                             // moderator actions on a voice occupant
    std::int64_t clock_ms_ = 0;                // update()'s own clock (dt summed)
    float clock_rest_ = 0.0f;                  // the part of a millisecond clock_ms_ has not taken
    std::string note_;                         // a short line under the friends list
    float note_left_ = 0.0f;
};

} // namespace screens
