// SPDX-License-Identifier: AGPL-3.0-or-later
// The watched stream's quality: the selector (app/src/discord/video_viewer.hpp), the automatic
// downgrade (src/video_watch.h), the sizes really sent for 720p / 1080p / portrait sources
// (src/video_frame.h), and the bandwidth and host cost per frame.
#include "../app/src/discord/video_viewer.hpp"
#include "../src/video_frame.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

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

static int selector_tests()
{
    CHECK(next_watch_quality(VWATCH_AUTO) == VWATCH_720 && next_watch_quality(VWATCH_720) == VWATCH_1080 &&
          next_watch_quality(VWATCH_1080) == VWATCH_AUTO);
    CHECK(!std::strcmp(watch_quality_text(0), "Auto") && !std::strcmp(watch_quality_text(720), "720p") &&
          !std::strcmp(watch_quality_text(1080), "1080p"));
    VideoViewer v;
    CHECK(v.quality() == VWATCH_AUTO && v.size_query() == "&max_w=1920&max_h=1088");
    v.set_quality(720);
    CHECK(v.size_query() == "&max_w=1280&max_h=720&q=720");
    v.set_quality(1080);
    CHECK(v.size_query() == "&max_w=1920&max_h=1088&q=1080");
    v.set_quality(123); // nonsense: Auto
    CHECK(v.quality() == VWATCH_AUTO);
    // Beside the faces Auto asks 720p; a pick is always honoured.
    CHECK(watch_ask(VWATCH_AUTO, false) == VWATCH_720 && watch_ask(VWATCH_AUTO, true) == VWATCH_AUTO);
    CHECK(watch_ask(VWATCH_1080, false) == VWATCH_1080 && watch_ask(VWATCH_720, true) == VWATCH_720);
    CHECK(watch_quality_note(VWATCH_1080, 640, 360, 640, 360) == "640×360 · the sender offers no more");
    CHECK(watch_quality_note(VWATCH_AUTO, 1280, 720, 1920, 1080) == "1280×720 from 1920×1080");
    CHECK(watch_quality_note(VWATCH_1080, 1920, 1080, 1920, 1080) == "1920×1080");
    CHECK(watch_quality_note(VWATCH_AUTO, 0, 0, 0, 0).empty());
    std::printf("ok selector: Auto (default) -> 720p -> 1080p -> Auto, the request's size, the note for a low source\n");
    return 0;
}

// The app asking every 67 ms and showing every frame, for ms; drops: stale frames added per second.
struct Run
{
    vwatch w{};
    std::int64_t now = 100000;
    unsigned shown = 0, stale = 0;
    int tier = 3, turnaround = 67;
    void go(int choice, std::int64_t ms, const char *user = "42")
    {
        for (const std::int64_t end = now + ms; now < end; now += turnaround)
        {
            const int was = w.step;
            const std::uint64_t before = w.downs + w.ups;
            vwatch_ask(&w, user, choice, shown, stale, tier, now);
            if (w.downs + w.ups != before)
                std::printf("   t=%6.1fs %4u -> %4u lines: %s\n", static_cast<double>(now - 100000) / 1000.0,
                            vwatch_steps[was].h, vwatch_steps[w.step].h, w.reason);
            ++shown;
            vwatch_sent(&w, user, now);
        }
    }
};

static int downgrade_tests()
{
    std::printf("Auto:\n");
    Run a;
    a.go(VWATCH_AUTO, 2000);
    CHECK(a.w.step == 1); // starts at 720p
    a.go(VWATCH_AUTO, 2000);
    CHECK(a.w.step == 2); // 1080p after 3 s of frames shown without a drop
    a.stale++;            // the app reports one dropped frame
    a.go(VWATCH_AUTO, 1100);
    CHECK(a.w.step == 1 && !std::strcmp(a.w.reason, "app dropped frames"));
    a.go(VWATCH_AUTO, 3500);
    CHECK(a.w.step == 1); // 3 s is not enough after a downgrade
    a.go(VWATCH_AUTO, 3000);
    CHECK(a.w.step == 2); // 5 s is
    a.stale++;
    a.go(VWATCH_AUTO, 1100);
    a.go(VWATCH_AUTO, 7000);
    CHECK(a.w.step == 1); // the second time it waits 10 s: no oscillation
    a.go(VWATCH_AUTO, 5000);
    CHECK(a.w.step == 2);
    a.tier = 2; // the core's ladder lost a tier: overload drops or decode too slow
    a.go(VWATCH_AUTO, 1100);
    CHECK(a.w.step == 1 && !std::strcmp(a.w.reason, "core overloaded"));

    std::printf("1080p picked, the app always too slow:\n");
    Run b;
    b.turnaround = 180; // the next ask comes 180 ms after each frame: under 6 fps
    b.go(VWATCH_1080, 500);
    CHECK(b.w.step == 2); // starts where it was picked
    b.go(VWATCH_1080, 1200);
    CHECK(b.w.step == 1 && !std::strcmp(b.w.reason, "app behind"));
    b.go(VWATCH_1080, 1500);
    CHECK(b.w.step == 0);
    b.go(VWATCH_1080, 5000);
    CHECK(b.w.step == 0); // the floor is what tiles get

    std::printf("720p picked:\n");
    Run c;
    c.go(VWATCH_720, 20000);
    CHECK(c.w.step == 1 && c.w.ups == 0); // never above the pick
    c.stale++;
    c.go(VWATCH_720, 1100);
    CHECK(c.w.step == 0); // but below it when frames drop
    c.go(VWATCH_1080, 100); // another pick starts again
    CHECK(c.w.step == 2);
    c.now += VWATCH_GAP_MS + 1; // closed and reopened: again from the pick
    c.w.step = 0;
    c.go(VWATCH_1080, 100);
    CHECK(c.w.step == 2);
    c.go(VWATCH_AUTO, 100, "43"); // another stream
    CHECK(c.w.step == 1 && !std::strcmp(c.w.user, "43"));
    // Frames nobody shows never earn a step up.
    vwatch w{};
    for (std::int64_t t = 1000; t < 20000; t += 67)
        vwatch_ask(&w, "7", VWATCH_AUTO, 0, 0, -1, t);
    CHECK(w.step == 1 && w.ups == 0);
    std::printf("ok downgrade: app drops, core overload, app behind; 3 / 5 / 10 s before up again; caps and resets\n");
    return 0;
}

static std::vector<std::uint8_t> picture(unsigned w, unsigned h)
{
    std::vector<std::uint8_t> p(static_cast<std::size_t>(w) * h + 2ul * vframe_half(w) * vframe_half(h));
    for (std::size_t i = 0; i < p.size(); ++i)
        p[i] = static_cast<std::uint8_t>(16 + (i * 7 + i / w) % 200);
    return p;
}
static double ms_since(std::chrono::steady_clock::time_point t)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

static int size_tests()
{
    struct
    {
        unsigned sw, sh, orient, step, w, h;
    } cases[] = {
        {1920, 1080, 0, 2, 1920, 1080}, {1920, 1088, 0, 2, 1920, 1088}, {1280, 720, 0, 2, 1280, 720},
        {1920, 1080, 0, 1, 1280, 720},  {1280, 720, 0, 1, 1280, 720},   {640, 360, 0, 2, 640, 360}, // one low layer: as it is
        {1920, 1080, 0, 0, 640, 360},   {1280, 720, 0, 0, 640, 360},    {1080, 1920, 0, 2, 1080, 1920},
        {1080, 1920, 0, 1, 720, 1280},  {1920, 1080, 1, 2, 1080, 1920}, {1920, 1080, 1, 1, 720, 1280},
    };
    std::printf("source     turn  bound      sent        bytes    core build  app convert (this host, -O2)\n");
    for (const auto &c : cases)
    {
        const std::vector<std::uint8_t> pic = picture(c.sw, c.sh);
        const unsigned bw = vwatch_steps[c.step].w, bh = vwatch_steps[c.step].h;
        const std::size_t cap = vframe_reply_bound(c.sw, c.sh, bw, bh);
        CHECK(cap > VFRAME_HEADER && cap <= VFRAME_HEADER + VFRAME_MAX_PAYLOAD);
        std::vector<std::uint8_t> out(cap);
        auto t = std::chrono::steady_clock::now();
        std::size_t n = 0;
        for (int i = 0; i < 5; ++i)
            n = vframe_build_reply(pic.data(), c.sw, c.sh, VFRAME_PIC(1, c.orient), 5, 6, bw, bh, out.data(), cap);
        const double build = ms_since(t) / 5;
        vframe_header h;
        CHECK(n && vframe_header_decode(out.data(), n, VFRAME_MAX_PAYLOAD, &h) == VFRAME_OK);
        CHECK(h.width == c.w && h.height == c.h);
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(h.width) * h.height * 4);
        const std::uint8_t *y = out.data() + VFRAME_HEADER;
        t = std::chrono::steady_clock::now();
        for (int i = 0; i < 5; ++i)
            vframe_nv12_to_rgba(y, h.y_stride, y + static_cast<std::size_t>(h.y_stride) * h.height, h.uv_stride, h.width,
                                h.height, rgba.data());
        std::printf("%4ux%-4u  %3u   %4ux%-4u  %4ux%-4u  %8zu  %6.2f ms   %6.2f ms\n", c.sw, c.sh, c.orient * 90, bw, bh,
                    h.width, h.height, n, build, ms_since(t) / 5);
    }
    // Two thirds: a flat picture stays flat (luma and both chromas), odd sizes stay inside the planes.
    for (unsigned k = 0; k < 3; ++k)
    {
        const unsigned ws[] = {1920, 1917, 1366}, hs[] = {1080, 1079, 768};
        const unsigned sw = ws[k], sh = hs[k];
        std::vector<std::uint8_t> p(static_cast<std::size_t>(sw) * sh, 77);
        for (std::size_t i = 0; i < static_cast<std::size_t>(vframe_half(sw)) * vframe_half(sh); ++i)
            p.push_back(90), p.push_back(160);
        const unsigned dw = sw * 2 / 3, dh = sh * 2 / 3;
        std::vector<std::uint8_t> d(static_cast<std::size_t>(dw) * dh + 2ul * vframe_half(dw) * vframe_half(dh));
        vframe_downscale_nv12_two_thirds(p.data(), sw, sh, 0, d.data());
        bool flat = true;
        for (std::size_t i = 0; i < d.size(); ++i)
            flat &= d[i] == (i < static_cast<std::size_t>(dw) * dh ? 77 : (i - static_cast<std::size_t>(dw) * dh) % 2 ? 160 : 90);
        CHECK(flat);
    }
    // 3x3 -> 2x2 by hand: (4*a + 2*b + 2*d + e + 4) / 9.
    const std::uint8_t s9[9 + 8] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 1, 2, 1, 2, 1, 2, 1, 2};
    std::uint8_t d4[4 + 2];
    vframe_downscale_nv12_two_thirds(s9, 3, 3, 0, d4);
    CHECK(d4[0] == 23 && d4[1] == 37 && d4[2] == 63 && d4[3] == 77 && d4[4] == 1 && d4[5] == 2);
    // Tiles keep the old sizes: no two thirds, 640x360 without a bound.
    CHECK(!vframe_two_thirds(854, 480, 640, 360) && !vframe_two_thirds(720, 1280, 360, 640));
    unsigned mw = 0, mh = 0;
    vframe_clamp_bound(&mw, &mh);
    CHECK(mw == 640 && mh == 360);
    std::printf("ok sizes: 1080p and 720p sent whole, 1080p -> 720p exact, portrait, low source untouched, tiles as before\n");
    return 0;
}

static int bandwidth()
{
    std::printf("NV12 = YUV 4:2:0, 1.5 bytes a pixel       15 fps (the cap)    30 fps (not enabled)\n");
    for (const auto &s : {vwatch_size{640, 360}, vwatch_size{1280, 720}, vwatch_size{1920, 1080}})
        std::printf("  %4ux%-4u  %9u bytes a frame          %6.1f MB/s          %6.1f MB/s\n", s.w, s.h, s.w * s.h * 3 / 2,
                    vwatch_mb_per_s(s.w, s.h, 15), vwatch_mb_per_s(s.w, s.h, 30));
    CHECK(vwatch_mb_per_s(1920, 1080, 15) > 46.6 && vwatch_mb_per_s(1920, 1080, 15) < 46.7);
    CHECK(vwatch_mb_per_s(1920, 1080, 30) > 93.3 && vwatch_mb_per_s(1920, 1080, 30) < 93.4);
    return 0;
}

int main()
{
    if (selector_tests() || downgrade_tests() || size_tests() || bandwidth())
        return 1;
    std::printf("video_watch: %d checks passed\n", checks);
    return 0;
}
