// ps5-discord - The call view's participant grid, as Discord's desktop lays it out: the tiles fill
// the whole area, adapt to how many are in the call and always fit without scrolling. Pure (no
// drawing, no I/O): screens/voice.cpp draws it, tests/call_layout.cpp checks the layout and
// tests/ui_batch.cpp the tile states and the video plan.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Layout (n participants, area W x H, gap g between tiles):
//   for every row count r = 1..n: h(r) = (H - (r - 1) g) / r, the fullest row has k = ceil(n / r)
//     tiles, its tiles are w(r) = (W - (k - 1) g) / k wide
//   score(r) = min(w(r) * 9 / 16, h(r)): the height of the largest 16:9 picture in the smallest tile
//   the r with the best score wins (the fewest rows on a tie)
//   people are spread over the rows as evenly as possible, the fuller rows first; every row spans the
//     whole width (a row one short has slightly wider tiles), so no row leaves a hole at its sides
//   When the tiles' short side would fall below kMinSide the grid keeps the largest count that still
//   fits and its last tile becomes "+N" (the rest): never a scroll.
// A tile is not always 16:9: video_box is where its picture goes (cover-cropped, the box kept between
// 1:1 and 2.2:1, so a lone very wide tile never cuts a face off).
//
// Video (who gets frames, GET /api/video_frame max_w/max_h):
//   only drawn tiles with a CAMERA on are candidates (a screen share is never played in a tile: it
//   has its own voice connection and is opened with Watch); at most kMaxFetch (src/video_live.h
//   VLIVE_BUDGET) fetch at once, with more on the page those call_pages.hpp gives a turn, in priority: the focused tile, people speaking,
//   then grid order. Each gets the smallest tier that covers its picture, and the plan stays inside
//   kPixelBudget (two 640x360 streams): over it, the lowest-priority tiles step down a tier.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#include "../../../src/video_live.h"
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
inline constexpr int kMaxFetch = VLIVE_BUDGET; // tiles fetching frames at once (VTHUMB_MAX)

struct Layout
{
    int count = 0;    // participants
    int shown = 0;    // tiles drawn for people (the "+N" tile not included)
    int overflow = 0; // people behind the "+N" tile (0: none)
    int cols = 0, rows = 0; // cols: in the fullest row
    float side = 0.0f;      // the smallest tile's short side
    std::vector<Box> cells; // shown cells, then the "+N" cell when overflow > 0
    std::vector<int> first; // each row's first cell, then the cell count

    int row_of(int i) const
    {
        int r = 0;
        while (r + 1 < rows && i >= first[static_cast<std::size_t>(r) + 1])
            ++r;
        return r;
    }
};

struct Shape
{
    int rows = 0, cols = 0;
    float w = 0, h = 0; // the smallest tile
    float side() const { return std::min(w, h); }
    float score() const { return std::min(w * 9.0f / 16.0f, h); }
};

inline Shape shape_for(int n, const Box &area, float gap = kGap)
{
    Shape best;
    for (int r = 1; r <= n; ++r)
    {
        Shape s;
        s.rows = r;
        s.cols = (n + r - 1) / r;
        s.w = (area.w - static_cast<float>(s.cols - 1) * gap) / static_cast<float>(s.cols);
        s.h = (area.h - static_cast<float>(r - 1) * gap) / static_cast<float>(r);
        if (s.w > 0 && s.h > 0 && s.score() > best.score() + 0.01f)
            best = s;
    }
    return best;
}

inline Layout layout(int n, const Box &area, float gap = kGap, float min_side = kMinSide)
{
    Layout out;
    out.count = std::max(0, n);
    if (out.count == 0)
        return out;
    int cells = out.count;
    Shape s = shape_for(cells, area, gap);
    // Too many to read: the largest count that still fits at min_side, its last cell "+N".
    while (cells > 1 && s.side() < min_side)
        s = shape_for(--cells, area, gap);
    if (s.rows == 0) // no room at all
        return out;
    out.shown = cells < out.count ? cells - 1 : cells;
    out.overflow = out.count - out.shown;
    out.rows = s.rows;
    out.cols = s.cols;
    out.side = s.side();
    int at = 0;
    for (int r = 0; r < s.rows; ++r)
    {
        const int k = cells / s.rows + (r < cells % s.rows ? 1 : 0);
        const float w = (area.w - static_cast<float>(k - 1) * gap) / static_cast<float>(k);
        out.first.push_back(at);
        for (int c = 0; c < k; ++c)
            out.cells.push_back({area.x + static_cast<float>(c) * (w + gap), area.y + static_cast<float>(r) * (s.h + gap), w, s.h});
        at += k;
    }
    out.first.push_back(at);
    return out;
}

// Controller navigation over the cells: reading order for Left/Right, the nearest tile of the next
// row for Up/Down. Returns the next index, or -1 when the move leaves the grid (Down off the last
// row: the controls).
inline int move(const Layout &l, int at, int dx, int dy)
{
    const int cells = static_cast<int>(l.cells.size());
    if (cells == 0)
        return -1;
    if (at < 0 || at >= cells)
        return at;
    if (dx != 0)
    {
        const int next = at + dx;
        return next >= 0 && next < cells ? next : at;
    }
    if (dy == 0)
        return at;
    const int row = l.row_of(at) + (dy > 0 ? 1 : -1);
    if (row < 0)
        return at;
    if (row >= l.rows)
        return -1;
    const float cx = l.cells[static_cast<std::size_t>(at)].cx();
    int best = l.first[static_cast<std::size_t>(row)];
    for (int i = best; i < l.first[static_cast<std::size_t>(row) + 1]; ++i)
        if (std::fabs(l.cells[static_cast<std::size_t>(i)].cx() - cx) + 0.01f <
            std::fabs(l.cells[static_cast<std::size_t>(best)].cx() - cx))
            best = i;
    return best;
}

// Where a tile's camera picture goes: the whole tile, centred and narrowed only when the tile is so
// wide (or so tall) that covering it would crop most of a 16:9 picture.
inline Box video_box(const Box &c)
{
    const float w = std::min(c.w, c.h * 2.2f), h = std::min(c.h, w);
    return {c.x + (c.w - w) * 0.5f, c.y + (c.h - h) * 0.5f, w, h};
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
    VideoKind kind = VideoKind::none; // a camera, a screen share, or both (video_badge.hpp)
    bool video_on = false;     // a camera is on: its video plays in the tile (the frame may not have arrived)
    bool has_frame = false;    // a decoded frame to draw (Snapshot::thumbs or the watched view)
    bool still = false;        // ... and it is its last one: other cameras are playing now
    VideoBadge badge = VideoBadge::none;
    // What the tile draws: the camera over it, a screen share's card with Watch, or the avatar.
    bool shows_video() const { return has_frame && video_on && !ringing; }
    bool shows_share() const { return kind == VideoKind::share && !ringing; }
    // L1 opens their camera full screen, a frame here or not. A share alone is opened with Watch.
    bool opens_camera() const { return video_on && !ringing; }
    // The marks at the top left, in order: the share (SCREEN / LIVE), then CAM.
    VideoBadge share_badge() const
    {
        return badge == VideoBadge::screen || badge == VideoBadge::live ? badge : VideoBadge::none;
    }
    bool cam_badge() const { return video_on || badge == VideoBadge::cam; }
};

struct Seat
{
    std::string user_id;
    bool muted = false, deafened = false, speaking = false, ringing = false;
    bool video = false;  // the voice state's self_video
    bool stream = false; // self_stream: Go Live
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
    const bool own = s.voice.active();
    t.kind = video_kind(own && s.voice.cameras.count(seat.user_id), own && s.voice.screens.count(seat.user_id),
                        seat.stream, seat.video);
    t.video_on = has_camera(t.kind);
    const auto th = s.thumbs.find(seat.user_id);
    t.has_frame = th != s.thumbs.end() && th->second.texture != 0;
    t.still = t.has_frame && !th->second.live;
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

// The smallest tier whose height is at least side px, T3 at most.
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
// focused: the grid index with the controller's focus (-1 none). live: only these users (nullptr: any).
inline std::vector<Want> plan(const Layout &l, const std::vector<Tile> &tiles, int focused,
                              const std::vector<std::string> *live = nullptr)
{
    std::vector<int> order;
    const int shown = std::min<int>(l.shown, static_cast<int>(tiles.size()));
    auto candidate = [&](int i) {
        if (i < 0 || i >= shown || !tiles[static_cast<std::size_t>(i)].video_on || tiles[static_cast<std::size_t>(i)].ringing)
            return false;
        return !live || std::find(live->begin(), live->end(), tiles[static_cast<std::size_t>(i)].user_id) != live->end();
    };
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
        const Box pic = video_box(l.cells[static_cast<std::size_t>(i)]);
        w.tier = tier_for_side(std::max(pic.h, pic.w * 9.0f / 16.0f)); // a 16:9 source covering pic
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
