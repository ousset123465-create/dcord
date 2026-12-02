// SPDX-License-Identifier: AGPL-3.0-or-later
// The Hub on a big server and Home's sections (tests/hub_perf.mk):
//   - viewport virtualisation: which rows are laid out and drawn for a scroll offset, and through
//     the real Hub that off-screen rows are not drawn and only near pictures are asked for;
//   - the model: rebuilt on a new snapshot, not per frame; the same rows as the per-seat searches;
//   - pictures: at most a few started a frame;
//   - who the core is asked to resolve: only people in view, only the server shown;
//   - Friend requests: collapsed at first, opens, never pushes the online friends off screen;
//   - the self-profile sheet's state machine.
// Links draw.cpp and the draw list with the real fonts; no GPU.
#include "../app/src/screens/hub.cpp"

#include "discord/self_profile.hpp"
#include "gfx/shaper.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <set>

// The fixtures' text is in the baked faces: the shaper is never reached.
namespace hui::gfx
{
int Shaper::face_for(std::uint32_t) const
{
    return -1;
}
bool Shaper::covers(int, std::uint32_t) const
{
    return false;
}
bool Shaper::joins(std::uint32_t, std::uint32_t)
{
    return false;
}
float Shaper::shape(int, std::string_view, float, float, float, std::vector<GlyphQuad> *)
{
    return 0.0f;
}
} // namespace hui::gfx

namespace
{
namespace hub = screens::hub;
using D = hui::Direction;
using A = hui::Action;

int checks = 0;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                                   \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

std::string slurp(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

discord::User person(int n, discord::Presence p, bool is_friend)
{
    discord::User u;
    u.id = std::to_string(1000000 + n);
    u.name = "P" + std::to_string(n);
    u.username = "p" + std::to_string(n);
    u.avatar_url = "https://cdn.example/avatars/" + u.id + ".png";
    u.presence = p;
    u.is_friend = is_friend;
    return u;
}

// A server ("500") with 10 voice channels of 25 people (250), everyone known but every unknown_th.
discord::Snapshot big_server(int unknown_th)
{
    discord::Snapshot s;
    s.now_ms = 1000;
    s.connection = discord::Connection::ready;
    s.me = person(999999, discord::Presence::online, false);
    discord::Guild g;
    g.id = "500";
    g.name = "Big";
    for (int r = 0; r < 10; ++r)
    {
        discord::Room room;
        room.id = std::to_string(600 + r);
        room.name = "Voice";
        room.position = r;
        g.rooms.push_back(room);
        for (int p = 0; p < 25; ++p)
        {
            const int n = r * 25 + p;
            discord::VoiceSeat seat;
            seat.user_id = std::to_string(1000000 + n);
            seat.muted = n % 2 == 0;
            seat.video = n % 5 == 0;
            s.seats[room.id].push_back(seat);
            if (!unknown_th || n % unknown_th)
                s.friends.push_back(person(n, discord::Presence::offline, false));
        }
    }
    discord::Guild other; // another server with unknown people in voice
    other.id = "501";
    other.name = "Other";
    discord::Room there;
    there.id = "700";
    there.name = "There";
    other.rooms.push_back(there);
    for (int p = 0; p < 40; ++p)
    {
        discord::VoiceSeat seat;
        seat.user_id = std::to_string(2000000 + p);
        s.seats["700"].push_back(seat);
    }
    s.guilds = {g, other};
    return s;
}

struct Stage // a Hub with real fonts, counting the pictures it asks for
{
    hui::ui::Fonts fonts;
    hui::gfx::Font regular, bold, display;
    hui::app::ArtSet art;
    std::set<std::string> asked;
    int asked_now = 0, asked_worst = 0;
    screens::Ink ink{fonts, art};
    hui::ui::Feedback feedback;
    hui::gfx::DrawList list;
    std::unique_ptr<screens::Hub> hub;

    explicit Stage(const std::string &dir)
    {
        CHECK(regular.load(slurp(dir + "/nunito-sans-regular.huifont")));
        CHECK(bold.load(slurp(dir + "/nunito-sans-bold.huifont")));
        CHECK(display.load(slurp(dir + "/nunito-sans-extrabold.huifont")));
        fonts.regular = {&regular, 1};
        fonts.semibold = {&bold, 2};
        fonts.display = {&display, 3};
        fonts.mono = fonts.pixel = fonts.hand = fonts.regular;
        art.remote = [this](const std::string &url) -> hui::app::ArtSet::Remote {
            asked_now += asked.insert(url).second;
            return {7, 128, 128};
        };
        hub = std::make_unique<screens::Hub>(ink);
    }
    void frame(const discord::Snapshot &s, D nav = D::none, std::uint32_t pressed = 0)
    {
        hui::InputFrame in;
        in.nav = nav;
        in.pressed = pressed;
        asked_now = 0;
        hub->update(s, in, 1.0f / 60.0f, feedback);
        list.clear();
        hub->draw(s, list);
        asked_worst = std::max(asked_worst, asked_now);
        feedback.clear();
    }
};

int value_of(const std::string &line, const std::string &key)
{
    const std::size_t at = line.find(" " + key + "=");
    CHECK(at != std::string::npos);
    return std::atoi(line.c_str() + at + key.size() + 2);
}

void viewport_tests()
{
    std::vector<hub::RowSpan> rows;
    for (int i = 0; i < 1000; ++i)
        rows.push_back({100.0f + static_cast<float>(i) * 42.0f, 42.0f, true});
    // At rest: the rows touching [100, 900].
    hub::RowRange v = hub::rows_in_view(rows, 0.0f, 100.0f, 900.0f);
    CHECK(v.first == 0 && v.last == 20); // row 19 starts at 898, row 20 at 940
    v = hub::rows_in_view(rows, 4200.0f, 100.0f, 900.0f);
    CHECK(v.first == 99 && v.last == 120); // row 99 ends exactly at the top edge
    v = hub::rows_in_view(rows, 1000000.0f, 100.0f, 900.0f);
    CHECK(v.size() == 0);
    CHECK(hub::rows_in_view({}, 0.0f, 100.0f, 900.0f).size() == 0);
    // Every offset: exactly the rows the old per-row test kept, at most a screen's worth.
    for (float scroll = 0.0f; scroll < 42000.0f; scroll += 37.0f)
    {
        v = hub::rows_in_view(rows, scroll, 100.0f, 900.0f);
        for (int i = 0; i < 1000; ++i)
        {
            const float y = rows[static_cast<std::size_t>(i)].y - scroll;
            const bool drawn = !(y > 900.0f || y + 42.0f < 100.0f);
            CHECK(drawn == v.has(i));
        }
        CHECK(v.size() <= 21);
        const hub::RowRange near = hub::rows_near_view(rows, scroll, 100.0f, 900.0f);
        CHECK(near.first <= v.first && near.last >= v.last && near.size() <= 3 * 21);
    }
    std::puts("viewport: rows [first, last) per scroll offset match a full scan, off-screen rows skipped, lookahead is "
              "one screen each way passed");
}

void model_tests()
{
    // The O(1) marks and rights agree with the searches they replace, for every seat and rights.
    discord::Snapshot s = big_server(7);
    s.voice.state = discord::VoiceState::connected;
    s.voice.channel_id = "600";
    s.voice.cameras = {"1000000", "1000001", "1000002"};
    s.voice.screens = {"1000001", "1000003", "1000005"};
    for (discord::User &u : s.friends)
        if (u.id.back() == '4')
        {
            u.streaming = true;
            u.voice_channel_id = "600";
        }
    s.seats["600"][1].stream = true;
    discord::VoiceSeat mine;
    mine.user_id = s.me.id;
    s.seats["600"].push_back(mine);
    const hub::People people(s);
    for (const std::uint64_t rights : {0ull, 1ull << 1, 1ull << 3, 1ull << 22, 1ull << 23, 1ull << 24, 3ull << 22})
        for (const std::size_t rooms : {std::size_t{10}, std::size_t{1}})
        {
            discord::Guild g = s.guilds[0];
            g.permissions = rights;
            g.rooms.resize(rooms);
            for (const discord::Room &r : g.rooms)
                for (const discord::VoiceSeat &seat : s.seats[r.id])
                {
                    CHECK(people.find(seat.user_id) == discord::find_user(s, seat.user_id));
                    const auto a = discord::occupant_marks(s, r.id, seat);
                    const auto b = hub::seat_marks(s, r.id, seat, people.find(seat.user_id));
                    CHECK(a.camera == b.camera && a.screen == b.screen);
                    CHECK(hub::seat_moderatable(s, g, seat.user_id) == !discord::mod::items(s, g, seat.user_id).empty());
                }
        }
    std::puts("model: hash lookups, camera/screen marks and moderator rights equal the searches they replace passed");
}

void hub_tests(const std::string &fonts)
{
    discord::Snapshot s = big_server(0);
    Stage st(fonts);
    st.frame(s);
    CHECK(st.hub->take_timing().rfind("hub frame mode=home", 0) == 0); // the first frame of a page
    st.frame(s, D::left);
    st.frame(s, D::down); // the rail: the big server
    CHECK(st.hub->selected() == "500");
    std::string line = st.hub->take_timing();
    CHECK(line.rfind("hub frame mode=server", 0) == 0);
    CHECK(value_of(line, "rows") == 260); // 10 voice channels and 250 people
    CHECK(value_of(line, "drawn") <= 22 && value_of(line, "drawn") >= 15);
    std::printf("hub: 260 rows, first frame: [HUI] %s\n", line.c_str());
    // Off-screen rows are not drawn: the shapes of a frame do not grow with the server.
    const std::size_t shapes = st.list.instances().size();
    for (int i = 0; i < 120; ++i)
        st.frame(s);
    CHECK(st.asked_worst <= hub::PictureGate::kPerFrame);
    // Only what is in view and a screen away was asked for: not all 250.
    CHECK(st.asked.size() >= 20 && st.asked.size() <= 70);
    std::printf("hub: pictures asked for %zu of 250, at most %d started in a frame; %zu shapes drawn\n", st.asked.size(),
                st.asked_worst, shapes);
    // The model is built on a new snapshot, not per frame (and once a second as a backstop).
    for (line.clear(); line.empty() || line.find("frames=") == std::string::npos;)
    {
        st.frame(s);
        line = st.hub->take_timing();
    }
    CHECK(value_of(line, "frames") >= 290 && value_of(line, "rebuilds") <= 6);
    std::printf("hub: [HUI] %s\n", line.c_str());
    // A new snapshot shows at once.
    s.seats["600"].clear();
    ++s.now_ms;
    st.frame(s);
    st.frame(s, D::right);
    for (int i = 0; i < 400; ++i)
    {
        st.frame(s);
        if (line = st.hub->take_timing(); !line.empty())
            break;
    }
    CHECK(value_of(line, "rows") == 235);
    std::puts("hub: draws a screen of 260 rows, starts at most 3 pictures a frame, rebuilds on change only passed");
}

void resolve_tests(const std::string &fonts)
{
    // Every second person unknown: the Hub names only those near the view, of the server shown.
    const discord::Snapshot s = big_server(2);
    Stage st(fonts);
    st.frame(s);
    CHECK(st.hub->unnamed_in_view(s).empty()); // Home: nobody
    st.frame(s, D::left);
    st.frame(s, D::down);
    std::vector<std::string> ids = st.hub->unnamed_in_view(s);
    CHECK(!ids.empty() && ids.size() <= 60);
    CHECK(ids.front() == "1000000"); // in view first, top down
    std::set<std::string> seen(ids.begin(), ids.end());
    CHECK(seen.size() == ids.size() && !seen.count("1000248")); // the last channel is far below
    for (const std::string &id : ids)
        CHECK(id[0] == '1'); // the other server's are 2000000 and up
    const std::size_t at_top = ids.size();
    // Focus on the last channel: its people, and no longer the first channel's.
    st.frame(s, D::right);
    for (int i = 0; i < 12; ++i)
        st.frame(s, D::down);
    for (int i = 0; i < 200; ++i)
        st.frame(s);
    ids = st.hub->unnamed_in_view(s);
    seen = {ids.begin(), ids.end()};
    CHECK(seen.count("1000226") && !seen.count("1000000")); // the last channel (225 to 249) has the focus
    std::printf("resolve: %zu of 125 unknown people named at the top, %zu at the end\n", at_top, ids.size());

    hub::MemberAsk ask;
    CHECK(ask.update("", {}, 0) && ask.guild().empty()); // Home, at the start
    CHECK(!ask.update("500", {"1"}, 1000)); // only just reached on the rail
    CHECK(!ask.update("501", {"2"}, 1100)); // run past
    CHECK(!ask.update("501", {"2"}, 1200));
    CHECK(ask.update("501", {"2"}, 1400) && ask.guild() == "501" && ask.list() == "2");
    CHECK(!ask.update("501", {"2"}, 5000)); // nothing new
    CHECK(ask.update("501", {"3", "4"}, 5001) && ask.list() == "3,4");
    CHECK(!ask.update("501", {"5"}, 5500)); // once a second
    CHECK(ask.update("501", {"5"}, 6100));
    CHECK(!ask.update("501", {}, 9000)); // all named: no need to say so
    std::vector<std::string> many;
    for (int i = 0; i < 500; ++i)
        many.push_back(std::to_string(1000 + i));
    CHECK(ask.update("501", many, 12000));
    CHECK(std::count(ask.list().begin(), ask.list().end(), ',') == 59);
    std::puts("resolve: only people in view or a screen away, only the server shown, dwell, once a second, 60 ids at most "
              "passed");
}

void section_tests(const std::string &fonts)
{
    for (int waiting = 1; waiting <= 60; ++waiting)
    {
        discord::Snapshot s;
        s.now_ms = 5;
        s.me = person(999999, discord::Presence::online, false);
        for (int i = 0; i < 4; ++i)
            s.friends.push_back(person(i, discord::Presence::online, true));
        for (int i = 10; i < 30; ++i)
            s.friends.push_back(person(i, discord::Presence::offline, true));
        for (int i = 0; i < waiting; ++i)
            (i % 3 ? s.requests_in : s.requests_out).insert(std::to_string(3000000 + i));
        hub::HomeSections sec;
        auto online_bottom = [&] { // where the last online friend ends, nothing scrolled
            const auto rows = hub::home_rows(s, sec);
            const auto layout = screens::friends_layout(rows);
            float bottom = 0.0f;
            int online = 0;
            for (std::size_t i = 0; i < rows.size(); ++i)
                if (rows[i].kind == hub::HomeRow::Kind::person && rows[i].user->presence == discord::Presence::online)
                {
                    ++online;
                    bottom = layout[i].y + layout[i].h;
                }
            CHECK(online == 4);
            return bottom;
        };
        // Collapsed at first: one row for all of them, and nobody who is offline.
        std::vector<hub::HomeRow> rows = hub::home_rows(s, sec);
        CHECK(rows[0].kind == hub::HomeRow::Kind::section && std::string(rows[0].label) == "Friend requests");
        CHECK(rows[0].count == waiting && !rows[0].open && rows[0].focusable());
        for (const hub::HomeRow &r : rows)
        {
            CHECK(r.kind != hub::HomeRow::Kind::request);
            CHECK(r.kind != hub::HomeRow::Kind::person || r.user->presence != discord::Presence::offline);
        }
        CHECK(rows.back().kind == hub::HomeRow::Kind::section && rows.back().count == 20); // "Offline (20)"
        CHECK(online_bottom() <= screens::kContentBottom);
        // Open: a few at a time, the online friends still on screen however many wait.
        sec.toggle(hub::Section::requests);
        rows = hub::home_rows(s, sec);
        const auto shown = std::count_if(rows.begin(), rows.end(),
                                         [](const hub::HomeRow &r) { return r.kind == hub::HomeRow::Kind::request; });
        CHECK(rows[0].open && shown == std::min(waiting, hub::HomeSections::kRequestRows));
        CHECK(online_bottom() <= screens::kContentBottom);
        // The window follows the focus through all of them and back, then lets go at both ends.
        int steps = 0;
        while (sec.scroll_requests(static_cast<int>(shown) - 1, 1, waiting))
            ++steps;
        CHECK(steps == std::max(0, waiting - hub::HomeSections::kRequestRows));
        CHECK(sec.request_window(waiting).last == waiting);
        while (sec.scroll_requests(0, -1, waiting))
            --steps;
        CHECK(steps == 0 && sec.request_window(waiting).first == 0);
        // Requests answered elsewhere while the window was far down: still a full window.
        sec.request_first = 50;
        CHECK(sec.request_window(2).first == 0 && sec.request_window(2).last == 2);
        sec.toggle(hub::Section::requests);
        CHECK(!sec.requests_open && sec.request_window(waiting).size() == 0);
        sec.toggle(hub::Section::offline);
        CHECK(hub::home_rows(s, sec).back().user->presence == discord::Presence::offline);
    }
    // Through the Hub: Cross on the header opens it, it stays open for the session, and a request
    // that arrives while a friend has the focus does not move the focus off them.
    discord::Snapshot s;
    s.now_ms = 5;
    s.me = person(999999, discord::Presence::online, false);
    for (int i = 0; i < 3; ++i)
        s.friends.push_back(person(i, discord::Presence::online, true));
    s.dm_by_user = {{"1000000", "900"}, {"1000001", "901"}, {"1000002", "902"}};
    Stage st(fonts);
    st.frame(s);
    st.frame(s, D::right);
    st.frame(s, D::down); // P1
    s.requests_in = {"3000000", "3000001", "3000002", "3000003"};
    ++s.now_ms;
    st.frame(s);
    st.frame(s, D::none, hui::action_bit(A::confirm));
    std::optional<screens::HomeOpen> open = st.hub->take_open();
    CHECK(open && open->user_id == "1000001");
    st.frame(s, D::up);
    st.frame(s, D::up); // the header
    st.frame(s, D::none, hui::action_bit(A::confirm)); // opens
    CHECK(!st.hub->take_open() && st.hub->take_requests().empty());
    for (int i = 0; i < 4; ++i)
        st.frame(s, D::down); // the fourth request: the window moved by one for it
    st.frame(s, D::none, hui::action_bit(A::confirm));
    std::vector<discord::Request> sent = st.hub->take_requests();
    CHECK(sent.size() == 1 && sent[0].user_id == "3000003");
    st.frame(s, D::down); // out of the section: the first friend
    st.frame(s, D::none, hui::action_bit(A::confirm));
    open = st.hub->take_open();
    CHECK(open && open->user_id == "1000000");
    // Away to a server and back: still open.
    st.hub->show("500");
    st.hub->show("");
    st.frame(s);
    st.frame(s, D::right);
    for (int i = 0; i < 6; ++i)
        st.frame(s, D::up);
    st.frame(s, D::down);
    st.frame(s, D::none, hui::action_bit(A::confirm));
    sent = st.hub->take_requests();
    CHECK(sent.size() == 1 && sent[0].user_id == "3000000");
    std::puts("sections: Friend requests collapsed at first, opens with Cross and stays, 1..60 requests never push an "
              "online friend off screen, focus keeps its person; Offline collapsed passed");
}

void profile_tests()
{
    using namespace discord::profile;
    using Kind = SheetStep::Kind;
    using Stage = SelfSheet::Stage;
    SelfSheet p;
    CHECK(!p.active() && p.status() == kStatusUnknown && !p.custom_known());
    CHECK(p.confirm(false, 0).kind == Kind::none); // closed: nothing happens
    p.open();
    CHECK(p.stage() == Stage::menu && SelfSheet::rows(false).size() == 4 && SelfSheet::rows(true).size() == 5);
    p.sync("", "", "", 0);
    CHECK(p.status() == kStatusUnknown); // not known: none claimed
    p.sync("idle", "brb", "", 10);
    CHECK(p.status() == 1 && p.custom() == "brb" && p.custom_known());
    // The picker starts on the current one; Cross sends the pick.
    p.confirm(false, 20);
    CHECK(p.stage() == Stage::picker && p.pick() == 1);
    CHECK(p.move(1, false) && p.move(1, false) && !p.move(1, false) && p.pick() == 3);
    SheetStep step = p.confirm(false, 30);
    CHECK(step.kind == Kind::send && step.key == "status" && step.text == "invisible" && p.stage() == Stage::menu);
    p.sync("idle", "brb", "", 40); // Discord's answer is on its way: the pick shows
    CHECK(p.status() == 3);
    p.sync("idle", "brb", "Discord did not save it.", 50); // refused: back to what it was, and why
    CHECK(p.status() == 1 && p.note() == "Discord did not save it.");
    // Circle in the picker changes nothing.
    p.confirm(false, 60);
    p.move(-1, false);
    p.back();
    CHECK(p.stage() == Stage::menu && p.status() == 1);
    // Custom status: the keyboard; too long is refused and stays up; trimmed text goes out; "" clears.
    CHECK(p.move(1, false));
    CHECK(p.confirm(false, 70).kind == Kind::type && p.stage() == Stage::typing &&
          p.typing_row() == SheetRow::custom_status);
    CHECK(p.typed(std::string(129, 'x'), 80).kind == Kind::refused && p.stage() == Stage::typing && !p.note().empty());
    step = p.typed("  on the PS5 ", 90);
    CHECK(step.kind == Kind::send && step.key == "custom_status" && step.text == "on the PS5" && p.custom() == "on the PS5");
    p.sync("idle", "brb", "Discord did not save it.", 95); // the old failure is not this one's
    CHECK(p.custom() == "on the PS5");
    p.sync("idle", "on the PS5", "", 90 + SelfSheet::kWatchMs);
    CHECK(p.custom() == "on the PS5");
    p.confirm(false, 20000);
    CHECK(p.typed("", 20001).text.empty() && p.custom().empty() && p.custom_known());
    // Display name: its own limit.
    CHECK(p.move(1, false));
    p.confirm(false, 20002);
    CHECK(p.typing_row() == SheetRow::display_name && p.typed(std::string(33, 'n'), 20003).kind == Kind::refused);
    step = p.typed("New Name", 20004);
    CHECK(step.kind == Kind::send && step.key == "global_name" && step.text == "New Name");
    // Profile settings leaves the sheet; the call row is there only in a call.
    CHECK(p.move(1, false) && !p.move(1, false) && p.move(1, true));
    CHECK(p.confirm(true, 20005).kind == Kind::call && !p.active());
    p.open();
    p.move(1, true), p.move(1, true), p.move(1, true), p.move(1, true);
    CHECK(p.confirm(false, 20006).kind == Kind::settings && !p.active()); // the call ended under the focus
    // Square: to the call in one, away otherwise; not from the picker.
    p.open();
    CHECK(p.square(true).kind == Kind::call && !p.active());
    p.open();
    CHECK(p.square(false).kind == Kind::none && !p.active());
    p.open();
    p.confirm(true, 20007);
    CHECK(p.square(true).kind == Kind::none && p.stage() == Stage::picker);
    p.back();
    p.back();
    CHECK(!p.active());
    std::puts("self profile: menu, status picker, custom status and name with their limits, refusals put back, settings, "
              "call, Square passed");
}
} // namespace

int main(int argc, char **argv)
{
    const std::string fonts = argc > 1 ? argv[1] : "app/assets/fonts";
    viewport_tests();
    model_tests();
    hub_tests(fonts);
    resolve_tests(fonts);
    section_tests(fonts);
    profile_tests();
    std::printf("hub perf: %d checks passed\n", checks);
    return 0;
}
