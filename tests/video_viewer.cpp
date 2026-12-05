// SPDX-License-Identifier: AGPL-3.0-or-later
// Phase 2b viewer (app/src/discord/video_viewer.hpp): idle -> waiting -> playing -> ended, one
// request in flight, stale answers dropped by generation and by seq, 15 fps pacing, keep-alive
// stop; then the call view's Watch stream action through VoiceRoom (tests/call_people.cpp style):
// offered only for a camera, refused with a note while video_decode is 0, sent every frame while
// watched, stopped by Close (Circle), by leaving, and by Stop watching. The drawing itself is not
// linked here (as in tests/call_people.cpp); only the viewer's geometry is checked.
#include "../app/src/screens/voice.cpp"
#include "discord/video_viewer.hpp"

#include <cassert>
#include <cstdio>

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

using discord::VideoViewer;
using S = VideoViewer::State;
using R = VideoViewer::Result;

static void state_machine()
{
    VideoViewer v;
    std::int64_t t = 1000;
    assert(v.state() == S::idle && !v.due(t));
    v.tick(t);
    assert(v.state() == S::idle); // idle never fetches

    v.watch("42", t);
    assert(v.state() == S::waiting && v.user() == "42" && v.due(t));
    const VideoViewer::Ticket a = v.begin(t);
    assert(a.after == 0 && v.in_flight() && !v.due(t) && !v.due(t + 10000)); // single in flight
    // Nothing yet (decoder open, no picture): still waiting, retried after kRetryMs.
    assert(!v.finish(a, R::none, 0, t + 5));
    assert(v.state() == S::waiting && !v.in_flight() && !v.due(t + 5) && v.due(t + 5 + VideoViewer::kRetryMs));
    // No decoder yet (404 before any frame): still waiting, slower.
    t += 40;
    v.watch("42", t); // the screen keeps it alive
    VideoViewer::Ticket b = v.begin(t);
    assert(!v.finish(b, R::gone, 0, t) && v.state() == S::waiting && v.next_at() == t + VideoViewer::kGoneRetryMs);

    // The first frame: playing; the next request waits the 15 fps interval and asks after its seq.
    t = v.next_at();
    v.watch("42", t);
    b = v.begin(t);
    assert(v.finish(b, R::frame, 7, t) && v.state() == S::playing && v.seq() == 7 && v.frames() == 1);
    assert(!v.due(t + VideoViewer::kFrameIntervalMs - 1) && v.due(t + VideoViewer::kFrameIntervalMs));
    t += VideoViewer::kFrameIntervalMs;
    v.watch("42", t);
    b = v.begin(t);
    assert(b.after == 7);
    // A frame not newer than the last shown (a resend, a reordered reply): dropped, not shown.
    assert(!v.finish(b, R::frame, 7, t) && v.seq() == 7 && v.stale() == 1 && v.state() == S::playing);
    b = v.begin(t + 40);
    assert(!v.finish(b, R::frame, 3, t + 40) && v.seq() == 7 && v.stale() == 2);

    // A late reply from an earlier watch: another user was picked meanwhile. Dropped by generation,
    // and it does not close the new watch's request.
    t += 100;
    v.watch("42", t);
    const VideoViewer::Ticket old = v.begin(t);
    v.watch("43", t + 1); // another person: new generation, waiting, nothing in flight
    assert(v.state() == S::waiting && v.user() == "43" && v.seq() == 0 && !v.in_flight());
    const VideoViewer::Ticket fresh = v.begin(t + 1);
    assert(!v.finish(old, R::frame, 99, t + 2)); // 42's frame never shows for 43
    assert(v.in_flight() && v.seq() == 0 && v.state() == S::waiting);
    assert(v.finish(fresh, R::frame, 1, t + 3) && v.state() == S::playing && v.seq() == 1);

    // Frames stop: after kEndedMs without one, ended (by tick, or by a 204).
    t += 3;
    for (std::int64_t at = t; at <= t + VideoViewer::kEndedMs + 100; at += 100)
    {
        v.watch("43", at);
        v.tick(at);
        if (v.due(at))
            v.finish(v.begin(at), R::none, 0, at);
    }
    assert(v.state() == S::ended);
    // It comes back: playing again.
    t += VideoViewer::kEndedMs + 200;
    v.watch("43", t);
    if (!v.due(t))
        t = v.next_at(), v.watch("43", t);
    assert(v.finish(v.begin(t), R::frame, 2, t) && v.state() == S::playing);
    // The decoder goes away (404 after frames): ended at once.
    t += 100;
    v.watch("43", t);
    assert(!v.finish(v.begin(t), R::gone, 0, t) && v.state() == S::ended);

    // 409: decoding off -> disabled; turned on again (204/200): back to waiting/playing.
    t += 1000;
    v.watch("43", t);
    assert(!v.finish(v.begin(t), R::disabled, 0, t) && v.state() == S::disabled);
    assert(v.next_at() == t + VideoViewer::kDisabledRetryMs);
    t = v.next_at();
    v.watch("43", t);
    // Decoding again, but its last frame is seconds old: ended, not a frozen "playing".
    assert(!v.finish(v.begin(t), R::none, 0, t) && v.state() == S::ended);
    t = v.next_at();
    v.watch("43", t);
    assert(v.finish(v.begin(t), R::frame, 3, t) && v.state() == S::playing);
    // A failure (no answer) keeps the state, retries later.
    t += 100;
    v.watch("43", t);
    assert(!v.finish(v.begin(t), R::failed, 0, t) && v.state() == S::playing && v.next_at() == t + VideoViewer::kFailRetryMs);
    // 409 with no frame ever (a new watch): disabled, then 404 once it is on: waiting.
    VideoViewer w;
    w.watch("5", 0);
    assert(!w.finish(w.begin(0), R::disabled, 0, 0) && w.state() == S::disabled);
    w.watch("5", VideoViewer::kDisabledRetryMs);
    assert(!w.finish(w.begin(VideoViewer::kDisabledRetryMs), R::gone, 0, VideoViewer::kDisabledRetryMs) &&
           w.state() == S::waiting);

    // stop(): idle at once; a reply in flight is dropped.
    t += 1000;
    v.watch("43", t);
    const VideoViewer::Ticket inflight = v.begin(t);
    v.stop();
    assert(v.state() == S::idle && !v.due(t) && !v.in_flight());
    assert(!v.finish(inflight, R::frame, 50, t + 1) && v.state() == S::idle);
    // watch("") is stop.
    v.watch("43", t);
    v.watch("", t);
    assert(v.state() == S::idle);
    // Keep-alive: the screen stopped asking (left by any route) -> idle by itself, no fetch after.
    v.watch("43", t);
    v.tick(t + VideoViewer::kKeepAliveMs);
    assert(v.state() == S::waiting);
    v.tick(t + VideoViewer::kKeepAliveMs + 1);
    assert(v.state() == S::idle && !v.due(t + 100000));

    // Pacing over a second of frames at 60 fps available: at most 15 requests answered with frames.
    VideoViewer p;
    std::int64_t now = 0;
    p.watch("1", now);
    std::uint64_t seq = 0;
    int shown = 0;
    for (; now < 1000; now += 1) // the thread wakes whenever due
    {
        p.watch("1", now);
        if (p.due(now))
            shown += p.finish(p.begin(now), R::frame, ++seq, now);
    }
    assert(shown == 15); // t = 0, 67, ..., 938: never 16 in a second
    std::printf("video viewer: states idle/waiting/playing/ended/disabled, single in flight, stale seq and "
                "stale generation dropped, keep-alive stop, %d frames in 1 s (15 fps cap) passed\n",
                shown);
    assert(std::string(discord::video_state_text(S::waiting)) == "Waiting for video…");
    assert(std::string(discord::video_state_text(S::ended)) == "Stream ended");
}

static int watches(const std::vector<discord::Request> &r, const std::string &user)
{
    int n = 0;
    for (const discord::Request &q : r)
        n += q.kind == discord::Request::Kind::video_watch && q.user_id == user;
    return n;
}

static void watch_action()
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::VoiceRoom room(ink);
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;

    discord::Snapshot s;
    s.me.id = "1";
    s.me.name = "me";
    discord::User amy;
    amy.id = "3";
    amy.name = "amy";
    amy.is_friend = true;
    s.friends = {amy};
    s.voice.state = discord::VoiceState::connected;
    s.voice.channel_id = "32";
    discord::VoiceSeat me, a, b;
    me.user_id = "1";
    a.user_id = "3";
    b.user_id = "9";
    s.seats["32"] = {me, a, b};
    s.voice.cameras = {"3"}; // amy has her camera on; 9 has none

    auto nav = [&](hui::Direction d) {
        hui::InputFrame in;
        in.nav = d;
        return room.update(s, in, 0.016f, feedback, requests);
    };
    auto press = [&](hui::Action action) {
        hui::InputFrame in;
        in.pressed = hui::action_bit(action);
        return room.update(s, in, 0.016f, feedback, requests);
    };

    assert(screens::sheet_rows(s, "3") == screens::kSheetRows + 1 && screens::sheet_rows(s, "9") == screens::kSheetRows);
    room.open("32");
    nav(hui::Direction::up);
    nav(hui::Direction::right);      // amy
    press(hui::Action::confirm);     // her card
    for (int i = 0; i < 6; ++i)      // down to the last row: Watch stream (the fifth)
        nav(hui::Direction::down);
    // video_decode is 0: the action explains and asks for nothing.
    s.prefs.video_decode = 0;
    requests.clear();
    press(hui::Action::confirm);
    assert(watches(requests, "3") == 0 && room.watching().empty());
    // Decoding on: Watch starts the viewer, the card closes, the request goes out.
    s.prefs.video_decode = 1;
    press(hui::Action::confirm);
    assert(room.watching() == "3" && watches(requests, "3") == 1);
    // Every frame while it is up, the watch is asked again (the client's keep-alive).
    requests.clear();
    nav(hui::Direction::none);
    nav(hui::Direction::none);
    assert(watches(requests, "3") == 2);
    // R1 walks the quality; L1 fills the screen, where Auto may go to 1080p; Circle shrinks it first.
    auto asked = [&] {
        for (auto r = requests.rbegin(); r != requests.rend(); ++r)
            if (r->kind == discord::Request::Kind::video_watch)
                return r->value;
        return -1;
    };
    assert(room.watch_quality() == VWATCH_AUTO && asked() == VWATCH_720); // beside the faces
    press(hui::Action::page_prev);
    nav(hui::Direction::none);
    assert(room.watch_full() && asked() == VWATCH_AUTO);
    press(hui::Action::page_next);
    assert(room.watch_quality() == VWATCH_720);
    press(hui::Action::page_next);
    nav(hui::Direction::none);
    assert(room.watch_quality() == VWATCH_1080 && asked() == VWATCH_1080);
    press(hui::Action::back);
    assert(!room.watch_full() && room.watching() == "3");
    press(hui::Action::page_next);
    assert(room.watch_quality() == VWATCH_AUTO);
    // One row of faces under the viewer: Right walks all three, no second row.
    nav(hui::Direction::left);
    nav(hui::Direction::right);
    nav(hui::Direction::right);
    requests.clear();
    press(hui::Action::back); // faces -> controls; the viewer stays
    assert(room.watching() == "3");
    // Circle at the controls: Close video, not leave the screen; the stop goes out at once.
    requests.clear();
    assert(press(hui::Action::back));
    assert(room.watching().empty() && watches(requests, "") == 1);
    requests.clear();
    nav(hui::Direction::none);
    assert(watches(requests, "3") == 0); // nothing asked any more
    // The person without a camera: their card has no Watch row (four rows, Send message last).
    nav(hui::Direction::up);
    nav(hui::Direction::right);
    nav(hui::Direction::right); // 9
    press(hui::Action::confirm);
    for (int i = 0; i < 6; ++i)
        nav(hui::Direction::down);
    requests.clear();
    press(hui::Action::confirm); // Send message
    assert(room.take_message() == "9" && watches(requests, "9") == 0);
    // Watch again, then Stop watching from the card.
    room.open("32");
    nav(hui::Direction::up);
    nav(hui::Direction::right);
    press(hui::Action::confirm);
    for (int i = 0; i < 6; ++i)
        nav(hui::Direction::down);
    press(hui::Action::confirm);
    assert(room.watching() == "3");
    press(hui::Action::confirm); // the face again: her card, now with Stop watching
    for (int i = 0; i < 6; ++i)
        nav(hui::Direction::down);
    requests.clear();
    press(hui::Action::confirm);
    assert(room.watching().empty() && watches(requests, "") == 1);
    // Watching, then Leave the call: stopped too.
    press(hui::Action::confirm);
    for (int i = 0; i < 6; ++i)
        nav(hui::Direction::down);
    press(hui::Action::confirm);
    assert(room.watching() == "3");
    press(hui::Action::back); // faces -> controls
    for (int i = 0; i < 6; ++i)
        nav(hui::Direction::right); // to Leave
    requests.clear();
    assert(!press(hui::Action::confirm));
    assert(room.watching().empty() && watches(requests, "") == 1);
    // A stranger's Go Live (known from the voice state alone): a Watch row, the card opens on it, and
    // what is asked for is their stream ("0<user>").
    s.seats["32"][2].stream = true;
    assert(screens::sheet_rows(s, "9") == screens::kSheetRows + 1);
    room.open("32");
    nav(hui::Direction::up);
    nav(hui::Direction::right);
    nav(hui::Direction::right);
    press(hui::Action::confirm);
    requests.clear();
    press(hui::Action::confirm);
    assert(room.watching() == "9" && watches(requests, "09") == 1);
    s.seats["32"][2].stream = false;
    // A fresh visit starts without the viewer.
    room.open("32");
    assert(room.watching().empty());
    // The picture's place: letterboxed in the band at the frame's aspect.
    const hui::gfx::Rect band = screens::viewer_band();
    const hui::gfx::Rect pic = screens::viewer_picture(band, 640, 360);
    assert(pic.h <= band.h && pic.w <= band.w && std::fabs(pic.w / pic.h - 640.0f / 360.0f) < 0.01f);
    std::puts("video viewer: Watch stream only for cameras, refused while video_decode is 0, kept alive each frame, "
              "one row of faces under the viewer, Close (Circle) / Stop watching / Leave stop it passed");
}

// L1 on a person's camera: the viewer, full screen at once; back to the same tile.
static void camera_full_screen()
{
    using discord::WatchStream;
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
    s.prefs.video_decode = 1;
    auto seat = [](const char *id, bool video, bool stream) {
        discord::VoiceSeat v;
        v.user_id = id;
        v.video = video;
        v.stream = stream;
        return v;
    };
    // 1 us, 3 camera, 4 Go Live, 5 camera and Go Live, 6 nothing, 7 a share over the call's connection
    s.seats["32"] = {seat("1", false, false), seat("3", true, false), seat("4", false, true),
                     seat("5", true, true),   seat("6", false, false), seat("7", false, false)};
    s.voice.cameras = {"3", "5", "7"};
    s.voice.screens = {"7"};
    auto nav = [&](hui::Direction d) {
        hui::InputFrame in;
        in.nav = d;
        assert(room.update(s, in, 0.016f, feedback, requests));
    };
    auto press = [&](hui::Action action) {
        hui::InputFrame in;
        in.pressed = hui::action_bit(action);
        assert(room.update(s, in, 0.016f, feedback, requests));
    };
    auto last = [&] {
        for (auto r = requests.rbegin(); r != requests.rend(); ++r)
            if (r->kind == discord::Request::Kind::video_watch)
                return *r;
        assert(false); // no video_watch request
        return discord::Request{};
    };
    auto focus = [&](int i) {
        room.open("32");
        requests.clear();
        nav(hui::Direction::up);
        for (int k = 0; k < i; ++k)
            nav(hui::Direction::right);
        assert(room.focused_person() == i);
    };
    auto grid_again = [&](int i) {
        assert(room.watching().empty() && !room.watch_full() && room.watch_stream() == WatchStream::none);
        assert(last().user_id.empty() && room.focused_person() == i);
    };

    // The tile: the right feed (the plain id: their camera), full screen, asked for at full size.
    focus(1);
    press(hui::Action::page_prev);
    assert(room.watching() == "3" && room.watch_full() && room.watch_stream() == WatchStream::camera);
    assert(room.watch_feed() == "3" && last().user_id == "3" && last().value == VWATCH_AUTO);
    // R1: 720p, 1080p, Auto, each reaching the request.
    for (int q : {VWATCH_720, VWATCH_1080, VWATCH_AUTO})
    {
        press(hui::Action::page_next);
        nav(hui::Direction::none);
        assert(room.watch_quality() == q && last().value == q && room.watch_full() && last().user_id == "3");
    }
    nav(hui::Direction::right); // the D-pad moves nothing behind it
    press(hui::Action::back);
    grid_again(1);
    // L1 closes it as well.
    press(hui::Action::page_prev);
    assert(room.watch_full());
    press(hui::Action::page_prev);
    grid_again(1);
    // People come and go meanwhile: their tile, not the old place. Gone themselves: still a tile.
    press(hui::Action::page_prev);
    s.seats["32"].insert(s.seats["32"].begin(), seat("2", false, false));
    press(hui::Action::back);
    grid_again(2);
    press(hui::Action::page_prev);
    assert(room.watching() == "3");
    const auto seats = s.seats["32"];
    s.seats["32"] = {seat("1", false, false)};
    press(hui::Action::back);
    grid_again(0);
    s.seats["32"] = seats;
    s.seats["32"].erase(s.seats["32"].begin());

    // Camera and Go Live: L1 is the camera, Watch on the card is still their share.
    focus(3);
    press(hui::Action::page_prev);
    assert(room.watching() == "5" && room.watch_feed() == "5" && room.watch_stream() == WatchStream::camera);
    press(hui::Action::back);
    grid_again(3);
    press(hui::Action::confirm);
    for (int i = 0; i < screens::kWatchRow; ++i)
        nav(hui::Direction::down);
    press(hui::Action::confirm);
    assert(last().user_id == "05" && room.watch_stream() == WatchStream::share && !room.watch_full());

    // The card, on any row and on its Watch row: L1 there too.
    for (int row : {0, screens::kWatchRow})
    {
        focus(1);
        press(hui::Action::confirm);
        for (int i = 0; i < row; ++i)
            nav(hui::Direction::down);
        press(hui::Action::page_prev);
        assert(room.watching() == "3" && room.watch_full() && room.watch_stream() == WatchStream::camera);
        press(hui::Action::back);
        grid_again(1);
    }
    // Opened with Watch camera: beside the faces first, and Circle shrinks before it closes, as before.
    focus(1);
    press(hui::Action::confirm);
    for (int i = 0; i < screens::kWatchRow; ++i)
        nav(hui::Direction::down);
    press(hui::Action::confirm);
    assert(room.watching() == "3" && !room.watch_full() && room.watch_stream() == WatchStream::camera);
    press(hui::Action::page_prev);
    assert(room.watch_full());
    press(hui::Action::back);
    assert(!room.watch_full() && room.watching() == "3");

    // Screen shares as before: L1 on the tile (Go Live, or over the call) or the card does nothing;
    // Watch, then L1 full screen, Circle back beside the faces, the same feed throughout.
    for (int at : {2, 5})
    {
        const std::string id = at == 2 ? "4" : "7", feed = at == 2 ? "04" : "7";
        focus(at);
        press(hui::Action::page_prev);
        assert(room.watching().empty() && watches(requests, feed) == 0 && room.focused_person() == at);
        press(hui::Action::confirm); // the card opens on Watch
        press(hui::Action::page_prev);
        assert(room.watching().empty());
        press(hui::Action::confirm);
        assert(room.watching() == id && last().user_id == feed && room.watch_stream() == WatchStream::share);
        assert(!room.watch_full() && last().value == VWATCH_720);
        press(hui::Action::page_prev);
        nav(hui::Direction::none);
        assert(room.watch_full() && last().user_id == feed && last().value == VWATCH_AUTO);
        press(hui::Action::page_next);
        assert(room.watch_quality() == VWATCH_720);
        press(hui::Action::back);
        assert(!room.watch_full() && room.watching() == id && room.watch_feed() == feed);
    }
    // Nothing on, and ourselves: nothing. Video off: nothing asked.
    for (int at : {0, 4})
    {
        focus(at);
        press(hui::Action::page_prev);
        assert(room.watching().empty());
    }
    focus(1);
    s.prefs.video_decode = 0;
    press(hui::Action::page_prev);
    assert(room.watching().empty() && watches(requests, "3") == 0);

    // No picture: a camera shows the avatar and name; a share is as before.
    for (S st : {S::idle, S::waiting, S::disabled, S::playing, S::ended})
    {
        const bool may = st == S::playing || st == S::ended;
        assert(discord::watch_placeholder(WatchStream::camera, st, false));
        assert(discord::watch_placeholder(WatchStream::camera, st, true) == !may);
        assert(!discord::watch_placeholder(WatchStream::share, st, false));
        assert(!discord::watch_placeholder(WatchStream::share, st, true));
    }
    std::puts("video viewer: L1 on a camera's tile or card opens it full screen (feed = user id, stream = camera), R1 walks "
              "Auto/720p/1080p, Circle and L1 return to the same tile, camera + Go Live picks the camera, placeholder "
              "without a picture, screen shares unchanged passed");
}

// deliverables-33: frames from the app's hardware decoder arrive without a request (push_frame).
static void hw_push()
{
    discord::VideoViewer v;
    using S = discord::VideoViewer::State;
    assert(!v.push_frame(1, 0) && v.state() == S::idle); // nobody watched: dropped
    v.watch("42", 0);
    assert(v.state() == S::waiting && v.push_frame(1, 10) && v.state() == S::playing && v.seq() == 1);
    assert(!v.push_frame(1, 20) && v.stale() == 1);      // not newer
    assert(v.push_frame(5, 30) && v.frames() == 2 && !v.in_flight());
    v.tick(100);
    assert(v.state() == S::playing);
    const std::int64_t later = 30 + discord::VideoViewer::kEndedMs + 1;
    v.watch("42", later); // the screen keeps it alive; no frame for kEndedMs: ended
    v.tick(later);
    assert(v.state() == S::ended);
    assert(v.push_frame(6, later + 1) && v.state() == S::playing); // a frame plays again
    v.watch("43", later + 2);                            // another user: a new watch, seq from 0
    assert(v.state() == S::waiting && v.push_frame(1, later + 3));
    std::puts("video viewer: push_frame (hardware decoder) plays, drops stale and idle frames, a new watch starts over passed");
}

// feature/hwdecode-live: the hand-over between the core's software frames and the app's hardware ones.
// Before rebase(), hardware frames numbered from 1 after software frames (the core's seq) were all
// stale: no frame for kEndedMs and "Stream ended" - the old "stream ended after 2-3 s" symptom.
static void hw_handover()
{
    discord::VideoViewer v;
    using S = discord::VideoViewer::State;
    v.watch("42", 0);
    auto t = v.begin(0);
    assert(v.finish(t, discord::VideoViewer::Result::frame, 5000, 10) && v.state() == S::playing);
    // the bug, as it was: hardware frames 1, 2, ... after software seq 5000 never show
    for (std::uint64_t s = 1; s <= 90; ++s)
        assert(!v.push_frame(s, 10 + static_cast<std::int64_t>(s) * 33));
    v.watch("42", 3000);
    v.tick(3011);
    assert(v.state() == S::ended);
    // the fix: rebase at the hand-over; a software request still in flight is dropped
    discord::VideoViewer w;
    w.watch("42", 0);
    t = w.begin(0);
    assert(w.finish(t, discord::VideoViewer::Result::frame, 5000, 10));
    const auto late = w.begin(20); // in flight when the hardware takes over
    w.rebase(30);
    assert(!w.in_flight() && w.push_frame(1, 40) && w.push_frame(2, 73) && w.state() == S::playing);
    assert(!w.finish(late, discord::VideoViewer::Result::frame, 5001, 80) && w.seq() == 2);
    // and back to software: its seq (5002) shows at once
    w.rebase(100);
    t = w.begin(100);
    assert(w.finish(t, discord::VideoViewer::Result::frame, 5002, 110) && w.state() == S::playing);
    discord::VideoViewer idle;
    idle.rebase(0);
    assert(idle.state() == S::idle);
    std::puts("video viewer: rebase hands over between software and hardware frames (the 3 s \"Stream ended\" "
              "reproduced without it) passed");
}

int main()
{
    hw_push();
    hw_handover();
    state_machine();
    watch_action();
    camera_full_screen();
    return 0;
}
