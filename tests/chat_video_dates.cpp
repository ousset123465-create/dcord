// SPDX-License-Identifier: AGPL-3.0-or-later
// Chat date rows (app/src/discord/chat_dates.hpp), the posted-video player's states
// (video_attachment.hpp) and which feed Watch stream opens (video_viewer.hpp watch_feed).
// g++ -std=c++20 -Iapp/src tests/chat_video_dates.cpp
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include "discord/chat_dates.hpp"
#include "discord/video_attachment.hpp"
#include "discord/video_viewer.hpp"

using namespace discord;

static void dates_test()
{
    using namespace discord::dates;
    // Every day of 1900..2100 against the C library.
    for (std::int64_t day = -25567; day < 47847; ++day)
    {
        const std::time_t t = static_cast<std::time_t>(day * 86400);
        std::tm tm{};
        gmtime_r(&t, &tm);
        char want[80], d[8];
        std::strftime(want, sizeof want, "%A, ", &tm);
        std::snprintf(d, sizeof d, "%d", tm.tm_mday);
        std::string w = std::string(want) + d;
        std::strftime(want, sizeof want, " %B %Y", &tm);
        assert(full_date(day) == w + want);
    }
    const std::int64_t mon = 1763942400000; // Monday 24 November 2025 00:00 UTC
    assert(full_date(day_of(mon, 0)) == "Monday, 24 November 2025");
    assert(day_of(mon - 1, 0) == day_of(mon, 0) - 1 && day_of(mon - 1, 60) == day_of(mon, 0)); // the console's zone decides
    assert(day_of(-1, 0) == -1 && day_of(0, -60) == -1);
    const std::int64_t today = day_of(mon, 0);
    assert(separator(today, today) == "Today, Monday, 24 November 2025");
    assert(separator(today - 1, today) == "Yesterday, Sunday, 23 November 2025");
    assert(separator(today - 2, today) == "Saturday, 22 November 2025" && separator(today, 0) == "Monday, 24 November 2025");
    assert(hhmm(mon + 5 * 60000, 0) == "00:05" && hhmm(mon, -1) == "23:59" && hhmm(mon + 17 * 3600000, 90) == "18:30");
    // Rows: one above the oldest loaded message and one per change of day, none inside a day.
    const std::vector<std::int64_t> ms = {mon - 90000000, mon - 1000, mon + 1000, mon + 2000, mon + 86400000};
    std::string rows;
    for (std::size_t i = 0; i < ms.size(); ++i)
        rows += starts_day(i == 0, i ? ms[i - 1] : 0, ms[i], 0) ? 'D' : '-';
    assert(rows == "DDD-D");
    // Made once per day, again only when today changes.
    Labels l;
    for (int frame = 0; frame < 600; ++frame)
        for (int d = 0; d < 3; ++d)
            l.of(today - d, today);
    assert(l.made() == 3);
    assert(l.of(today, today + 1) == "Yesterday, Monday, 24 November 2025" && l.made() == 4);
    std::puts("chat dates: 201 years against strftime, zone, Today / Yesterday, rows DDD-D, labels made once per boundary passed");
}

static Attachment file(const char *name, const char *size)
{
    Attachment a;
    a.name = name;
    a.size_text = size;
    a.url = "https://media.discordapp.net/attachments/1/2/x?ex=1";
    return a;
}

static void player_test()
{
    using video::Player;
    assert(video::is_video(file("a.MP4", "1.0 MB")) && video::is_video(file("a.b.mov", "")) && !video::is_video(file("mp4", "")));
    Attachment pic = file("a.mp4", "1 KB");
    pic.image = true;
    assert(!video::is_video(pic) && !video::is_video(file("notes.txt", "1 KB")));
    assert(video::refusal(file("a.mp4", "9.9 MB")).empty() && video::refusal(file("a.mov", "900 KB")).empty());
    assert(!video::refusal(file("a.mp4", "16.2 MB")).empty() && !video::refusal(file("a.webm", "1.0 MB")).empty());
    assert(video::poster_url(file("a.mp4", "")).find("?ex=1&format=jpeg&width=480") != std::string::npos);
    Attachment cdn = file("a.mp4", "");
    cdn.url = "https://cdn.discordapp.com/attachments/1/2/a.mp4";
    assert(video::poster_url(cdn).empty()); // would fetch the whole video

    Player p;
    const Attachment a = file("a.mp4", "2.0 MB");
    assert(p.state() == Player::State::idle && !*p.feed());
    assert(p.open(a) && p.state() == Player::State::loading && !*p.feed()); // downloading: no frames asked
    p.update(1.0f, "");
    p.update(1.0f, "https://another"); // someone else's voice message
    assert(p.state() == Player::State::loading && p.active());
    p.update(0.016f, a.url); // ready: the sound starts, the pictures with it
    assert(p.state() == Player::State::playing && std::string(p.feed()) == "001");
    p.update(5.0f, a.url);
    assert(p.state() == Player::State::playing);
    p.update(0.016f, "");
    assert(p.state() == Player::State::ended && !*p.feed() && !p.active());
    p.update(0.016f, "");
    assert(p.state() == Player::State::ended);
    assert(p.open(a) && p.state() == Player::State::loading); // again
    p.close();
    assert(p.state() == Player::State::idle);
    p.update(0.016f, a.url); // a late answer after closing is not a playback
    assert(p.state() == Player::State::idle);
    assert(p.open(a));
    for (int i = 0; i < 36; ++i)
        p.update(1.0f, "");
    assert(p.state() == Player::State::failed && !p.error().empty());
    assert(!p.open(file("a.webm", "1.0 MB")) && p.state() == Player::State::failed && !p.active());
    std::puts("chat video: which attachments play, idle -> loading -> playing -> ended, replay, close, timeout, refusals passed");
}

int main()
{
    dates_test();
    player_test();
    // A Go Live is watched as "0<user>" (src/stream_watch.h), a camera as the user.
    assert(watch_feed("333", true) == "0333" && watch_feed("333", false) == "333" && watch_feed("", true).empty());
    std::puts("watch feed: Go Live and camera ids passed");
    return 0;
}
