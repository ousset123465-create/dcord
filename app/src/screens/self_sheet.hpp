// ps5-discord - The self-profile sheet: your face, name, handle, status and custom status, with the
// picker and the keyboard to change them, over Home (Square). What it does is
// discord/self_profile.hpp's; the changes go out as Settings > Account's do (/api/profile).
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "discord/request.hpp"
#include "discord/self_profile.hpp"
#include "discord/ui_actions.hpp"
#include "screens/draw.hpp"
#include "screens/keyboard.hpp"
#include "screens/style.hpp"
#include "ui/feedback.hpp"

namespace screens
{

class SelfProfileSheet
{
  public:
    enum class Leave
    {
        none,
        settings, // open Settings (its first section is Account)
        call,     // open the call we are in
    };
    explicit SelfProfileSheet(const Ink &ink) : ink_(ink), keys_(ink) {}

    bool active() const
    {
        return sheet_.active();
    }
    void open(hui::ui::Feedback &feedback)
    {
        sheet_.open();
        feedback.play(hui::audio::Cue::modal_open);
    }
    void close()
    {
        sheet_.close();
    }

    // Takes the input while open. now_ms: a steady clock.
    Leave update(const discord::Snapshot &s, const hui::InputFrame &input, float dt, std::int64_t now_ms,
                 hui::ui::Feedback &feedback, std::vector<discord::Request> &requests)
    {
        using Step = discord::profile::SheetStep;
        sheet_.sync(discord::profile::known_status(s), discord::profile::known_custom(s),
                    discord::profile::error_of(s), now_ms);
        const bool in_call = s.voice.active();
        if (sheet_.stage() == discord::profile::SelfSheet::Stage::typing)
        {
            const Keyboard::Result result = keys_.update(input, dt, feedback);
            if (result == Keyboard::Result::cancel)
                sheet_.back();
            else if (result == Keyboard::Result::send)
                take(sheet_.typed(keys_.text(), now_ms), s, feedback, requests);
            return Leave::none; // the Emoji key does nothing here
        }
        if (input.nav == hui::Direction::up || input.nav == hui::Direction::down)
        {
            if (sheet_.move(input.nav == hui::Direction::down ? 1 : -1, in_call))
                feedback.play(hui::audio::Cue::focus);
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            return Leave::none;
        }
        Step step;
        if (input.is_pressed(hui::Action::back))
        {
            sheet_.back();
            feedback.play(hui::audio::Cue::modal_close);
            return Leave::none;
        }
        if (input.is_pressed(hui::Action::west))
        {
            step = sheet_.square(in_call);
            if (!sheet_.active())
                feedback.play(hui::audio::Cue::modal_close);
        }
        else if (input.is_pressed(hui::Action::confirm))
        {
            step = sheet_.confirm(in_call, now_ms);
            feedback.play(hui::audio::Cue::select);
        }
        return take(step, s, feedback, requests);
    }

    void draw(const discord::Snapshot &s, DrawList &list) const
    {
        using namespace style;
        using Stage = discord::profile::SelfSheet::Stage;
        using Row = discord::profile::SheetRow;
        namespace ui = hui::ui;
        if (!sheet_.active())
            return;
        list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.6f));
        if (sheet_.stage() == Stage::typing)
        {
            keys_.draw(list);
            if (!sheet_.note().empty())
                note(list, 960.0f, 60.0f);
            return;
        }
        const bool picker = sheet_.stage() == Stage::picker;
        const bool in_call = s.voice.active();
        const std::vector<Row> rows = discord::profile::SelfSheet::rows(in_call);
        const int count = picker ? discord::profile::kStatusCount : static_cast<int>(rows.size());
        const Rect card{560.0f, 130.0f, 800.0f, 290.0f + static_cast<float>(count) * 84.0f};
        list.shadow(card, 26.0f, 50.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(card, 26.0f, kRaised);

        // Who: the face (with the status dot once it is known), the name, the handle, the custom status.
        discord::User face = s.me;
        face.voice_room.clear();
        face.speaking = false;
        const float ax = card.x + 100.0f, ay = card.y + 108.0f;
        avatar(list, ink_, face, ax, ay, 64.0f, false);
        if (sheet_.status() >= 0)
        {
            list.circle(ax + 46.0f, ay + 46.0f, 20.0f, kRaised);
            status_dot(list, ax + 46.0f, ay + 46.0f, 14.0f, sheet_.status(), kRaised);
        }
        const float tx = card.x + 196.0f, tw = card.x + card.w - 36.0f - tx;
        ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, s.me.name, 44.0f, tw), tx, card.y + 92.0f, 44.0f, kText);
        if (!s.me.username.empty())
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, "@" + s.me.username, 24.0f, tw), tx, card.y + 128.0f,
                     24.0f, kDim);
        if (!sheet_.custom().empty())
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, sheet_.custom(), 23.0f, tw), tx, card.y + 164.0f,
                     23.0f, kText);

        for (int i = 0; i < count; ++i)
        {
            const Rect r{card.x + 32.0f, card.y + 208.0f + static_cast<float>(i) * 84.0f, card.w - 64.0f, 72.0f};
            const bool focused = i == (picker ? sheet_.pick() : std::min(sheet_.row(), count - 1));
            list.rounded_rect(r, 16.0f, focused ? kRaisedHigh : Color::rgb(0x1d2026));
            std::string label, value;
            float x = r.x + 28.0f;
            if (picker)
            {
                status_dot(list, x + 10.0f, r.cy(), 12.0f, i, focused ? kRaisedHigh : Color::rgb(0x1d2026));
                x += 42.0f;
                label = discord::profile::kStatuses[i].label;
                value = i == sheet_.status() ? "Current" : "";
            }
            else
                switch (rows[static_cast<std::size_t>(i)])
                {
                case Row::status:
                    label = "Status";
                    value = sheet_.status() >= 0 ? discord::profile::kStatuses[sheet_.status()].label : "Choose";
                    break;
                case Row::custom_status:
                    label = "Custom status";
                    value = !sheet_.custom().empty() ? sheet_.custom() : sheet_.custom_known() ? "None" : "Set";
                    break;
                case Row::display_name:
                    label = "Display name";
                    value = s.me.name;
                    break;
                case Row::settings:
                    label = "Profile settings";
                    break;
                case Row::call:
                    label = "Return to call";
                    value = s.voice.room_name;
                    break;
                }
            const float lw = ui::text(list, ink_.fonts.semibold, label, x, r.cy() + 9.0f, 27.0f, kText);
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, value, 23.0f, r.x + r.w - 52.0f - x - lw),
                     r.x + r.w - 28.0f, r.cy() + 8.0f, 23.0f, kDim, hui::gfx::Align::right);
            if (focused)
                focus_outline(list, r, 16.0f, 1.0f);
        }
        if (!sheet_.note().empty())
            note(list, card.cx(), card.y + card.h - 36.0f);

        ui::Hint hints[3];
        int n = 0;
        hints[n++] = {ui::Button::cross, "Select"};
        hints[n++] = {ui::Button::circle, picker ? "Back" : "Close"};
        if (in_call && !picker)
            hints[n++] = {ui::Button::square, "Call"};
        ui::HintLayout l;
        l.size = 32.0f;
        l.text_size = 22.0f;
        l.cy = card.y + card.h + 44.0f;
        l.item_gap = 34.0f;
        ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints, n, card.x + card.w, true, l);
    }

  private:
    Leave take(const discord::profile::SheetStep &step, const discord::Snapshot &s, hui::ui::Feedback &feedback,
               std::vector<discord::Request> &requests)
    {
        using Kind = discord::profile::SheetStep::Kind;
        switch (step.kind)
        {
        case Kind::type: {
            const bool name = sheet_.typing_row() == discord::profile::SheetRow::display_name;
            keys_.clear();
            keys_.open(name ? "Display name" : "Custom status", name ? s.me.name : sheet_.custom());
            break;
        }
        case Kind::send: {
            discord::UiAction a;
            a.kind = discord::UiAction::Kind::profile_set;
            a.key = step.key;
            a.text = step.text;
            discord::Request r;
            if (discord::to_request(a, r))
                requests.push_back(r);
            else
                sheet_.unsent(discord::kNeedsPatch);
            keys_.clear();
            break;
        }
        case Kind::refused:
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            break;
        case Kind::settings:
            return Leave::settings;
        case Kind::call:
            return Leave::call;
        case Kind::none:
            break;
        }
        return Leave::none;
    }
    // Online a full dot, idle a moon, do not disturb a barred one, invisible a ring.
    static void status_dot(DrawList &list, float cx, float cy, float r, int status, Color ground)
    {
        using namespace style;
        const Color c = status == 0 ? kOnline : status == 1 ? kIdle : status == 2 ? kDnd : kFaint;
        list.circle(cx, cy, r, c);
        if (status == 1)
            list.circle(cx - r * 0.45f, cy - r * 0.45f, r * 0.62f, ground);
        else if (status == 2)
            list.rounded_rect({cx - r * 0.6f, cy - r * 0.18f, r * 1.2f, r * 0.36f}, r * 0.18f, ground);
        else if (status == 3)
            list.circle(cx, cy, r * 0.5f, ground);
    }
    void note(DrawList &list, float cx, float y) const
    {
        hui::ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, sheet_.note(), 22.0f, 720.0f), cx, y, 22.0f,
                      style::kDnd, hui::gfx::Align::center);
    }

    const Ink &ink_;
    discord::profile::SelfSheet sheet_;
    Keyboard keys_;
};

} // namespace screens
