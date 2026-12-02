// ps5-discord - The call view's per-participant video indicator: CAM, LIVE or SCREEN, and what
// selecting it offers. Pure (no clock, no I/O): the call view feeds it the snapshot each frame
// with steady milliseconds; tests/video_badge.cpp checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   inputs per user:  camera  (GET /api/voice video[].camera: a camera or any video on)
//                     screen  (video[].screen: an op 12 stream of type "screen" is active)
//                     live    (the voice state's self_stream: Go Live in that channel)
//   shown:            SCREEN > LIVE > CAM > none (the strongest wins)
//   hysteresis:       a badge stays kHoldMs after its input drops (op 12 / voice-state updates
//                     arrive separately and can blink), a stronger one replaces it at once
//   action:           any badge offers Watch stream while the video mode lets watching run;
//                     Off says why instead (the toggle is in Settings)
#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace discord
{

enum class VideoBadge : std::uint8_t
{
    none = 0,
    cam = 1,
    live = 2,
    screen = 3,
};

inline const char *video_badge_text(VideoBadge b)
{
    switch (b)
    {
    case VideoBadge::cam: return "CAM";
    case VideoBadge::live: return "LIVE";
    case VideoBadge::screen: return "SCREEN";
    default: return "";
    }
}

// What a person has on, for their tile. GET /api/voice says camera for ANY video of theirs on the
// call's connection, a screen share there included, so with screen on it proves no camera; the voice
// state's self_video does. A Go Live is on its own connection and says nothing about the camera.
//   camera only   their video plays in the tile                          CAM
//   share only    never inline: a screen share tile with Watch           SCREEN or LIVE
//   both          the camera plays in the tile, the share is marked too  SCREEN or LIVE, and CAM
enum class VideoKind : std::uint8_t
{
    none = 0,
    camera = 1,
    share = 2,
    both = 3,
};
// video / screen: video[].camera and .screen; live: self_stream (Go Live); self_video: the voice state's.
inline VideoKind video_kind(bool video, bool screen, bool live, bool self_video)
{
    const bool camera = self_video || (video && !screen);
    const bool share = screen || live;
    return static_cast<VideoKind>((camera ? 1 : 0) | (share ? 2 : 0));
}
inline bool has_camera(VideoKind k) { return (static_cast<int>(k) & 1) != 0; }
inline bool has_share(VideoKind k) { return (static_cast<int>(k) & 2) != 0; }

enum class BadgeAction : std::uint8_t
{
    none = 0,          // nothing to offer
    watch = 1,         // "Watch stream" (the existing viewer path)
    stop = 2,          // already watching this user: "Stop watching"
    video_off = 3,     // the video mode is Off: say so, ask nothing of the core
};

class VideoBadges
{
  public:
    static constexpr std::int64_t kHoldMs = 1500;

    struct In
    {
        bool camera = false, live = false, screen = false;
    };

    // One user's inputs this frame; returns the badge to draw.
    VideoBadge update(const std::string &user, const In &in, std::int64_t now)
    {
        Entry &e = users_[user];
        const VideoBadge raw = in.screen ? VideoBadge::screen
                               : in.live ? VideoBadge::live
                               : in.camera ? VideoBadge::cam
                                           : VideoBadge::none;
        if (raw >= e.shown)
        {
            if (raw != e.shown)
                ++e.changes;
            e.shown = raw;
            e.seen = now;
        }
        else if (now - e.seen >= kHoldMs) // weaker for long enough: step to what is true now
        {
            ++e.changes;
            e.shown = raw;
            e.seen = now;
        }
        return e.shown;
    }
    VideoBadge shown(const std::string &user) const
    {
        const auto it = users_.find(user);
        return it == users_.end() ? VideoBadge::none : it->second.shown;
    }
    unsigned changes(const std::string &user) const
    {
        const auto it = users_.find(user);
        return it == users_.end() ? 0u : it->second.changes;
    }
    void forget(const std::string &user) { users_.erase(user); }
    void clear() { users_.clear(); }

    // What selecting the user's badge offers. video_mode: prefs video_mode (0 Off).
    BadgeAction action(const std::string &user, const std::string &watching, int video_mode) const
    {
        const VideoBadge b = shown(user);
        if (b == VideoBadge::none)
            return BadgeAction::none;
        if (!watching.empty() && watching == user)
            return BadgeAction::stop;
        if (video_mode <= 0)
            return BadgeAction::video_off;
        return BadgeAction::watch;
    }

  private:
    struct Entry
    {
        VideoBadge shown = VideoBadge::none;
        std::int64_t seen = 0;
        unsigned changes = 0;
    };
    std::map<std::string, Entry> users_;
};

} // namespace discord
