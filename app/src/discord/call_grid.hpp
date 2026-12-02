// ps5-discord - The call view's participant grid, as Discord's desktop lays it out: every person
// gets a square tile, the grid adapts to how many are in the call and always fits the area
// without scrolling. Pure (no drawing, no I/O): screens/voice.cpp draws it and
// tests/ui_batch.cpp checks the maths, the tile states and the video plan.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Layout (n participants, area W x H, gap g between tiles):
//   cols(n) = 1 (n <= 1), 2 (n = 2), 2 (n = 3..4), 3 (n = 5..9), ceil(sqrt(n)) (n >= 10: 4x4, 5x5...)
//   rows(n) = ceil(n / cols)
//   side    = min((W - (cols - 1) g) / cols, (H - (rows - 1) g) / rows)       (square tiles)
//   the grid block (cols * side + (cols - 1) g) x (rows * side + (rows - 1) g) is centred in the
//   area; a last row with fewer tiles is centred on its own, as desktop does.
//   When side would fall below kMinSide the grid keeps the largest count that still fits at
//   kMinSide and its last tile becomes "+N" (the rest): never a scroll.
//
// Video (who gets frames, GET /api/video_frame max_w/max_h):
//   only tiles that are drawn and have a camera / screen on are candidates; at most kMaxFetch
//   (4, src/video_policy.h VTHUMB_MAX) fetch at once, in priority: the focused tile, people
//   speaking, then grid order. Each gets the smallest tier whose height covers the tile's side
//   (cover fill crops the width), and the plan stays inside kPixelBudget (two 640x360 streams):
//   over it, the lowest-priority tiles step down a tier.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#include "discord/model.hpp"
#include "discord/video_badge.hpp"

namespace discord::grid
{

struct Box
{
    float x = 0, y = 0, w = 0, h = 0;
    float cx() const { return x + w * 0.5f; }
    float cy() const { return y + h * 0.5f; }
};

inline constexpr float kGap = 16.0f;
inline constexpr float kMinSide = 96.0f; // below this a face and name no longer read on a TV
inline constexpr int kMaxFetch = 4;      // tiles fetching frames at once (VTHUMB_MAX)

inline int columns_for(int n)
{
    if (n <= 1)
        return 1;
    if (n <= 4)
        return 2; // 2 side by side, 3-4 as 2x2
    if (n <= 9)
        return 3;
    return static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n)))); // 10-16 4x4, 17-25 5x5
}

inline int rows_for(int n, int cols)
{
    return n <= 0 ? 0 : (n + cols - 1) / cols;
}

inline float side_for(int n, const Box &area, float gap = kGap)
{
    if (n <= 0)
        return 0.0f;
    const int cols = columns_for(n), rows = rows_for(n, cols);
    const float by_w = (area.w - static_cast<float>(cols - 1) * gap) / static_cast<float>(cols);
    const float by_h = (area.h - static_cast<float>(rows - 1) * gap) / static_cast<float>(rows);
    return std::max(0.0f, std::min(by_w, by_h));
}

struct Layout
{
    int count = 0;    // participants
    int shown = 0;    // tiles drawn for people (the "+N" tile not included)
    int overflow = 0; // people behind the "+N" tile (0: none)
    int cols = 0, rows = 0;
    float side = 0.0f;
    std::vector<Box> cells; // shown cells, then the "+N" cell when overflow > 0
};

inline Layout layout(int n, const Box &area, float gap = kGap, float min_side = kMinSide)
{
    Layout out;
    out.count = std::max(0, n);
    if (out.count == 0)
        return out;
    int cells = out.count;
    // Too many to read: the largest count that still fits at min_side, its last cell "+N".
    while (cells > 1 && side_for(cells, area, gap) < min_side)
        --cells;
    if (cells < out.count)
    {
        out.shown = std::max(0, cells - 1);
        out.overflow = out.count - out.shown;
    }
    else
        out.shown = out.count;
    out.cols = columns_for(cells);
    out.rows = rows_for(cells, out.cols);
    out.side = side_for(cells, area, gap);
    const float block_h = static_cast<float>(out.rows) * out.side + static_cast<float>(out.rows - 1) * gap;
    const float y0 = area.y + (area.h - block_h) * 0.5f;
    for (int i = 0; i < cells; ++i)
    {
        const int row = i / out.cols, col = i % out.cols;
        const int in_row = std::min(out.cols, cells - row * out.cols); // a short last row is centred
        const float row_w = static_cast<float>(in_row) * out.side + static_cast<float>(in_row - 1) * gap;
        const float x0 = area.x + (area.w - row_w) * 0.5f;
        out.cells.push_back({x0 + static_cast<float>(col) * (out.side + gap),
                             y0 + static_cast<float>(row) * (out.side + gap), out.side, out.side});
    }
    return out;
}

// Controller navigation over the cells: reading order for Left/Right, a column for Up/Down.
// Returns the next index, or -1 when the move leaves the grid (Down off the last row: the controls).
inline int move(const Layout &l, int at, int dx, int dy)
{
    const int cells = static_cast<int>(l.cells.size());
    if (cells == 0)
        return -1;
    if (dx != 0)
    {
        const int next = at + dx;
        return next >= 0 && next < cells ? next : at;
    }
    if (dy < 0)
        return at - l.cols >= 0 ? at - l.cols : at;
    if (dy > 0)
    {
        if (at / l.cols >= l.rows - 1)
            return -1;
        return std::min(at + l.cols, cells - 1);
    }
    return at;
}

// The texture rectangle (0..1, {x, y, w, h}) that fills dst with a src picture, cropped to cover it.
inline Box cover_uv(int src_w, int src_h, float dst_w, float dst_h)
{
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
        return {0, 0, 1, 1};
    const float src = static_cast<float>(src_w) / static_cast<float>(src_h), dst = dst_w / dst_h;
    if (src > dst) // wider: crop the sides
    {
        const float w = dst / src;
        return {(1.0f - w) * 0.5f, 0.0f, w, 1.0f};
    }
    const float h = src / dst; // taller: crop top and bottom
    return {0.0f, (1.0f - h) * 0.5f, 1.0f, h};
}

// ---- one tile's state ----
struct Tile
{
    std::string user_id;
    bool ringing = false; // a DM call still ringing them
    bool muted = false, deafened = false, speaking = false;
    bool muted_for_me = false; // this console's own mute of them
    int volume = 100;          // this console's playback of them
    bool video_on = false;     // a camera or screen is on (the frame may not have arrived)
    bool has_frame = false;    // a decoded frame to draw (Snapshot::thumbs or the watched view)
    VideoBadge badge = VideoBadge::none;
    // What the tile draws: the video over the whole square, or the avatar and name centred.
    bool shows_video() const { return has_frame && !ringing; }
};

struct Seat
{
    std::string user_id;
    bool muted = false, deafened = false, speaking = false, ringing = false;
};

inline Tile tile_for(const Snapshot &s, const Seat &seat, const VideoBadges &badges)
{
    Tile t;
    t.user_id = seat.user_id;
    t.ringing = seat.ringing;
    t.muted = seat.muted;
    t.deafened = seat.deafened;
    t.speaking = seat.speaking && !seat.ringing;
    const UserAudio a = s.voice.audio_of(seat.user_id);
    t.muted_for_me = a.muted;
    t.volume = a.volume;
    t.video_on = s.voice.cameras.count(seat.user_id) || s.voice.screens.count(seat.user_id);
    const auto th = s.thumbs.find(seat.user_id);
    t.has_frame = th != s.thumbs.end() && th->second.texture != 0;
    t.badge = badges.shown(seat.user_id);
    return t;
}

// ---- the video plan ----
struct Tier
{
    unsigned w, h;
};
// src/video_policy.h vq_tier_table (T0..T3); kept here so the app header stays C++ only.
inline constexpr Tier kTiers[] = {{160, 90}, {320, 180}, {480, 270}, {640, 360}};
inline constexpr int kTierCount = 4;
inline constexpr unsigned long kPixelBudget = 2ul * 640ul * 360ul;

// The smallest tier whose height covers a square tile of side px (cover fill), T3 at most.
inline int tier_for_side(float side)
{
    for (int t = 0; t < kTierCount; ++t)
        if (static_cast<float>(kTiers[t].h) >= side)
            return t;
    return kTierCount - 1;
}

struct Want
{
    std::string user_id;
    int tier = 0;
    unsigned max_w = 0, max_h = 0;
};

// Who fetches, at what size. tiles: in grid order, only the drawn ones (index < layout.shown).
// focused: the grid index with the controller's focus (-1 none).
inline std::vector<Want> plan(const Layout &l, const std::vector<Tile> &tiles, int focused)
{
    std::vector<int> order;
    const int shown = std::min<int>(l.shown, static_cast<int>(tiles.size()));
    auto candidate = [&](int i) { return i >= 0 && i < shown && tiles[static_cast<std::size_t>(i)].video_on && !tiles[static_cast<std::size_t>(i)].ringing; };
    if (candidate(focused))
        order.push_back(focused);
    for (int i = 0; i < shown; ++i)
        if (i != focused && candidate(i) && tiles[static_cast<std::size_t>(i)].speaking)
            order.push_back(i);
    for (int i = 0; i < shown; ++i)
        if (candidate(i) && std::find(order.begin(), order.end(), i) == order.end())
            order.push_back(i);
    if (order.size() > static_cast<std::size_t>(kMaxFetch))
        order.resize(kMaxFetch);
    std::vector<Want> out;
    for (int i : order)
    {
        Want w;
        w.user_id = tiles[static_cast<std::size_t>(i)].user_id;
        w.tier = tier_for_side(l.side);
        out.push_back(w);
    }
    auto pixels = [&] {
        unsigned long sum = 0;
        for (const Want &w : out)
            sum += static_cast<unsigned long>(kTiers[w.tier].w) * kTiers[w.tier].h;
        return sum;
    };
    // Over budget: the lowest priority steps down first, round after round.
    while (pixels() > kPixelBudget)
    {
        bool stepped = false;
        for (auto it = out.rbegin(); it != out.rend() && pixels() > kPixelBudget; ++it)
            if (it->tier > 0)
            {
                --it->tier;
                stepped = true;
            }
        if (!stepped)
            break;
    }
    for (Want &w : out)
    {
        w.max_w = kTiers[w.tier].w;
        w.max_h = kTiers[w.tier].h;
    }
    return out;
}

// The plan as one line for the client (Request::Kind::video_tiles content): "id:w:h;id:w:h".
inline std::string encode_plan(const std::vector<Want> &wants)
{
    std::string out;
    for (const Want &w : wants)
    {
        if (!out.empty())
            out += ';';
        out += w.user_id + ':' + std::to_string(w.max_w) + ':' + std::to_string(w.max_h);
    }
    return out;
}

inline std::vector<Want> decode_plan(const std::string &text)
{
    std::vector<Want> out;
    std::size_t at = 0;
    while (at < text.size() && out.size() < static_cast<std::size_t>(kMaxFetch))
    {
        std::size_t end = text.find(';', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string item = text.substr(at, end - at);
        const std::size_t a = item.find(':'), b = item.find(':', a == std::string::npos ? a : a + 1);
        if (a != std::string::npos && b != std::string::npos && a > 0)
        {
            Want w;
            w.user_id = item.substr(0, a);
            w.max_w = static_cast<unsigned>(std::strtoul(item.substr(a + 1, b - a - 1).c_str(), nullptr, 10));
            w.max_h = static_cast<unsigned>(std::strtoul(item.substr(b + 1).c_str(), nullptr, 10));
            bool digits = w.user_id.find_first_not_of("0123456789") == std::string::npos;
            w.max_w = std::min(w.max_w, kTiers[kTierCount - 1].w);
            w.max_h = std::min(w.max_h, kTiers[kTierCount - 1].h);
            if (digits && w.max_w >= 16 && w.max_h >= 16)
                out.push_back(w);
        }
        at = end + 1;
    }
    return out;
}

} // namespace discord::grid
