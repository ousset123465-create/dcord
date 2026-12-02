// ps5-discord - The moderator sheet: server mute, server deafen, move to another voice channel and
// kick, for a member picked in the Hub's voice occupant list or on a call tile. Offered only when
// the guild's own permission bits allow it (discord/mod_actions.hpp); header-only so the call
// view's host tests (which include voice.cpp alone) link without another object.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "discord/mod_actions.hpp"
#include "discord/request.hpp"
#include "discord/ui_actions.hpp"
#include "screens/draw.hpp"
#include "screens/style.hpp"

namespace screens
{

class ModSheet
{
  public:
    bool active() const { return flow_.open_now(); }
    const discord::mod::Flow &flow() const { return flow_; }

    // Whether there is anything to offer user in guild (the caller opens only then).
    static bool offers(const discord::Snapshot &s, const std::string &guild, const std::string &user)
    {
        const discord::Guild *g = guild_in(s, guild);
        return g && !discord::mod::items(s, *g, user).empty();
    }
    void open(const discord::Snapshot &s, const std::string &guild, const std::string &user)
    {
        flow_.open(guild, user);
        seen_ = result_seq(s);
    }

    // Takes the input while open. now_ms: the caller's steady clock.
    void update(const discord::Snapshot &s, const hui::InputFrame &input, std::int64_t now_ms,
                hui::ui::Feedback &feedback, std::vector<discord::Request> &requests)
    {
        using Stage = discord::mod::Flow::Stage;
        if (!flow_.open_now())
            return;
        const discord::Guild *g = guild_in(s, flow_.guild());
        if (!g)
        {
            flow_.close();
            return;
        }
        flow_.tick(now_ms);
        read_result(s);
        const std::vector<discord::mod::Item> items = discord::mod::items(s, *g, flow_.user());
        const std::vector<const discord::Room *> targets = discord::mod::move_targets(s, *g, flow_.user());
        if (flow_.stage() == Stage::menu && items.empty())
        {
            flow_.close(); // rights or the member went
            return;
        }
        const int count = flow_.stage() == Stage::menu ? static_cast<int>(items.size())
                          : flow_.stage() == Stage::channels ? static_cast<int>(targets.size())
                                                             : 0;
        int &row = flow_.row();
        row = count > 0 ? std::clamp(row, 0, count - 1) : 0;
        if (input.is_pressed(hui::Action::back))
        {
            flow_.back();
            feedback.play(hui::audio::Cue::modal_close);
            return;
        }
        if (count > 0 && (input.nav == hui::Direction::up || input.nav == hui::Direction::down))
        {
            const int next = row + (input.nav == hui::Direction::down ? 1 : -1);
            if (next >= 0 && next < count)
            {
                row = next;
                feedback.play(hui::audio::Cue::focus);
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            return;
        }
        if (!input.is_pressed(hui::Action::confirm))
            return;
        discord::mod::Command cmd;
        bool send_now = false;
        switch (flow_.stage())
        {
        case Stage::menu:
            send_now = flow_.pick(items[static_cast<std::size_t>(row)], cmd, now_ms);
            feedback.play(send_now ? hui::audio::Cue::select : hui::audio::Cue::modal_open);
            break;
        case Stage::channels:
            if (!targets.empty())
                send_now = flow_.pick_channel(targets[static_cast<std::size_t>(row)]->id, cmd, now_ms);
            feedback.play(hui::audio::Cue::select);
            break;
        case Stage::confirm:
            send_now = flow_.confirm(cmd, now_ms);
            feedback.play(hui::audio::Cue::select);
            break;
        case Stage::done:
        case Stage::failed:
            flow_.back();
            feedback.play(hui::audio::Cue::focus);
            break;
        default:
            break;
        }
        if (send_now)
        {
            discord::UiAction a;
            a.kind = discord::UiAction::Kind::mod_member;
            a.guild_id = cmd.guild_id;
            a.user_id = cmd.user_id;
            a.channel_id = cmd.channel_id;
            a.text = cmd.verb();
            a.on = cmd.on;
            discord::Request r;
            if (discord::to_request(a, r))
            {
                requests.push_back(r);
                if (!has_result_channel(s))
                    flow_.sent_unconfirmed();
            }
            else
                flow_.finish(false, discord::kNeedsPatch);
        }
    }

    void draw(const discord::Snapshot &s, const Ink &ink, DrawList &list) const
    {
        using namespace style;
        using Stage = discord::mod::Flow::Stage;
        namespace ui = hui::ui;
        namespace gfx = hui::gfx;
        if (!flow_.open_now())
            return;
        const discord::Guild *g = guild_in(s, flow_.guild());
        if (!g)
            return;
        const discord::User *u = discord::find_user(s, flow_.user());
        const std::string name = u && !u->loading ? u->name : std::string("this member");
        if (flow_.stage() == Stage::confirm)
        {
            confirm_card(list, ink, "Kick " + name + "?",
                         "They leave " + g->name + " at once and can rejoin only with a new invite.", "Kick");
            return;
        }
        const std::vector<discord::mod::Item> items = discord::mod::items(s, *g, flow_.user());
        const std::vector<const discord::Room *> targets = discord::mod::move_targets(s, *g, flow_.user());
        list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.6f));
        const bool channels = flow_.stage() == Stage::channels;
        const int rows = channels ? std::min<int>(static_cast<int>(targets.size()), 7) : static_cast<int>(items.size());
        const Rect card{560.0f, 200.0f, 800.0f, 220.0f + static_cast<float>(std::max(rows, 1)) * 84.0f};
        list.shadow(card, 26.0f, 50.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(card, 26.0f, kRaised);
        if (u)
        {
            discord::User face = *u;
            face.voice_room.clear();
            avatar(list, ink, face, card.x + 76.0f, card.y + 76.0f, 40.0f, false);
        }
        ui::text(list, ink.fonts.display, fit(ink.fonts.display, channels ? "Move " + name + " to" : name, 40.0f, card.w - 180.0f),
                 card.x + 136.0f, card.y + 72.0f, 40.0f, kText);
        ui::text(list, ink.fonts.regular, fit(ink.fonts.regular, "Moderator actions · " + g->name, 22.0f, card.w - 180.0f),
                 card.x + 136.0f, card.y + 108.0f, 22.0f, kDim);
        const int first = channels ? std::max(0, flow_.row() - 6) : 0;
        for (int i = 0; i < rows; ++i)
        {
            const int at = first + i;
            const Rect r{card.x + 32.0f, card.y + 140.0f + static_cast<float>(i) * 84.0f, card.w - 64.0f, 72.0f};
            const bool focused = flow_.row() == at && (flow_.stage() == Stage::menu || channels);
            list.rounded_rect(r, 16.0f, focused ? kRaisedHigh : Color::rgb(0x1d2026));
            std::string label;
            if (channels)
                label = targets[static_cast<std::size_t>(at)]->name;
            else
                label = items[static_cast<std::size_t>(at)].label;
            const bool danger = !channels && items[static_cast<std::size_t>(at)].act == discord::mod::Act::kick;
            if (channels)
                speaker(list, r.x + 34.0f, r.cy(), 26.0f, kDim);
            ui::text(list, ink.fonts.semibold, fit(ink.fonts.semibold, label, 27.0f, r.w - 90.0f),
                     r.x + (channels ? 64.0f : 28.0f), r.cy() + 9.0f, 27.0f, danger ? kDnd : kText);
            if (focused)
                focus_outline(list, r, 16.0f, 1.0f);
        }
        std::string note = flow_.message();
        if (flow_.stage() == Stage::pending)
            note = "Sending…";
        if (!note.empty())
            ui::text(list, ink.fonts.regular, fit(ink.fonts.regular, note, 22.0f, card.w - 64.0f), card.x + 32.0f,
                     card.y + card.h - 34.0f, 22.0f, flow_.stage() == Stage::failed ? kDnd : kDim);
        const ui::Hint hints[] = {{ui::Button::cross, "Select"}, {ui::Button::circle, "Back"}};
        ui::HintLayout l;
        l.size = 32.0f;
        l.text_size = 22.0f;
        l.cy = card.y + card.h + 44.0f;
        l.item_gap = 34.0f;
        ui::draw_hints(list, ink.fonts, hint_glyphs(), hints, 2, card.x + card.w, true, l);
    }

  private:
    // The guild by id (a plain search: the call view's host tests link no find_guild).
    static const discord::Guild *guild_in(const discord::Snapshot &s, const std::string &id)
    {
        for (const discord::Guild &g : s.guilds)
            if (g.id == id)
                return &g;
        return nullptr;
    }
    // The client's answer to the last moderator request (Snapshot::mod_result, ui-patches); absent
    // in an unpatched build, where a send is reported as sent but unconfirmed.
    template <class S>
    static std::uint64_t result_seq(const S &s)
    {
        if constexpr (requires { s.mod_result.seq; })
            return s.mod_result.seq;
        else
            return 0;
    }
    template <class S>
    static constexpr bool has_result_channel(const S &)
    {
        return requires(const S &x) { x.mod_result.seq; };
    }
    template <class S>
    void read_result(const S &s)
    {
        if constexpr (requires { s.mod_result.seq; s.mod_result.ok; s.mod_result.message; })
        {
            if (s.mod_result.seq != seen_)
            {
                seen_ = s.mod_result.seq;
                flow_.finish(s.mod_result.ok, s.mod_result.message);
            }
        }
    }

    discord::mod::Flow flow_;
    std::uint64_t seen_ = 0;
};

} // namespace screens
