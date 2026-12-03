// SPDX-License-Identifier: AGPL-3.0-or-later
// A call with 20 and 40 people: the pages (app/src/discord/call_pages.hpp) show everyone once, every camera
// gets its turn, nobody is dropped, and no more than VLIVE_BUDGET cameras are ever asked for; the list the
// core gets (src/video_live.h); and the real call screen (screens/voice.cpp) driven with the controller.
#include "../app/src/screens/voice.cpp"

#include <cstdio>
#include <set>

namespace discord
{
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    if (snapshot.me.id == id)
        return &snapshot.me;
    for (const User &user : snapshot.friends)
        if (user.id == id)
            return &user;
    return nullptr;
}
} // namespace discord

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

namespace pg = discord::pages;
namespace g = discord::grid;

static int wire_tests()
{
    vlive_set s{};
    CHECK(vlive_allows(&s, "5") && vlive_allows(&s, "")); // no list: anyone, as before
    std::string many;
    for (int i = 0; i < 40; ++i)
        many += (i ? "," : "") + std::to_string(100 + i);
    CHECK(vlive_parse(&s, many.c_str()) == 1 && s.n == VLIVE_BUDGET);
    CHECK(vlive_allows(&s, "100") && !vlive_allows(&s, std::to_string(100 + VLIVE_BUDGET).c_str()) && !vlive_allows(&s, ""));
    CHECK(vlive_parse(&s, many.c_str()) == 0);                    // the same again changes nothing
    CHECK(vlive_parse(&s, "7,7,x1,,12345678901234567890123456,8,") == 1 && s.n == std::min(2, VLIVE_BUDGET) && vlive_has(&s, "7") &&
          vlive_has(&s, "8") == (VLIVE_BUDGET > 1));
    CHECK(vlive_parse(&s, "8,7") == (VLIVE_BUDGET == 1));                           // nor does the order
    CHECK(vlive_parse(&s, "") == 1 && s.known && s.n == 0 && !vlive_allows(&s, "7"));
    CHECK(vlive_parse(&s, nullptr) == 1 && vlive_allows(&s, "7"));
    std::printf("ok the list: at most %d, distinct, digits only; none known = the old rule\n", VLIVE_BUDGET);
    return 0;
}

static int page_tests()
{
    for (int n : {0, 1, 4, 11, 12, 13, 20, 24, 25, 40, 99})
        for (int every : {1, 2, 3}) // every n-th person has a camera
        {
            std::vector<g::Tile> tiles(static_cast<std::size_t>(n));
            int cams = 0;
            for (int i = 0; i < n; ++i)
            {
                tiles[static_cast<std::size_t>(i)].user_id = std::to_string(100 + i);
                cams += tiles[static_cast<std::size_t>(i)].video_on = i % every == 0;
            }
            const std::vector<int> order = pg::order(tiles);
            CHECK(std::set<int>(order.begin(), order.end()).size() == static_cast<std::size_t>(n) && order.size() == static_cast<std::size_t>(n));
            for (int i = 0; i + 1 < n; ++i)
                if (n <= pg::kPageTiles)
                    CHECK(order[static_cast<std::size_t>(i)] == i); // a small call is as it was
                else
                    CHECK(tiles[static_cast<std::size_t>(order[static_cast<std::size_t>(i)])].video_on == (i < cams));
            int seen = 0;
            for (int p = 0; p < pg::count(n); ++p)
            {
                const int k = pg::size(p, n);
                CHECK(k <= pg::kPageTiles && (k > 0 || n == 0) && pg::first(p) == seen);
                const g::Layout l = g::layout(k, {40, 214, 1840, 614}); // the smallest area the call view has
                CHECK(l.overflow == 0 && l.shown == k);                  // never "+N"
                seen += k;
            }
            CHECK(seen == n && pg::clamp(99, n) == pg::count(n) - 1 && pg::clamp(-1, n) == 0);
        }
    CHECK(pg::count(12) == 1 && pg::count(13) == 2 && pg::count(20) == 2 && pg::count(40) == 4);
    std::printf("ok pages: 0 to 99 people, everyone on exactly one page, cameras first, no +N; 20 people = %d pages, 40 = %d\n",
                pg::count(20), pg::count(40));
    return 0;
}

// Every camera of a full page has a turn within (cameras on it) turns, whoever talks and whatever has the focus.
static int turn_tests()
{
    for (int cams : {1, VLIVE_BUDGET, VLIVE_BUDGET + 1, 9, pg::kPageTiles})
        for (int talkers : {0, 1, 5})
            for (int focused : {-1, 2})
            {
                std::vector<g::Tile> page(static_cast<std::size_t>(pg::kPageTiles));
                for (int i = 0; i < pg::kPageTiles; ++i)
                {
                    g::Tile &t = page[static_cast<std::size_t>(i)];
                    t.user_id = std::to_string(100 + i);
                    t.video_on = i < cams;
                    t.speaking = i < talkers;
                }
                pg::Turns turns;
                std::set<std::string> played;
                std::int64_t all_at = -1;
                for (std::int64_t now = 0; now <= cams * pg::kTurnMs; now += 16)
                {
                    for (int i = 0; i < talkers; ++i) // speaking goes on and off, as it does
                        page[static_cast<std::size_t>(i)].speaking = (now / 700 + i) % 3 != 0;
                    const std::vector<std::string> &live = turns.update(page, focused, now);
                    CHECK(live.size() == static_cast<std::size_t>(std::min(cams, VLIVE_BUDGET)));
                    CHECK(std::set<std::string>(live.begin(), live.end()).size() == live.size());
                    for (const std::string &u : live)
                        CHECK(std::stoi(u) - 100 < cams);
                    played.insert(live.begin(), live.end());
                    if (all_at < 0 && played.size() == static_cast<std::size_t>(cams))
                        all_at = now;
                }
                CHECK(all_at >= 0);
                if (cams == pg::kPageTiles)
                    std::printf("  %d cameras on a page, up to %d talking, focus %d: every one played within %lld s\n", cams,
                                talkers, focused, static_cast<long long>(all_at / 1000));
            }
    // The focused one is on within kSwapMs, and stays through the turns.
    std::vector<g::Tile> page(10);
    for (int i = 0; i < 10; ++i)
        page[static_cast<std::size_t>(i)].user_id = std::to_string(100 + i), page[static_cast<std::size_t>(i)].video_on = true;
    pg::Turns turns;
    turns.update(page, -1, 0);
    for (std::int64_t now = 16; now < 5 * pg::kTurnMs; now += 16)
    {
        const std::vector<std::string> &live = turns.update(page, 9, now);
        CHECK(now <= pg::kSwapMs + 16 || VLIVE_BUDGET < 2 || std::find(live.begin(), live.end(), "109") != live.end());
    }
    // The viewer's camera counts in the budget; a Go Live ("0<id>") does not; who has a place keeps it.
    std::vector<std::string> cams;
    for (int i = 0; i < 25; ++i)
        cams.push_back(std::to_string(100 + i));
    std::vector<std::string> l = pg::live_list("124", cams, cams, {"110"}, true);
    CHECK(l.size() == VLIVE_BUDGET && l[0] == "124" && (VLIVE_BUDGET < 2 || l[1] == "110"));
    l = pg::live_list("0124", cams, cams, {}, false);
    CHECK(l.size() == VLIVE_BUDGET && l[0] == "100");
    CHECK(pg::live_list("", {"999"}, cams, {}, false).empty()); // not a camera
    std::printf("ok turns: never more than %d, no camera waits for ever, the focused one within %lld ms\n", VLIVE_BUDGET,
                static_cast<long long>(pg::kSwapMs));
    return 0;
}

// The call screen itself: n people, cams of them with a camera.
static int screen_tests(int n, int cams)
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::VoiceRoom room(ink);
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;
    discord::Snapshot s;
    s.me.id = "1";
    s.voice.state = discord::VoiceState::connected;
    s.voice.channel_id = "32";
    s.prefs.video_mode = 2;
    s.prefs.video_decode = 2;
    for (int i = 0; i < n; ++i)
    {
        discord::VoiceSeat seat;
        seat.user_id = i ? std::to_string(100 + i) : "1";
        s.seats["32"].push_back(seat);
        if (i > n - 1 - cams) // the cameras are the last to have joined: the ones "+N" used to hide
            s.voice.cameras.insert(seat.user_id);
    }
    std::set<std::string> planned, shown;
    std::size_t most = 0;
    const auto step = [&](hui::Action action, hui::Direction nav, float dt) {
        hui::InputFrame in;
        if (action != hui::Action::count)
            in.pressed = hui::action_bit(action);
        in.nav = nav;
        const bool stays = room.update(s, in, dt, feedback, requests);
        for (const discord::Request &r : requests)
            if (r.kind == discord::Request::Kind::video_tiles)
            {
                std::set<std::string> now;
                for (const g::Want &w : g::decode_plan(r.content))
                    now.insert(w.user_id), planned.insert(w.user_id);
                most = std::max({most, now.size(), static_cast<std::size_t>(std::count(r.content.begin(), r.content.end(), ';') + !r.content.empty())});
            }
        requests.clear();
        shown.insert(room.page_people().begin(), room.page_people().end());
        return stays;
    };
    constexpr hui::Action kNone = hui::Action::count;
    room.open("32");
    step(kNone, hui::Direction::none, 0.016f);
    const int pages = pg::count(n);
    for (int p = 0; p < pages; ++p)
    {
        CHECK(room.page() == p);
        for (float t = 0; t < 8.0f * pg::kPageTiles + 1.0f; t += 0.1f) // long enough for every turn
            step(kNone, hui::Direction::none, 0.1f);
        step(hui::Action::jump_next, hui::Direction::none, 0.016f);
    }
    CHECK(room.page() == 0);                                      // R2 went all the way round
    CHECK(shown.size() == static_cast<std::size_t>(n));           // everyone was on a page
    CHECK(planned == s.voice.cameras);                            // every camera was asked for
    CHECK(most <= VLIVE_BUDGET);                                  // never more than the budget at once
    step(hui::Action::jump_prev, hui::Direction::none, 0.016f);
    CHECK(room.page() == pages - 1);
    step(hui::Action::jump_next, hui::Direction::none, 0.016f);
    // Any camera on any page opens full screen with L1 and closes back on its tile.
    step(kNone, hui::Direction::up, 0.016f);
    CHECK(room.focused_person() == 0);
    int opened = 0;
    for (int p = 0; p < pages; ++p)
    {
        for (int i = 0; i < static_cast<int>(room.page_people().size()); ++i)
        {
            if (room.focused_person() != i)
                break;
            const std::string user = room.page_people()[static_cast<std::size_t>(i)];
            if (s.voice.cameras.count(user))
            {
                step(hui::Action::page_prev, hui::Direction::none, 0.016f);
                CHECK(room.watching() == user && room.watch_full());
                step(hui::Action::page_prev, hui::Direction::none, 0.016f);
                CHECK(room.watching().empty() && room.page() == p && room.focused_person() == i);
                ++opened;
            }
            step(kNone, hui::Direction::right, 0.016f);
        }
        step(hui::Action::jump_next, hui::Direction::none, 0.016f);
        CHECK(pages == 1 || room.focused_person() == 0);
    }
    CHECK(opened == cams);
    // The focus stays on its person when someone turns a camera on and the order moves.
    step(kNone, hui::Direction::right, 0.016f);
    const std::string on = room.page_people()[static_cast<std::size_t>(room.focused_person())];
    if (n > pg::kPageTiles)
    {
        s.voice.cameras.insert("101");
        step(kNone, hui::Direction::none, 0.016f);
        CHECK(room.page_people()[static_cast<std::size_t>(room.focused_person())] == on);
    }
    std::printf("ok call screen, %d people, %d cameras: %d pages, %zu people shown, %zu cameras played, at most %zu at once, "
                "%d opened with L1\n", n, cams, pages, shown.size(), planned.size(), most, opened);
    return 0;
}

int main()
{
    if (wire_tests() || page_tests() || turn_tests() || screen_tests(5, 4) || screen_tests(12, 11) || screen_tests(20, 19) ||
        screen_tests(20, 7) || screen_tests(40, 25) || screen_tests(40, 39))
        return 1;
    std::printf("video_live: %d checks passed (budget %d)\n", checks, VLIVE_BUDGET);
    return 0;
}
