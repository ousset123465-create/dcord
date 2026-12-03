// ps5-discord - Settings (framework frame 11): sections on the left, the chosen
// section's rows on the right, and the Remote Play pairing dialog for Go Live.
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "core/settings.hpp"
#include "discord/request.hpp"
#include "screens/draw.hpp"
#include "screens/keyboard.hpp"
#include "ui/components/scroll_area.hpp"

namespace screens
{

// What Quit does, for its question (Settings and Home).
inline constexpr const char *kQuitText =
    "The core stops: no calls or alerts until you open the app again. To keep alerts while you play, close "
    "the app with the PS button instead.";

// Pending choice stays separate from the saved value until Cross accepts it.
struct SettingsDropdown
{
    enum class Event { none, moved, picked, closed };
    bool open = false;
    int option = 0;
    std::string key;
    int count = 0;

    void begin(const char *row_key, int row_count, int current)
    {
        key = row_key;
        count = row_count;
        option = current;
        open = true;
    }
    bool matches(const char *row_key, int row_count) const
    {
        return row_key && key == row_key && count > 0 && count == row_count;
    }
    Event handle(const hui::InputFrame &input, const char *row_key, int row_count)
    {
        if (!open) return Event::none;
        if (!matches(row_key, row_count) || input.is_pressed(hui::Action::back))
        {
            open = false;
            return Event::closed;
        }
        option = std::clamp(option, 0, count - 1);
        if (input.nav == hui::Direction::up || input.nav == hui::Direction::down)
        {
            option = (option + (input.nav == hui::Direction::down ? 1 : count - 1)) % count;
            return Event::moved;
        }
        if (input.is_pressed(hui::Action::confirm))
        {
            open = false;
            return Event::picked;
        }
        return Event::none;
    }
};

class SettingsScreen
{
  public:
    explicit SettingsScreen(const Ink &ink);

    void open();
    // Returns false when the screen is left (Circle on the sections). app_settings are the
    // app's saved settings (volumes, motion, buttons); changed is set when one changes.
    bool update(const discord::Snapshot &snapshot, const hui::InputFrame &input, float dt,
                hui::ui::Feedback &feedback, std::vector<discord::Request> &requests,
                hui::Settings &app_settings, bool &changed);
    void draw(const discord::Snapshot &snapshot, const hui::Settings &app_settings, DrawList &list) const;
    // The Voice section shows the USB audio status: the app asks for it each second (Request::audio_watch).
    bool audio_shown() const { return section_ == 1 || usb_open_; }
    // The Updates row asked for the update dialog (once per call).
    bool take_update_dialog() { return std::exchange(update_dialog_, false); }

  private:
    const Ink &ink_;
    std::string version_;
    int section_ = 0;
    int row_ = 0;
    bool in_rows_ = false; // focus is on the rows, not the sections
    SettingsDropdown dropdown_;
    hui::ui::ScrollArea sections_scroll_, rows_scroll_;
    enum class Confirm
    {
        none,
        sign_out,
        quit,
        quality, // Go Live above 720p · 30 fps: Nitro's
        restore, // the previous version back
        overlay_reload, // restarts the PS5 home screen
    };
    bool update_dialog_ = false;
    Confirm confirm_ = Confirm::none; // the question that is up
    int quality_ = 0;                 // Confirm::quality: the one asked for
    // The pairing dialog: the console's users, one user's actions (use, pair again, remove),
    // the wait while the core pairs, and the PIN boxes if the console wants its PIN typed.
    enum class Pair
    {
        none,
        users,
        menu,
        wait,
        pin,
    };
    Pair pair_ = Pair::none;
    int user_at_ = 0;
    std::string target_; // the user being paired or managed
    int menu_at_ = 0;
    float sent_time_ = 9.0f; // since the last pairing request
    bool pin_sent_ = false;
    int pin_[8] = {}; // -1 while empty
    int pin_at_ = 0;

    // The headset dialog: paired and found headsets; connect, disconnect, forget, search.
    bool bt_open_ = false;
    int bt_at_ = 0;
    std::string bt_connecting_addr_; // request target, independent of row focus while connecting
    float bt_connect_deadline_ = 0.0f;
    float time_ = 0.0f;
    bool usb_open_ = false;
    int usb_at_ = 0;
    bool audio_was_shown_ = false; // entering sends one Request::audio_scan
    // "Test microphone": local capture only (discord/mic_test.hpp).
    bool mic_open_ = false;
    discord::MicTest mic_test_;
    void update_mic(const discord::Snapshot &snapshot, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback,
                    std::vector<discord::Request> &requests);
    void draw_mic(const discord::Snapshot &snapshot, DrawList &list) const;
    // Account: typing a new display name or custom status on the app's keyboard
    // (discord/profile_settings.hpp checks it; ui_actions.hpp sends it).
    enum class Typing
    {
        none,
        display_name,
        custom_status,
    };
    Typing typing_ = Typing::none;
    Keyboard keys_;
    std::string profile_note_; // why the last change was refused or not sent (a picked headset the PS5 holds, too)
    float profile_note_left_ = 0.0f;
    bool update_typing(hui::ui::Feedback &feedback, std::vector<discord::Request> &requests, const hui::InputFrame &input,
                       float dt);

    bool handle_input(const discord::Snapshot &snapshot, const hui::InputFrame &input,
                      hui::ui::Feedback &feedback, std::vector<discord::Request> &requests,
                      hui::Settings &app_settings, bool &changed);
    void draw_usb(const discord::Snapshot &snapshot, DrawList &list) const;
    void update_usb(const discord::Snapshot &snapshot, const hui::InputFrame &input, hui::ui::Feedback &feedback,
                    std::vector<discord::Request> &requests);
    void draw_bt(const discord::Snapshot &snapshot, DrawList &list, float animation_time) const;
    void update_bt(const discord::Snapshot &snapshot, const hui::InputFrame &input, hui::ui::Feedback &feedback,
                   std::vector<discord::Request> &requests);
    void draw_pair(const discord::Snapshot &snapshot, DrawList &list, float animation_time) const;
    void update_pair(const discord::Snapshot &snapshot, const hui::InputFrame &input, hui::ui::Feedback &feedback,
                     std::vector<discord::Request> &requests);
    void start_pin();
    void scan_audio(std::vector<discord::Request> &requests);
};

} // namespace screens
