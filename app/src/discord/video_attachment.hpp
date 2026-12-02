// ps5-discord - A video posted in a chat or DM: which attachments play here, and the player's state.
// Pure (no clock, no I/O): screens/chat.cpp drives it with the frame's dt, tests/chat_video_dates.cpp
// checks it. The core's side is src/video_file.h.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   idle --open--> loading --the sound starts (note_playing)--> playing --it ends--> ended
//                     '--kLoadSeconds--> failed                    ended / failed --open--> loading
//
// Playing is what a voice message does (Request::voice_note_play): the core downloads the file and
// answers with its sound; while that plays the pictures are asked for as a watched user's would be
// (Request::video_watch, kFeed).
#pragma once

#include <cctype>
#include <cstdlib>
#include <string>

#include "discord/model.hpp"

namespace discord::video
{

inline constexpr const char *kFeed = "001"; // src/video_file.h VFILE_USER
inline constexpr double kMaxMb = 16.0;      // src/http.c HTTP_MAX_REPLY

inline std::string extension(const std::string &name)
{
    const std::size_t dot = name.rfind('.');
    std::string e = dot == std::string::npos ? std::string() : name.substr(dot + 1);
    for (char &c : e)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

inline bool is_video(const Attachment &a)
{
    const std::string e = extension(a.name);
    return !a.image && !a.voice &&
           (e == "mp4" || e == "mov" || e == "m4v" || e == "webm" || e == "mkv" || e == "avi");
}

// Why it cannot play here, known before any download ("" when it may): the container, the size.
inline std::string refusal(const Attachment &a)
{
    const std::string e = extension(a.name);
    if (e != "mp4" && e != "mov" && e != "m4v")
        return "." + e + " videos can't be played on this console.";
    if (a.url.empty())
        return "This video has no address.";
    char *unit = nullptr;
    const double size = std::strtod(a.size_text.c_str(), &unit);
    if (unit && std::string(unit).find("MB") != std::string::npos && size >= kMaxMb)
        return "Too large to play here (" + a.size_text + ", 16 MB at most).";
    return {};
}

// The media proxy's still of the video (its first picture), as Discord's clients ask for it.
// HYPOTHESIS until seen on the console: format=jpeg works for videos as it does for pictures.
inline std::string poster_url(const Attachment &a)
{
    if (a.url.find("media.discordapp.net/") == std::string::npos)
        return {}; // the CDN itself would send the whole video
    return a.url + (a.url.find('?') == std::string::npos ? "?" : "&") + "format=jpeg&width=480&height=270";
}

class Player
{
  public:
    enum class State
    {
        idle,
        loading, // downloading, and the sound being decoded
        playing,
        ended,
        failed,
    };
    static constexpr float kLoadSeconds = 35.0f; // the client gives the core 30 s

    State state() const { return state_; }
    const std::string &url() const { return url_; }
    const std::string &error() const { return error_; }
    float seconds() const { return seconds_; } // in this state
    bool active() const { return state_ == State::loading || state_ == State::playing; }

    // Starts (or starts again). False with state failed when refusal() says why.
    bool open(const Attachment &a)
    {
        url_ = a.url;
        error_ = refusal(a);
        enter(error_.empty() ? State::loading : State::failed);
        return error_.empty();
    }
    void close()
    {
        url_.clear();
        error_.clear();
        enter(State::idle);
    }
    // note_playing: the URL whose sound plays now (Snapshot::note_playing).
    void update(float dt, const std::string &note_playing)
    {
        seconds_ += dt;
        const bool sounding = !url_.empty() && note_playing == url_;
        if (state_ == State::loading && sounding)
            enter(State::playing);
        else if (state_ == State::loading && seconds_ > kLoadSeconds)
        {
            error_ = "This video can't be played here (it needs H.264 in an MP4 or MOV, 16 MB at most).";
            enter(State::failed);
        }
        else if (state_ == State::playing && !sounding)
            enter(State::ended);
    }
    // Whose frames to ask the core for this frame ("" none).
    const char *feed() const { return state_ == State::playing ? kFeed : ""; }

  private:
    void enter(State s)
    {
        state_ = s;
        seconds_ = 0.0f;
    }
    State state_ = State::idle;
    std::string url_, error_;
    float seconds_ = 0.0f;
};

} // namespace discord::video
