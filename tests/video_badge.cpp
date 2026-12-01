// SPDX-License-Identifier: AGPL-3.0-or-later
// app/src/discord/video_badge.hpp: the CAM / LIVE / SCREEN indicator and its Watch action.
#include "../app/src/discord/video_badge.hpp"

#include <cstdio>
#include <cstring>

using discord::BadgeAction;
using discord::VideoBadge;
using discord::VideoBadges;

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

int main()
{
    VideoBadges b;
    VideoBadges::In none, cam, live, screen;
    cam.camera = true;
    live.camera = true;
    live.live = true;
    screen.camera = true;
    screen.screen = true;
    // Nothing on: no badge, nothing offered.
    CHECK(b.update("a", none, 0) == VideoBadge::none);
    CHECK(b.action("a", "", 1) == BadgeAction::none);
    // Camera on: CAM at once.
    CHECK(b.update("a", cam, 100) == VideoBadge::cam && std::strcmp(discord::video_badge_text(VideoBadge::cam), "CAM") == 0);
    // Go Live starts: LIVE replaces CAM at once (stronger wins immediately).
    CHECK(b.update("a", live, 200) == VideoBadge::live);
    // A screen share: SCREEN over LIVE.
    CHECK(b.update("a", screen, 300) == VideoBadge::screen);
    CHECK(std::strcmp(discord::video_badge_text(b.shown("a")), "SCREEN") == 0);
    // The screen flag blinks off for one update: SCREEN holds (no flicker) ...
    CHECK(b.update("a", live, 400) == VideoBadge::screen);
    CHECK(b.update("a", live, 300 + VideoBadges::kHoldMs - 1) == VideoBadge::screen);
    // ... and steps down to what is true once it stayed off kHoldMs.
    CHECK(b.update("a", live, 300 + VideoBadges::kHoldMs) == VideoBadge::live);
    // Everything off: held, then none.
    const std::int64_t off_at = 300 + VideoBadges::kHoldMs;
    CHECK(b.update("a", none, off_at + 10) == VideoBadge::live);
    CHECK(b.update("a", none, off_at + VideoBadges::kHoldMs) == VideoBadge::none);
    CHECK(b.changes("a") == 5); // cam, live, screen, live, none
    // Actions: Watch while the mode allows, Stop when it is the watched one, Off says why.
    CHECK(b.update("s", screen, 0) == VideoBadge::screen);
    CHECK(b.action("s", "", 1) == BadgeAction::watch);
    CHECK(b.action("s", "", 2) == BadgeAction::watch);
    CHECK(b.action("s", "s", 2) == BadgeAction::stop);
    CHECK(b.action("s", "other", 2) == BadgeAction::watch);
    CHECK(b.action("s", "", 0) == BadgeAction::video_off);
    CHECK(b.action("nobody", "", 2) == BadgeAction::none);
    // Users are independent; forget drops one.
    CHECK(b.update("c", cam, 0) == VideoBadge::cam && b.shown("s") == VideoBadge::screen);
    b.forget("s");
    CHECK(b.shown("s") == VideoBadge::none && b.shown("c") == VideoBadge::cam);
    std::printf("ok badge: CAM<LIVE<SCREEN, stronger at once, %lld ms hold on drop, Watch/Stop/Off actions\n",
                static_cast<long long>(VideoBadges::kHoldMs));
    std::printf("video_badge: %d checks passed\n", checks);
    return 0;
}
