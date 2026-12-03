// ps5-discord - The voice room (a server room or a DM call) and the incoming call.
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <string>
#include <vector>

#include "discord/request.hpp"
#include "discord/call_grid.hpp"
#include "discord/call_pages.hpp"
#include "discord/video_badge.hpp"
#include "discord/video_viewer.hpp"
#include "screens/draw.hpp"
#include "screens/mod_sheet.hpp"

namespace screens
{

// A voice room: who is in it, how the connection is, and the controls: Mute, Deafen,
// Audio, Go Live and Leave.
class VoiceRoom
{
  public:
    explicit VoiceRoom(const Ink &ink) : ink_(ink) {}

    // The room to show: a server room or DM call, joined or being joined.
    void open(const std::string &channel_id);
    const std::string &channel() const
    {
        return channel_;
    }
    // Returns false when the screen is left (Circle, or Leave).
    bool update(const discord::Snapshot &snapshot, const hui::InputFrame &input, float dt,
                hui::ui::Feedback &feedback, std::vector<discord::Request> &requests);
    void draw(const discord::Snapshot &snapshot, DrawList &list) const;
    // Send message on a participant's profile: their user id, once ("" when not asked).
    std::string take_message()
    {
        std::string out;
        out.swap(message_user_);
        return out;
    }
    // Whose camera the viewer shows ("" none). While set, update() asks the client for it every
    // frame (Request::video_watch); leaving the screen or Close stops it.
    const std::string &watching() const
    {
        return watching_;
    }
    int watch_quality() const { return watch_quality_; }
    bool watch_full() const { return watch_full_; }
    // The id the frames are asked for, and whether that is a camera or a share.
    const std::string &watch_feed() const { return watch_feed_; }
    discord::WatchStream watch_stream() const
    {
        return watching_.empty() ? discord::WatchStream::none
               : watch_camera_   ? discord::WatchStream::camera
                                 : discord::WatchStream::share;
    }
    // The focused person (place on the page shown), -1 while the controls have the focus.
    int focused_person() const { return person_; }
    // The page of the grid shown (discord/call_pages.hpp; L2 / R2), and who is on it in order.
    int page() const { return page_; }
    const std::vector<std::string> &page_people() const { return page_ids_; }
    // Whose cameras play on it now, at most VLIVE_BUDGET.
    const std::vector<std::string> &live_cameras() const { return turns_.live(); }
    // The user asked to open Settings (to pair Go Live); reading clears it.
    bool take_settings()
    {
        const bool v = open_settings_;
        open_settings_ = false;
        return v;
    }

  private:
    const Ink &ink_;
    std::string channel_;
    int focus_ = 0; // index into the controls: Mute, Deafen, Audio, Go Live, Leave
    bool need_pair_ = false;     // the note: Go Live is not paired yet
    bool need_replug_ = false;   // the question: the controller should be replugged first
    bool open_settings_ = false;
    bool audio_open_ = false, audio_list_ = false;
    bool relay_prompt_ = false, relay_input_ = false, relay_wait_ = false, relay_pending_ = false;
    std::uint64_t relay_seen_ = 0, relay_reply_ = 0;
    float relay_notice_ = 0.0f;
    int audio_row_ = 0, audio_at_ = 0;
    float held_notice_ = 0.0f; // seconds left of held_note_: a picked headset the PS5 controls
    std::string held_note_;
    // The people in the call (Up from the controls): a focused face, and its sheet of actions
    // for this console only (mute for me, volume 0-200 %) plus Add friend.
    int person_ = -1;        // focused face on the page; -1: the controls have the focus
    int page_ = 0;           // of a call with more people than one page (discord/call_pages.hpp)
    std::vector<std::string> page_ids_; // who was on it at the last update: the focus follows the person
    discord::pages::Turns turns_;       // whose cameras play now
    bool sheet_ = false;     // the person's sheet is open
    int sheet_row_ = 0;      // 0 mute for me, 1 volume, 2 friend, 3 send message
    std::string sheet_user_; // whose sheet (a face may move as people come and go)
    std::string message_user_; // see take_message
    std::string watching_;     // see watching()
    std::string watch_feed_;   // the id its frames are asked for: their Go Live or their camera (watch_feed)
    int watch_quality_ = 0;    // Auto / 720p / 1080p (R1 in the viewer, VWATCH_* in src/video_watch.h)
    bool watch_full_ = false;  // the viewer fills the screen (L1)
    bool watch_camera_ = false; // the viewer shows their camera, not a share
    bool watch_grid_ = false;   // opened full screen from the grid (L1 on a tile or its card): closing goes back there
    float watch_notice_ = 0.0f; // seconds left of "Video decoding is off" on the sheet
    // CAM / LIVE / SCREEN on each face (discord/video_badge.hpp), updated in update(), drawn in draw().
    discord::VideoBadges badges_;
    std::int64_t badge_clock_ms_ = 0; // update()'s own clock (dt summed)
    // The grid's video plan last sent to the client (discord/call_grid.hpp encode_plan) and when.
    std::string plan_sent_;
    std::int64_t plan_at_ = 0;
    ModSheet mod_; // moderator actions on a participant (server calls, the guild's rights)
};

// The call's tiles in grid order (who, video, muted / deafened / speaking, badge): exposed for the
// host test and the grid's video plan.
std::vector<discord::grid::Tile> call_tiles(const discord::Snapshot &snapshot, const std::string &channel_id,
                                            const discord::VideoBadges &badges);

// A participant's profile card, as the call view shows it (exposed for the host test): who they
// are and what they are doing, from what the snapshot knows. Basics only: no roles.
struct Profile
{
    std::string name;     // display name, "Loading…" while unknown
    std::string username; // "@handle", "" when not known
    std::string status;   // "Online", "Idle", "Do Not Disturb", "Offline"; "" when not known (not a friend)
    std::string custom_status;
    std::string activity; // "Playing Chess", "Listening to Spotify · Song"
    std::string place;    // "In Lounge · Alpha", "In this call"
    bool loading = false;
};
Profile profile_of(const discord::Snapshot &snapshot, const std::string &user_id, const std::string &channel_id);
// The sheet's rows, top to bottom; a fifth, Watch stream, when the person has a camera on.
inline constexpr int kSheetRows = 4;
inline constexpr int kWatchRow = 4;
int sheet_rows(const discord::Snapshot &snapshot, const std::string &user_id);
// The participant grid's area: the whole width, from under the title to the controls (a line lower
// while the Go Live or error line shows).
discord::grid::Box grid_area(const discord::Snapshot &snapshot, const std::string &channel_id);
// The viewer's band over the faces while a camera is watched, and the picture's place in it
// (letterboxed to the frame's aspect; 16:9 before the first frame). Exposed for the host test.
Rect viewer_band();
Rect viewer_picture(const Rect &band, int width, int height);

// One participant's friend action, as the sheet offers it (exposed for the host test).
struct PersonActions
{
    bool can_add_friend = false;   // not us, not a friend, no request either way
    const char *friend_label = ""; // "Add friend", "Friends", "Request sent", "Wants to be friends", "You"
    bool can_message = false;      // not us: Send message opens (or creates) the DM
};
PersonActions person_actions(const discord::Snapshot &snapshot, const std::string &user_id);

// The incoming call over whatever is on screen: the caller, Cross to answer, Circle to decline.
void draw_incoming(DrawList &list, const Ink &ink, const discord::Snapshot &snapshot, const discord::Call &call);

// The name of a room or DM call, for titles.
std::string room_title(const discord::Snapshot &snapshot, const std::string &channel_id);

} // namespace screens
