// ps5-discord - Watching one participant's camera in the call view: when to ask the core for a
// frame and what the viewer shows (Phase 2b, src/video_frame.h has the wire side).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Pure (no clock, no I/O, no lock): the client's video thread drives it under its own mutex with
// steady milliseconds, and tests/video_viewer.cpp checks it.
//
//   idle --watch--> waiting --frame--> playing --(no frame kEndedMs, or 404)--> ended
//                                         ^------------------frame---------------'
//   any --stop, or no keep() for kKeepAliveMs--> idle      any --409--> disabled
//
//   - one request in flight at most: due() is false until finish() answers the ticket;
//   - a response for an older watch (a ticket of another generation) is dropped, and so is a
//     frame whose seq is not newer than the last accepted one;
//   - paced: after a frame the next request waits kFrameIntervalMs (15 fps at most), after
//     "nothing newer" kRetryMs, after "no stream" or a failure longer.
#pragma once

#include <cstdint>
#include <string>

namespace discord
{

class VideoViewer
{
  public:
    enum class State
    {
        idle,     // nobody watched: never fetches
        waiting,  // watching, no frame yet ("Waiting for video…")
        playing,  // frames arriving
        ended,    // frames stopped ("Stream ended"); a new frame plays again
        disabled, // the core's video_decode pref is 0
    };
    // What the core answered (GET /api/video_frame).
    enum class Result
    {
        frame,    // 200: a picture with seq
        none,     // 204: nothing newer yet, or paced
        gone,     // 404: no decoder for the user
        disabled, // 409: decoding is off
        failed,   // no answer, a bad body, anything else
    };
    struct Ticket
    {
        std::uint64_t generation = 0;
        std::uint64_t after = 0; // the seq the request asks to be newer than
    };

    static constexpr std::int64_t kFrameIntervalMs = 67; // 15 fps cap (1000/15 = 66.7), from the answer: the core sees more
    static constexpr std::int64_t kRetryMs = 33;
    static constexpr std::int64_t kGoneRetryMs = 250;
    static constexpr std::int64_t kFailRetryMs = 500;
    static constexpr std::int64_t kDisabledRetryMs = 2000;
    static constexpr std::int64_t kEndedMs = 3000;     // playing with no frame this long: ended
    static constexpr std::int64_t kKeepAliveMs = 750;  // the screen stopped asking: stop

    // Starts watching user (a different user, or after stop: a new generation, no frame yet).
    // The same user while active only keeps the watch alive.
    void watch(const std::string &user, std::int64_t now)
    {
        if (user.empty())
        {
            stop();
            return;
        }
        kept_ = now;
        if (state_ != State::idle && user == user_)
            return;
        user_ = user;
        ++generation_;
        state_ = State::waiting;
        in_flight_ = false;
        seq_ = 0;
        next_at_ = now;
        last_frame_ = 0;
        frames_ = 0;
    }
    void stop()
    {
        if (state_ == State::idle)
            return;
        ++generation_;
        state_ = State::idle;
        user_.clear();
        in_flight_ = false;
        seq_ = 0;
    }
    // Ends the watch when the screen has not asked for it lately (it was left by any route).
    void tick(std::int64_t now)
    {
        if (state_ == State::idle)
            return;
        if (now - kept_ > kKeepAliveMs)
        {
            stop();
            return;
        }
        if (state_ == State::playing && now - last_frame_ > kEndedMs)
            state_ = State::ended;
    }
    // A request may start now.
    bool due(std::int64_t now) const
    {
        return state_ != State::idle && !in_flight_ && now >= next_at_;
    }
    Ticket begin(std::int64_t now)
    {
        (void)now;
        in_flight_ = true;
        return {generation_, seq_};
    }
    // The answer to ticket t. Returns true only for a frame to show (newer, this watch).
    bool finish(const Ticket &t, Result r, std::uint64_t seq, std::int64_t now)
    {
        if (t.generation != generation_ || state_ == State::idle)
            return false; // an older watch's answer: its request is not ours to close
        in_flight_ = false;
        switch (r)
        {
        case Result::frame:
            if (seq <= seq_)
            {
                next_at_ = now + kRetryMs; // stale: ask again soon
                ++stale_;
                return false;
            }
            seq_ = seq;
            state_ = State::playing;
            last_frame_ = now;
            ++frames_;
            next_at_ = now + kFrameIntervalMs;
            return true;
        case Result::none:
            next_at_ = now + kRetryMs;
            if (state_ == State::disabled)
                state_ = frames_ ? State::playing : State::waiting;
            if (state_ == State::playing && now - last_frame_ > kEndedMs)
                state_ = State::ended;
            return false;
        case Result::gone:
            next_at_ = now + kGoneRetryMs;
            if (state_ == State::playing || (state_ == State::disabled && frames_))
                state_ = State::ended;
            else if (state_ == State::disabled)
                state_ = State::waiting; // the decoder may open on the first keyframe
            return false;
        case Result::disabled:
            next_at_ = now + kDisabledRetryMs;
            state_ = State::disabled;
            return false;
        case Result::failed:
            next_at_ = now + kFailRetryMs;
            return false;
        }
        return false;
    }

    State state() const { return state_; }
    const std::string &user() const { return user_; }
    bool in_flight() const { return in_flight_; }
    std::uint64_t seq() const { return seq_; }
    std::uint64_t generation() const { return generation_; }
    unsigned frames() const { return frames_; }
    unsigned stale() const { return stale_; }
    std::int64_t next_at() const { return next_at_; }

  private:
    State state_ = State::idle;
    std::string user_;
    std::uint64_t generation_ = 0;
    std::uint64_t seq_ = 0;
    bool in_flight_ = false;
    std::int64_t next_at_ = 0, kept_ = 0, last_frame_ = 0;
    unsigned frames_ = 0, stale_ = 0;
};

// What Watch stream asks the core for: someone's Go Live is their id with a 0 in front (it comes
// from its own voice server, src/stream_watch.h), their camera is the id itself.
inline std::string watch_feed(const std::string &user, bool go_live)
{
    return go_live && !user.empty() ? "0" + user : user;
}

// The viewer's words for a state ("" while playing or idle).
inline const char *video_state_text(VideoViewer::State s)
{
    switch (s)
    {
    case VideoViewer::State::waiting: return "Waiting for video…";
    case VideoViewer::State::ended: return "Stream ended";
    case VideoViewer::State::disabled: return "Video decoding is off";
    default: return "";
    }
}

} // namespace discord
