// ps5-discord - A big call: pages of the participant grid, and whose cameras play on the page shown.
// Pure (no drawing, no I/O, no clock): screens/voice.cpp drives it, tests/video_live.cpp checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Pages: up to kPageTiles people are one grid, in the call's order, as before. More people are pages of
//   kPageTiles, cameras first (each group in the call's order), so nobody is behind a "+N" any more.
// Live: at most VLIVE_BUDGET (src/video_live.h) cameras of the page are decoded. With more on the page they
//   take turns: every kTurnMs the places go to the cameras that have waited longest. The focused tile and
//   whoever speaks get a place within kSwapMs, but together at most half of them, so no camera waits for
//   ever. The others keep their last picture.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../../../src/video_live.h"
#include "discord/call_grid.hpp"

namespace discord::pages
{

inline constexpr int kPageTiles = 12;          // 4 x 3 tiles of about 448 x 208
inline constexpr std::int64_t kTurnMs = 8000;  // a camera needs up to a second for its keyframe
inline constexpr std::int64_t kSwapMs = 3000;  // focus and speakers: at most one place in this long

inline int count(int people)
{
    return people <= kPageTiles ? 1 : (people + kPageTiles - 1) / kPageTiles;
}
inline int clamp(int page, int people)
{
    return std::clamp(page, 0, count(people) - 1);
}
inline int first(int page)
{
    return page * kPageTiles;
}
inline int size(int page, int people)
{
    return std::clamp(people - first(page), 0, kPageTiles);
}

// The order the pages show people in: indices into tiles, each exactly once.
inline std::vector<int> order(const std::vector<grid::Tile> &tiles)
{
    std::vector<int> out;
    for (int i = 0; i < static_cast<int>(tiles.size()); ++i)
        out.push_back(i);
    if (tiles.size() > static_cast<std::size_t>(kPageTiles))
        std::stable_partition(out.begin(), out.end(), [&](int i) {
            const grid::Tile &t = tiles[static_cast<std::size_t>(i)];
            return t.video_on && !t.ringing;
        });
    return out;
}

// Whose cameras play now. Call it every frame with the page's tiles.
class Turns
{
  public:
    static constexpr std::size_t kBudget = VLIVE_BUDGET;

    const std::vector<std::string> &update(const std::vector<grid::Tile> &page, int focused, std::int64_t now)
    {
        std::vector<std::string> cams;
        for (const grid::Tile &t : page)
            if (t.video_on && !t.ringing)
                cams.push_back(t.user_id);
        const auto on = [&](const std::string &u) { return std::find(cams.begin(), cams.end(), u) != cams.end(); };
        std::erase_if(live_, [&](const std::string &u) { return !on(u); });
        if (cams.size() <= kBudget)
        {
            live_ = cams;
            turn_at_ = now;
        }
        else if (live_.empty() || now - turn_at_ >= kTurnMs)
            turn(page, cams, focused, now);
        else
        {
            for (const std::string &u : waiting(cams)) // a camera left: its place goes on at once
                if (live_.size() < kBudget)
                    live_.push_back(u);
            swap(page, focused, now);
        }
        for (const std::string &u : live_)
            played_[u] = now;
        if (played_.size() > 400) // people of earlier calls
            std::erase_if(played_, [&](const auto &kv) { return now - kv.second > 60 * kTurnMs; });
        return live_;
    }
    const std::vector<std::string> &live() const
    {
        return live_;
    }
    void reset()
    {
        live_.clear();
        played_.clear();
    }

  private:
    bool is_live(const std::string &u) const
    {
        return std::find(live_.begin(), live_.end(), u) != live_.end();
    }
    // The focused tile, then who speaks, with a camera: at most half the places.
    static std::vector<std::string> pins(const std::vector<grid::Tile> &page, int focused)
    {
        std::vector<std::string> out;
        const auto add = [&](const grid::Tile &t) {
            if (t.video_on && !t.ringing && out.size() < kBudget / 2 &&
                std::find(out.begin(), out.end(), t.user_id) == out.end())
                out.push_back(t.user_id);
        };
        if (focused >= 0 && focused < static_cast<int>(page.size()))
            add(page[static_cast<std::size_t>(focused)]);
        for (const grid::Tile &t : page)
            if (t.speaking)
                add(t);
        return out;
    }
    // Cameras without a place, the longest unseen first.
    std::vector<std::string> waiting(const std::vector<std::string> &cams) const
    {
        std::vector<std::string> out;
        for (const std::string &u : cams)
            if (!is_live(u))
                out.push_back(u);
        const auto at = [&](const std::string &u) {
            const auto it = played_.find(u);
            return it == played_.end() ? INT64_MIN : it->second;
        };
        std::stable_sort(out.begin(), out.end(), [&](const std::string &a, const std::string &b) { return at(a) < at(b); });
        return out;
    }
    void turn(const std::vector<grid::Tile> &page, const std::vector<std::string> &cams, int focused, std::int64_t now)
    {
        std::vector<std::string> next = pins(page, focused);
        const auto add = [&](const std::string &u) {
            if (next.size() < kBudget && std::find(next.begin(), next.end(), u) == next.end())
                next.push_back(u);
        };
        for (const std::string &u : waiting(cams))
            add(u);
        for (const std::string &u : live_) // fewer waiting than places: the rest keep theirs
            add(u);
        live_ = next;
        turn_at_ = swap_at_ = now;
    }
    void swap(const std::vector<grid::Tile> &page, int focused, std::int64_t now)
    {
        if (now - swap_at_ < kSwapMs)
            return;
        const std::vector<std::string> want = pins(page, focused);
        for (const std::string &u : want)
        {
            if (is_live(u))
                continue;
            for (std::string &l : live_)
                if (std::find(want.begin(), want.end(), l) == want.end())
                {
                    l = u;
                    swap_at_ = now;
                    return;
                }
        }
    }

    std::vector<std::string> live_;
    std::map<std::string, std::int64_t> played_; // when each last had a place
    std::int64_t turn_at_ = 0, swap_at_ = 0;
};

// What the client asks the core to decode, at most VLIVE_BUDGET: the camera open in the viewer, then the
// tiles wanted. unplanned: the grid is not on screen and wanted is every camera; who already has a place
// keeps it then, so a camera that comes on does not push another out.
inline std::vector<std::string> live_list(const std::string &watched, const std::vector<std::string> &wanted,
                                          const std::vector<std::string> &cameras, const std::vector<std::string> &before,
                                          bool unplanned)
{
    std::vector<std::string> out;
    const auto add = [&](const std::string &u) {
        if (out.size() < static_cast<std::size_t>(VLIVE_BUDGET) &&
            std::find(cameras.begin(), cameras.end(), u) != cameras.end() &&
            std::find(out.begin(), out.end(), u) == out.end())
            out.push_back(u);
    };
    add(watched); // a Go Live ("0<id>") is no camera: it has a decoder of its own
    if (unplanned)
        for (const std::string &u : before)
            if (std::find(wanted.begin(), wanted.end(), u) != wanted.end())
                add(u);
    for (const std::string &u : wanted)
        add(u);
    return out;
}

// A tile whose camera has no place keeps its last picture: while the camera is on, the call is up and
// video is not Off.
inline bool keep_still(const Snapshot &s, const std::string &user)
{
    return s.voice.state == VoiceState::connected && s.prefs.video_mode > 0 && s.voice.cameras.count(user) != 0;
}

// "20 people · 17 cameras · 4 live", under "Page 1/2".
inline std::string line(int people, int cameras, int live)
{
    std::string out = std::to_string(people) + " people · " + std::to_string(cameras) + (cameras == 1 ? " camera" : " cameras");
    if (cameras > live)
        out += " · " + std::to_string(live) + " live";
    return out;
}

} // namespace discord::pages
