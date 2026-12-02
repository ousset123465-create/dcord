// SPDX-License-Identifier: AGPL-3.0-or-later
// The call grid's layout (app/src/discord/call_grid.hpp) at 1920x1080, 1776x560 and the call view's
// own areas, and what a person's tile shows: camera inline, screen share never inline, both
// (video_badge.hpp video_kind), with the marks on it.
#include "../app/src/discord/call_grid.hpp"

#include <cmath>
#include <cstdio>

static int checks = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                          \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

using namespace discord;
namespace g = discord::grid;

static int area_tests(const char *name, const g::Box &a)
{
    std::printf("%s %.0fx%.0f, gap %.0f\n   n  rows  per row        smallest tile  aspect  short side  16:9 picture  +N\n", name, a.w, a.h, g::kGap);
    for (int n : {1, 2, 3, 4, 5, 6, 7, 9, 10, 12, 16, 20, 25, 40, 99})
    {
        const g::Layout l = g::layout(n, a);
        const int cells = static_cast<int>(l.cells.size());
        CHECK(cells == l.shown + (l.overflow ? 1 : 0) && l.shown + l.overflow == n && l.shown > 0);
        CHECK(l.side >= g::kMinSide);                                    // readable, or "+N" took the rest
        CHECK(l.overflow == 0 || g::shape_for(cells + 1, a).side() < g::kMinSide); // "+N" only when needed
        for (int i = 0; i < cells; ++i)
        {
            const g::Box &c = l.cells[static_cast<std::size_t>(i)];
            CHECK(c.x >= a.x - 0.01f && c.y >= a.y - 0.01f && c.x + c.w <= a.x + a.w + 0.01f && c.y + c.h <= a.y + a.h + 0.01f);
            CHECK(std::min(c.w, c.h) >= l.side - 0.01f);
            for (int j = i + 1; j < cells; ++j) // every pair: apart by the gap on one axis
            {
                const g::Box &d = l.cells[static_cast<std::size_t>(j)];
                CHECK(d.x >= c.x + c.w + g::kGap - 0.01f || c.x >= d.x + d.w + g::kGap - 0.01f ||
                      d.y >= c.y + c.h + g::kGap - 0.01f || c.y >= d.y + d.h + g::kGap - 0.01f);
            }
        }
        std::string rows;
        for (int r = 0; r < l.rows; ++r)
        {
            const int from = l.first[static_cast<std::size_t>(r)], to = l.first[static_cast<std::size_t>(r) + 1];
            float used = 0;
            for (int i = from; i < to; ++i)
                used += l.cells[static_cast<std::size_t>(i)].w;
            const float dead = a.w - used - static_cast<float>(to - from - 1) * g::kGap;
            CHECK(std::fabs(dead) <= g::kGap); // the row fills the width
            const g::Box &left = l.cells[static_cast<std::size_t>(from)], &last = l.cells[static_cast<std::size_t>(to) - 1];
            CHECK(std::fabs((left.x - a.x) - (a.x + a.w - last.x - last.w)) < 0.05f); // centred
            rows += (r ? "+" : "") + std::to_string(to - from);
        }
        CHECK(std::fabs(l.cells.back().y + l.cells.back().h - a.y - a.h) < 0.05f); // and the height
        const g::Shape s = g::shape_for(cells, a);
        std::printf("  %2d  %d     %-13s  %4.0f x %-4.0f    %.2f    %4.0f        %4.0fx%-4.0f     %d\n", n, l.rows, rows.c_str(), s.w,
                    s.h, s.w / s.h, l.side, s.score() * 16 / 9, s.score(), l.overflow);
        // The video box: inside its tile, never narrower than square nor wider than 2.2:1.
        for (const g::Box &c : l.cells)
        {
            const g::Box v = g::video_box(c);
            CHECK(v.x >= c.x - 0.01f && v.y >= c.y - 0.01f && v.x + v.w <= c.x + c.w + 0.01f && v.y + v.h <= c.y + c.h + 0.01f);
            CHECK(v.w / v.h <= 2.21f && v.w / v.h >= 0.99f);
        }
        // Up and Down always end: Down from the first tile reaches the controls in l.rows moves.
        int at = 0, moves = 0;
        while (at >= 0 && moves <= l.rows)
            at = g::move(l, at, 0, 1), ++moves;
        CHECK(at == -1 && moves == l.rows);
    }
    return 0;
}

static int nav_tests()
{
    const g::Box a{0, 0, 1776, 560};
    CHECK(g::layout(0, a).cells.empty() && g::move(g::layout(0, a), 0, 1, 0) == -1);
    const g::Layout l = g::layout(5, a); // 3 over 2
    CHECK(l.rows == 2 && l.cols == 3 && l.first[1] == 3);
    CHECK(g::move(l, 0, 1, 0) == 1 && g::move(l, 2, 1, 0) == 3 && g::move(l, 4, 1, 0) == 4 && g::move(l, 0, -1, 0) == 0);
    CHECK(g::move(l, 0, 0, 1) == 3 && g::move(l, 2, 0, 1) == 4 && g::move(l, 4, 0, 1) == -1);
    CHECK(g::move(l, 4, 0, -1) == 2 && g::move(l, 3, 0, -1) == 0 && g::move(l, 1, 0, -1) == 1);
    std::printf("ok navigation: reading order across, the nearest tile up and down, Down off the last row leaves\n");
    return 0;
}

static int kind_tests()
{
    // video[].camera, video[].screen, self_stream, self_video -> what the tile is, and its marks.
    struct
    {
        const char *what;
        bool video, screen, live, self_video;
        VideoKind kind;
        const char *marks;
        bool inline_video, share_tile;
    } cases[] = {
        {"nothing on", false, false, false, false, VideoKind::none, "", false, false},
        {"camera (op 12)", true, false, false, false, VideoKind::camera, "CAM", true, false},
        {"camera (op 12 + self_video)", true, false, false, true, VideoKind::camera, "CAM", true, false},
        {"op 12 type screen only", true, true, false, false, VideoKind::share, "SCREEN", false, true},
        {"Go Live only", false, false, true, false, VideoKind::share, "LIVE", false, true},
        {"camera + Go Live", true, false, true, true, VideoKind::both, "LIVE CAM", true, false},
        {"camera + op 12 screen", true, true, false, true, VideoKind::both, "SCREEN CAM", true, false},
        {"op 12 screen + Go Live, no camera", true, true, true, false, VideoKind::share, "SCREEN", false, true},
    };
    std::printf("what is on                          tile           marks        plays inline\n");
    for (const auto &c : cases)
    {
        CHECK(video_kind(c.video, c.screen, c.live, c.self_video) == c.kind);
        Snapshot s;
        s.voice.state = VoiceState::connected;
        s.voice.channel_id = "32";
        if (c.video)
            s.voice.cameras = {"2"};
        if (c.screen)
            s.voice.screens = {"2"};
        s.thumbs["2"] = {7, 160, 90, 1}; // a frame is there either way: a share must still not use it
        VideoBadges badges;
        VideoBadges::In in;
        in.camera = c.video, in.screen = c.screen, in.live = c.live;
        badges.update("2", in, 0);
        const g::Tile t = g::tile_for(s, {"2", false, false, false, false, c.self_video, c.live}, badges);
        std::string marks = video_badge_text(t.share_badge());
        if (t.cam_badge())
            marks += (marks.empty() ? "" : " ") + std::string(video_badge_text(VideoBadge::cam));
        CHECK(t.kind == c.kind && marks == c.marks && t.shows_video() == c.inline_video && t.shows_share() == c.share_tile);
        CHECK(t.opens_camera() == c.inline_video); // L1: every inline camera, never a share alone
        g::Tile bare = t;
        bare.has_frame = false;
        CHECK(bare.opens_camera() == c.inline_video && !bare.shows_video()); // no frame yet: L1 all the same
        bare.ringing = true;
        CHECK(!bare.opens_camera());
        const std::vector<g::Want> plan = g::plan(g::layout(1, {0, 0, 1776, 560}), {t}, -1);
        CHECK(plan.size() == (c.inline_video ? 1u : 0u)); // no frame is ever fetched for a share's tile
        std::printf("%-34s  %-13s  %-11s  %s\n", c.what,
                    c.share_tile ? "screen share" : c.inline_video ? "camera" : "avatar", marks.empty() ? "-" : marks.c_str(),
                    c.inline_video ? "yes" : "no");
    }
    std::printf("ok camera / screen share: marks, inline video and the fetch plan agree\n");
    return 0;
}

int main()
{
    if (area_tests("full screen", {0, 0, 1920, 1080}) || area_tests("measured content area", {72, 214, 1776, 560}) ||
        area_tests("call view now", {40, 172, 1840, 656}) || area_tests("call view with the Go Live line", {40, 214, 1840, 614}) ||
        nav_tests() || kind_tests())
        return 1;
    std::printf("call_layout: %d checks passed\n", checks);
    return 0;
}
