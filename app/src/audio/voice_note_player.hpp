// ps5-discord - Plays a received voice message: mono S16 48 kHz PCM (decoded by the core,
// /api/voice_note/pcm) fed into a mixer stream ring as the ring has room.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Game thread only: play() and stop() from the screen's requests, pump() once a frame. The
// audio thread reads the ring.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "audio/stream_ring.hpp"

namespace hui::audio
{

class VoiceNotePlayer
{
  public:
    void play(std::string url, std::vector<std::int16_t> pcm)
    {
        url_ = std::move(url);
        pcm_ = std::move(pcm);
        at_ = 0;
        if (pcm_.empty())
            url_.clear();
    }
    void stop()
    {
        url_.clear();
        pcm_.clear();
        at_ = 0;
    }
    // The message playing ("" none): the chat shows Stop on it.
    const std::string &playing() const
    {
        return url_;
    }
    // Moves what fits into ring (stereo float); done when everything went in.
    void pump(StreamRing &ring)
    {
        if (url_.empty())
            return;
        float stereo[2 * 512];
        while (at_ < pcm_.size())
        {
            const std::size_t room = std::min<std::size_t>(ring.space(), 512);
            if (room == 0)
                return;
            const std::size_t n = std::min(room, pcm_.size() - at_);
            for (std::size_t i = 0; i < n; ++i)
                stereo[2 * i] = stereo[2 * i + 1] = static_cast<float>(pcm_[at_ + i]) / 32768.0f;
            ring.write(stereo, n);
            at_ += n;
        }
        stop(); // all queued: the last of it plays from the ring
    }

  private:
    std::string url_;
    std::vector<std::int16_t> pcm_;
    std::size_t at_ = 0;
};

} // namespace hui::audio
