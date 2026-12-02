// ps5-discord - The self-profile sheet (Square on Home), as Discord's click on your own face at the
// bottom left: what it lists and what its buttons do. Pure: tests/hub_perf.cpp checks it;
// screens/self_sheet.hpp draws it and turns its steps into requests.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   closed --Square--> menu --Cross: Status--------> picker --Cross--> menu (status sent)
//                           --Cross: Custom status-> typing --R2-----> menu (text sent)
//                           --Cross: Display name--> typing --R2-----> menu (text sent)
//                           --Cross: Profile settings-> closed (Settings > Account opens)
//                           --Cross: Return to call, or Square in a call-> closed (the call opens)
//   picker / typing --Circle--> menu;  menu --Circle, or Square out of a call--> closed
//
// The status choices, length limits and the send itself are profile_settings.hpp's and
// /api/profile's, as Settings > Account uses them; nothing is kept twice.
//
// The current status and custom status: Snapshot::self_status / self_custom when the client carries
// them (GET /api/profile), else what was set from this console this session, else not known, and
// then the sheet says so instead of claiming one.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "discord/profile_settings.hpp"

namespace discord::profile
{

// The account's status as Discord has it ("online", "idle", "dnd", "invisible"), "" not known.
template <class S>
inline std::string known_status(const S &s)
{
    if constexpr (requires { s.self_status; })
        return s.self_status;
    else
        return {};
}
template <class S>
inline std::string known_custom(const S &s)
{
    if constexpr (requires { s.self_custom; })
        return s.self_custom;
    else
        return {};
}

// The kStatuses index of a key, kStatusUnknown for none of them.
inline int status_index(const std::string &key)
{
    for (int i = 0; i < kStatusCount; ++i)
        if (key == kStatuses[i].key)
            return i;
    return kStatusUnknown;
}

enum class SheetRow : std::uint8_t
{
    status,
    custom_status,
    display_name,
    settings,
    call, // only while in one
};

// What a button asked for.
struct SheetStep
{
    enum class Kind : std::uint8_t
    {
        none,
        send,     // a profile change: key (global_name, status, custom_status) and text
        type,     // the keyboard, for row custom_status or display_name
        settings, // Settings > Account
        call,     // the call we are in
        refused,  // the text does not pass profile_settings.hpp's checks: note() says why
    };
    Kind kind = Kind::none;
    std::string key, text;
};

class SelfSheet
{
  public:
    static constexpr std::int64_t kWatchMs = 10000; // a refusal this late is still this change's
    enum class Stage : std::uint8_t
    {
        closed,
        menu,
        picker, // the four statuses
        typing, // the keyboard, for typing_row()
    };

    void open()
    {
        stage_ = Stage::menu;
        row_ = 0;
        note_.clear();
    }
    void close()
    {
        stage_ = Stage::closed;
    }
    static std::vector<SheetRow> rows(bool in_call)
    {
        std::vector<SheetRow> out = {SheetRow::status, SheetRow::custom_status, SheetRow::display_name,
                                     SheetRow::settings};
        if (in_call)
            out.push_back(SheetRow::call);
        return out;
    }
    // Each frame: what is known now, and whether the last change was refused (error_of: the
    // client's words). A refused one goes back to what it was.
    void sync(const std::string &status, const std::string &custom, const std::string &error, std::int64_t now)
    {
        error_ = error;
        if (watching_ && !error.empty() && error != before_)
        {
            if (sent_key_ == "status")
                status_ = old_;
            else if (sent_key_ == "custom_status")
                custom_ = old_;
            note_ = error;
            watching_ = false;
        }
        else if (watching_ && now - since_ >= kWatchMs)
            watching_ = false;
        if (error.empty())
            before_.clear();
        if (!watching_ && !status.empty())
        {
            status_ = status;
            custom_ = custom;
            custom_known_ = true;
        }
    }
    // Up or down; false at the ends.
    bool move(int dy, bool in_call)
    {
        const int count = stage_ == Stage::picker ? kStatusCount
                          : stage_ == Stage::menu ? static_cast<int>(rows(in_call).size())
                                                  : 0;
        int &at = stage_ == Stage::picker ? pick_ : row_;
        if (dy == 0 || at + dy < 0 || at + dy >= count)
            return false;
        at += dy;
        return true;
    }
    SheetStep confirm(bool in_call, std::int64_t now)
    {
        if (stage_ == Stage::picker)
        {
            stage_ = Stage::menu;
            return send("status", kStatuses[std::clamp(pick_, 0, kStatusCount - 1)].key, now);
        }
        if (stage_ != Stage::menu)
            return {};
        const std::vector<SheetRow> all = rows(in_call);
        row_ = std::clamp(row_, 0, static_cast<int>(all.size()) - 1); // the call may have ended under it
        note_.clear();
        switch (all[static_cast<std::size_t>(row_)])
        {
        case SheetRow::status:
            stage_ = Stage::picker;
            pick_ = std::max(0, status_index(status_));
            return {};
        case SheetRow::custom_status:
        case SheetRow::display_name:
            typing_ = all[static_cast<std::size_t>(row_)];
            stage_ = Stage::typing;
            return {SheetStep::Kind::type, {}, {}};
        case SheetRow::settings:
            stage_ = Stage::closed;
            return {SheetStep::Kind::settings, {}, {}};
        case SheetRow::call:
            stage_ = Stage::closed;
            return {SheetStep::Kind::call, {}, {}};
        }
        return {};
    }
    // The keyboard's Done. Refused: the keyboard stays up to fix the text.
    SheetStep typed(const std::string &raw, std::int64_t now)
    {
        if (stage_ != Stage::typing)
            return {};
        const bool name = typing_ == SheetRow::display_name;
        const std::string text = trimmed(raw);
        note_ = name ? check_display_name(text) : check_custom_status(text);
        if (!note_.empty())
            return {SheetStep::Kind::refused, {}, {}};
        stage_ = Stage::menu;
        return send(name ? "global_name" : "custom_status", text, now);
    }
    // Circle (and the keyboard closed): one step back.
    void back()
    {
        stage_ = stage_ == Stage::menu || stage_ == Stage::closed ? Stage::closed : Stage::menu;
        note_.clear();
    }
    // Square, where Square opened the sheet: on to the call when there is one, else away again.
    SheetStep square(bool in_call)
    {
        if (stage_ != Stage::menu)
            return {};
        stage_ = Stage::closed;
        return in_call ? SheetStep{SheetStep::Kind::call, {}, {}} : SheetStep{};
    }
    // The change could not be sent at all (no such request in this build).
    void unsent(const std::string &why)
    {
        if (sent_key_ == "status")
            status_ = old_;
        else if (sent_key_ == "custom_status")
            custom_ = old_;
        watching_ = false;
        note_ = why;
    }

    bool active() const { return stage_ != Stage::closed; }
    Stage stage() const { return stage_; }
    int row() const { return row_; }
    int pick() const { return pick_; }
    SheetRow typing_row() const { return typing_; }
    const std::string &note() const { return note_; }
    int status() const { return status_index(status_); } // kStatuses index, kStatusUnknown
    const std::string &custom() const { return custom_; }
    bool custom_known() const { return custom_known_; }

  private:
    SheetStep send(const std::string &key, const std::string &text, std::int64_t now)
    {
        sent_key_ = key;
        if (key == "status")
        {
            old_ = status_;
            status_ = text;
        }
        else if (key == "custom_status")
        {
            old_ = custom_;
            custom_ = text;
            custom_known_ = true;
        }
        before_ = error_;
        since_ = now;
        watching_ = true;
        note_.clear();
        return {SheetStep::Kind::send, key, text};
    }

    Stage stage_ = Stage::closed;
    int row_ = 0, pick_ = 0;
    SheetRow typing_ = SheetRow::custom_status;
    std::string status_, custom_; // as shown; "" status: not known
    bool custom_known_ = false;
    std::string sent_key_, old_, before_, error_, note_;
    std::int64_t since_ = 0;
    bool watching_ = false;
};

} // namespace discord::profile
