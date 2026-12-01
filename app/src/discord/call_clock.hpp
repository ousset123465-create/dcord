// ps5-discord - The call timer: how long this app has been connected to its voice channel.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Counted on this app's own steady clock from the moment it first sees the connection up, as
// Discord's clients do; no server timestamp is trusted. It survives a voice reconnect in the same
// channel (joining/connecting/securing in between), and starts over on a leave or a move.
// The text is worked out per frame from the clock, so it ticks once a second without the
// snapshot changing.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

#include "discord/model.hpp"

namespace discord
{

inline std::int64_t steady_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

class CallClock
{
  public:
    // Feed each /api/voice answer (only real answers: a poll that failed says nothing). Returns
    // when the connection came up on the steady clock, 0 while not connected.
    std::int64_t observe(const Voice &v, std::int64_t now_ms)
    {
        const bool up = v.state == VoiceState::connected && !v.channel_id.empty();
        const bool between = v.state == VoiceState::joining || v.state == VoiceState::connecting ||
                             v.state == VoiceState::securing;
        if (v.channel_id != channel_ || (!up && !between))
        {
            channel_ = up || between ? v.channel_id : std::string();
            since_ = 0; // left, or moved: the next connection starts at 0:00
        }
        if (up && since_ == 0)
            since_ = std::max<std::int64_t>(1, now_ms);
        return up ? since_ : 0;
    }

  private:
    std::string channel_;
    std::int64_t since_ = 0;
};

// 0:07, 42:10, or 1:02:03 past an hour.
inline std::string elapsed_text(std::int64_t ms)
{
    const long total = static_cast<long>(std::max<std::int64_t>(0, ms) / 1000);
    char out[32]; // GCC's format-truncation check needs room for any long; hours are capped too
    if (total >= 3600)
        std::snprintf(out, sizeof out, "%ld:%02ld:%02ld", std::min(total / 3600, 99999L), (total % 3600) / 60,
                      total % 60);
    else
        std::snprintf(out, sizeof out, "%ld:%02ld", total / 60, total % 60);
    return out;
}

// The timer for the call we are in, "" when not connected (or for another channel).
inline std::string call_timer(const Voice &v, std::int64_t now_ms, const std::string &channel_id = {})
{
    if (v.state != VoiceState::connected || v.connected_steady_ms <= 0 ||
        (!channel_id.empty() && channel_id != v.channel_id))
        return {};
    return elapsed_text(now_ms - v.connected_steady_ms);
}

} // namespace discord
