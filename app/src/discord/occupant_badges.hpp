// ps5-discord - The small marks after a name in a voice channel's occupant list (the Hub's middle
// column), as Discord's desktop shows them: a camera when their camera is on, a screen when they
// share their screen or Go Live. Pure: tests/ui_batch.cpp checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Sources, strongest first, all already in the snapshot (no new data):
//   - the voice state's own flags when the client carries them (VoiceSeat::video / ::stream,
//     self_video / self_stream from the tree; read through `requires`);
//   - our own call's video list (/api/voice video[]: Voice::cameras / Voice::screens);
//   - the friend's voice state self_stream (User::streaming: Go Live).
#pragma once

#include <string>

#include "discord/model.hpp"

namespace discord
{

struct OccupantMarks
{
    bool camera = false;
    bool screen = false; // a screen share or Go Live
    bool any() const { return camera || screen; }
};

template <class SeatT>
inline bool seat_flag_video(const SeatT &seat)
{
    if constexpr (requires { seat.video; })
        return seat.video;
    else
        return false;
}
template <class SeatT>
inline bool seat_flag_stream(const SeatT &seat)
{
    if constexpr (requires { seat.stream; })
        return seat.stream;
    else
        return false;
}

// channel_id: the voice channel the seat is in.
inline OccupantMarks occupant_marks(const Snapshot &s, const std::string &channel_id, const VoiceSeat &seat)
{
    OccupantMarks m;
    m.camera = seat_flag_video(seat);
    m.screen = seat_flag_stream(seat);
    const bool our_call = s.voice.active() && s.voice.channel_id == channel_id;
    if (our_call)
    {
        m.camera = m.camera || s.voice.cameras.count(seat.user_id) > 0;
        m.screen = m.screen || s.voice.screens.count(seat.user_id) > 0;
    }
    if (const User *u = find_user(s, seat.user_id); u && u->streaming && u->voice_channel_id == channel_id)
        m.screen = true;
    // The video list names a screen share as video too: a person sharing only their screen shows
    // the screen mark alone, as desktop does.
    if (our_call && m.screen && m.camera && s.voice.screens.count(seat.user_id) && !seat_flag_video(seat))
        m.camera = false;
    return m;
}

} // namespace discord
