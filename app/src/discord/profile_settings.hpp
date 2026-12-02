// ps5-discord - Settings parity with desktop's My Account / Profile, as far as the client can go.
// Pure: tests/ui_batch.cpp checks the validation and the status choices.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Can do (through the core's /api/profile, src/web.c):
//   display name    PATCH /users/@me           {"global_name": "..."}  1-32 characters, "" clears it
//   status          PATCH /users/@me/settings  {"status": "online"|"idle"|"dnd"|"invisible"}
//   custom status   PATCH /users/@me/settings  {"custom_status": {"text": "..."}} or null, <= 128
// Cannot (stated in the Account section, not faked):
//   username        Discord asks for the account password (and MFA) on this route: the client never
//                   holds the password (QR / browser sign-in), so it cannot.
//   avatar / banner PATCH /users/@me {"avatar": data URI} exists, but the console has no picture to
//                   send: no file picker, no camera roll. Needs an image source first.
//   email, phone, password, 2FA, connections, billing: password- or browser-gated; not offered.
#pragma once

#include <cstdint>
#include <string>

#include "discord/model.hpp"

namespace discord::profile
{

inline constexpr int kDisplayNameMax = 32;
inline constexpr int kCustomStatusMax = 128;

// Characters in UTF-8 text (code points), for Discord's length limits.
inline int code_points(const std::string &t)
{
    int n = 0;
    for (unsigned char c : t)
        n += (c & 0xC0) != 0x80;
    return n;
}

inline std::string trimmed(const std::string &t)
{
    const std::size_t a = t.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return {};
    const std::size_t b = t.find_last_not_of(" \t\r\n");
    return t.substr(a, b - a + 1);
}

// "" when fine, else the sentence to show.
inline std::string check_display_name(const std::string &raw)
{
    const std::string t = trimmed(raw);
    if (code_points(t) > kDisplayNameMax)
        return "Display names are at most 32 characters.";
    for (unsigned char c : t)
        if (c < 0x20)
            return "Display names cannot hold control characters.";
    return {};
}
inline std::string check_custom_status(const std::string &raw)
{
    if (code_points(trimmed(raw)) > kCustomStatusMax)
        return "Custom status is at most 128 characters.";
    return {};
}

struct StatusChoice
{
    const char *key;   // what Discord's settings take
    const char *label; // what the row says
};
inline constexpr StatusChoice kStatuses[] = {
    {"online", "Online"},
    {"idle", "Idle"},
    {"dnd", "Do Not Disturb"},
    {"invisible", "Invisible"},
};
inline constexpr int kStatusCount = 4;

// The account's current status and custom status are NOT known: the core does not read them and the
// client sets User::presence of ourselves to online (client.cpp apply_tree). So the rows claim none
// (level -1 selects nothing) and every choice is sent, "Online" included.
inline constexpr int kStatusUnknown = -1;

// The client's error for the last profile change (Snapshot::profile_error, ui-patches), "" without it.
template <class S>
inline std::string error_of(const S &s)
{
    if constexpr (requires { s.profile_error; })
        return s.profile_error;
    else
        return {};
}

} // namespace discord::profile
