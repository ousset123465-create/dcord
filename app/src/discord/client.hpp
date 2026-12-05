// ps5-discord - The app's side of the core: a background thread that talks to
// the core payload over loopback HTTP and builds the snapshot screens draw.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The core (core payload, ROADMAP.md) owns the Discord session; the app never
// sees the token or TLS. This client polls /api/state (sign-in, connection),
// /api/chat (account, presence, voice, read state), follows /api/events
// (messages), loads history and sends on request.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <pthread.h>

#include "discord/model.hpp"
#include "discord/request.hpp"
#include "discord/core_connection.hpp"
#include "discord/call_clock.hpp"
#include "discord/member_resolve.hpp"
#include "discord/call_pages.hpp"
#include "discord/video_viewer.hpp"
#include "discord/call_grid.hpp"
#include "../../../src/video_policy.h"

namespace hui::vdec
{
class HwBackend;   // discord/vdec_hw.hpp: the app's hardware decoder (prefs video_hwdec)
class HwHangWatch; // discord/hwdec_live.hpp: the 10 s watch on one decoder call
}

namespace discord
{

// The core API versions this app understands (ROADMAP.md, "Core API version").
inline constexpr int kApiVersionMin = 5;
inline constexpr int kApiVersionMax = 5;

// A Discord image fetched through the core, decoded to RGBA (w 0: it failed).
struct Image
{
    std::string url;
    int w = 0;
    int h = 0;
    std::vector<std::uint8_t> rgba;
    int frames = 1, columns = 1; // an animated sticker: a sheet of frames (discord/stickers.hpp)
    float fps = 0.0f;
};

// A key from the console's keyboard, as the core read it (USB HID usage code,
// modifier bits, lock lights).
class Client
{
  public:
    explicit Client(int port = 9041); // client.cpp (it owns a type only declared here)
    ~Client();
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    void start();
    // Queues a screen's request for the client thread.
    void submit(const Request &request);
    // Copies the latest snapshot into out when it changed since the last call.
    bool take(Snapshot &out);
    // Queues a CDN image (avatar, icon) for download; take_images hands back the results.
    void want_image(const std::string &url);
    std::vector<Image> take_images();
    // A voice message to play (Request::voice_note_play): mono S16 48 kHz PCM the core decoded;
    // an empty pcm means stop. take_audio hands them over, oldest first.
    struct Audio
    {
        std::string url;
        std::vector<std::int16_t> pcm;
    };
    std::vector<Audio> take_audio();
    // A watched camera's newest frame (GET /api/video_frame, src/video_frame.h), converted to
    // RGBA on the client's video thread so the UI thread only uploads it.
    struct VideoFrame
    {
        std::string user_id;
        int width = 0, height = 0;
        unsigned src_width = 0, src_height = 0;
        std::uint64_t seq = 0;
        std::vector<std::uint8_t> rgba;
        bool hw = false;                // decoded by the app's hardware decoder (prefs video_hwdec)
        std::uint64_t core_at_us = 0;   // hw: the core's CLOCK_MONOTONIC when it forwarded the unit
        std::uint64_t ready_us = 0;     // hw: when the RGBA was ready here (same clock)
        // prefs video_yuv_shader (deliverables-34): the picture as packed NV12 (gfx/yuv_video.hpp) in nv12
        // instead of RGBA in rgba; main.cpp uploads the planes and converts them on the GPU.
        bool yuv = false;
        std::vector<std::uint8_t> nv12;
        std::uint64_t prep_us = 0;      // the client's per-frame CPU work: the RGBA conversion, or the NV12 pack
    };
    // Request::video_watch lands here (submit): the call view asks every frame while it shows
    // user_id's stream; "" (or no ask for VideoViewer::kKeepAliveMs) stops all fetching.
    void watch_video(const std::string &user_id);
    // The viewer's state and whose; the newest frame when one arrived since the last call.
    VideoViewer::State video_state(std::string &user_id);
    bool take_video_frame(VideoFrame &out);
    // Live tiles (src/video_policy.h vthumbs): the client's video thread starts them by itself
    // from the call's cameras and video_mode, never on the UI thread; each frame comes back here
    // as it arrives (repaint per tile). thumb_users: the tiles active now (drop the others).
    std::vector<VideoFrame> take_thumb_frames();
    std::vector<std::string> thumb_users();
    // prefs video_hwdec (deliverables-33): the console's hardware decoder, set by main.cpp before
    // start(). Unset (the host): the software path only, whatever the pref says.
    using HwBackendFactory = std::unique_ptr<hui::vdec::HwBackend> (*)();
    void set_hw_backend_factory(HwBackendFactory f) { hw_factory_ = f; }
    // The synthetic stream's newest frame (prefs video_hwdec_synth, debug): no screen shows it,
    // main.cpp uploads it to a texture of its own to measure that step.
    bool take_hw_test_frame(VideoFrame &out);
    // prefs video_yuv_shader: the pref as last read from the core (main.cpp runs the GL probe the first
    // time it is on), and the probe's answer (1 R8/RG8 and the pass work, 0 not). Frames come as NV12
    // only when both are 1; otherwise they are today's RGBA.
    int yuv_wanted() const { return yuv_pref_.load(); }
    void set_yuv_supported(bool ok) { yuv_ok_ = ok ? 1 : 0; }
    bool yuv_frames() const { return yuv_pref_.load() > 0 && yuv_ok_.load() == 1; }
    // The on-disk avatar cache (before start()): avatars and server icons fetched once are kept
    // there as PNGs named by user id + avatar hash, and the people last seen (id, name, avatar
    // URL) beside them, so a relaunch draws faces at once instead of blank placeholders.
    void set_cache_dir(const std::string &dir);
    // A cached avatar or icon for url, decoded now (false: none on disk). The UI thread calls it
    // before the first paint of a picture; a miss goes through want_image as before.
    bool cached_image(const std::string &url, Image &out) const;
    // Keys typed on the console's keyboard since the last call, oldest first.
    // Development: raises a notice as if a DM had arrived (the toast's path, from the PC).
    void test_notice(const std::string &text);
    // The app is the one on screen (not minimised to the home screen, not under the PS
    // menu). The core shows the PS5's own alert while it is not.
    void set_front(bool front);
    bool front() const;
    bool quit_wanted() const { return quit_; }
    // The fatal teardown (main.cpp): asks the core to leave the call now, from the calling thread,
    // waiting at most timeout_ms. The HTTP status, or -1 when the core did not answer.
    int leave_voice_now(int timeout_ms);

  private:
    void run();
    void poll_state();
    void poll_chat();
    void poll_voice();
    bool poll_events(); // false: the core did not answer
    void poll_mentions();
    void handle(const Request &request);
    void fetch_images();
    void run_images();
    void run_events();
    void run_video();
    void run_hw(); // prefs video_hwdec: forwarded units -> hardware decoder -> RGBA (started on first use)
    void publish(); // marks the snapshot changed (lock held by caller)
    // Fills names and avatars the tree lacks (people in voice the core has no user object for
    // yet) from the people cache, and records what it has. Client thread.
    void remember_people(Snapshot &s);

    const int port_;
    pthread_t thread_{};
    // Download images apart from polling, so neither waits; several, as each picture is
    // a TLS fetch of its own in the core (a picker full of server emoji).
    pthread_t image_threads_[4]{};
    pthread_t events_thread_{}; // holds a long poll open: messages arrive as they are sent
    bool events_started_ = false;
    // The watched camera: one thread, one request in flight (VideoViewer), asleep while idle.
    pthread_t video_thread_{};
    bool video_started_ = false;
    HwBackendFactory hw_factory_ = nullptr;
    pthread_t hw_thread_{};
    bool hw_started_ = false;       // the video thread starts it the first time video_hwdec is on
    std::string hw_user_;           // guarded by video_mutex_: whose units the hw thread decodes now
    bool hw_failed_ = false;        // guarded by video_mutex_: hardware decode ended: software for this launch
    std::unique_ptr<hui::vdec::HwHangWatch> hw_hang_; // made in the constructor; the decode thread stamps, the video thread checks
    VideoFrame hw_test_frame_;      // guarded by video_mutex_
    bool hw_test_fresh_ = false;    // guarded by video_mutex_
    std::atomic<int> yuv_pref_{0};  // prefs video_yuv_shader as last parsed
    std::atomic<int> yuv_ok_{-1};   // main.cpp's GL probe: -1 not run, 0 failed, 1 passed
    std::mutex video_mutex_;
    std::condition_variable video_cv_;
    VideoViewer viewer_;       // guarded by video_mutex_
    VideoFrame video_frame_;   // guarded by video_mutex_
    bool video_fresh_ = false; // video_frame_ not taken yet
    vthumbs thumbs_{};                                // guarded by video_mutex_
    std::map<std::string, VideoFrame> thumb_frames_;  // guarded by video_mutex_: arrived, not taken
    // Per user: frames the UI took, and frames replaced before it took them (stale), reported
    // to the core with each request so its quality ladder sees what the app really showed.
    struct Shown
    {
        unsigned consumed = 0, stale = 0;
    };
    std::map<std::string, Shown> shown_; // guarded by video_mutex_
    vfocus_app focus_app_{};             // guarded by video_mutex_: the core's focus heartbeat, the viewer to restore
    // The call grid's plan (Request::Kind::video_tiles): which cameras get tiles, in its order, and
    // each one's max_w / max_h. Ignored kTilePlanMs after the last one (the grid resends each second).
    static constexpr std::int64_t kTilePlanMs = 3000;
    std::vector<grid::Want> tile_plan_; // guarded by video_mutex_
    std::int64_t tile_plan_ms_ = 0;      // guarded by video_mutex_
    std::vector<std::string> live_sent_; // the video thread's: whose cameras the core was told to decode (src/video_live.h)
    bool started_ = false;
    int images_started_ = 0;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    Snapshot snapshot_;    // guarded by mutex_
    std::uint64_t version_ = 0;
    std::uint64_t taken_ = 0;
    std::deque<Request> queue_;
    Request open_; // the last open_channel: the chat on screen (guarded by mutex_)
    std::atomic<unsigned> account_{0}; // grows when the account's data is reset
    std::deque<std::string> image_queue_; // guarded by mutex_
    std::vector<Image> images_;           // guarded by mutex_
    std::vector<Audio> audio_;            // guarded by mutex_
    std::atomic<long> events_next_{-1}; // -1: skip the backlog on first contact
    std::atomic<std::int64_t> last_chat_ms_{0}; // zeroed for a refresh now
    std::atomic<bool> chat_dirty_{false};        // an event changed the tree: refresh within a second
    // The tree's version the snapshot was built from (/api/chat?v=, 304 while it holds); -1
    // whenever the snapshot's account part was dropped, so the next poll gets it whole.
    std::atomic<long long> chat_version_{-1};
    std::int64_t last_mentions_ms_ = 0;
    std::atomic<bool> audio_scan_queued_{false}; // one Request::audio_scan in the queue at a time
    std::atomic<std::int64_t> audio_watch_ms_{0}; // steady: until then /api/voice is read each second (Request::audio_watch)
    std::int64_t last_voice_ms_ = 0; // a voice command zeroes it: the state comes back at once
    std::uint64_t notice_seq_ = 0; // Notice::seq, under mutex_
    // Smallest message age seen: the console clock's offset from Discord's (a PS5 off PSN can
    // drift by tens of seconds). Freshness is judged against it, not the raw clock.
    std::int64_t clock_skew_ms_ = INT64_MAX;
    std::atomic<bool> quit_{false}; // a quit request went through: the app closes
    std::string browser_error_; // client thread only; retained across state polls
    CoreConnection core_connection_; // startup handoff and established-core failures (client thread)
    bool been_ready_ = false;  // signed in and connected once this launch (same account)
    bool signing_out_ = false; // signed out: "Signing out..." until the next core is at the QR
    std::string start_error_;     // why /api/update/start was refused (client thread)
    bool update_checked_ = false; // the launch-time check was queued (once)
    bool replaced_core_ = false; // an older running core was told to quit (once per launch)
    std::string replaced_version_; // the version it reported (client thread)
    std::int64_t replaced_ms_ = 0;
    bool voice_known_ = false;   // /api/voice answered once: "not in a call" is the core's word
    bool prefetched_ = false; // recent conversations' history asked for once after sign-in
    std::atomic<bool> ready_{false}; // read by the image thread too
    std::string cache_dir_; // set before start(), read-only after: "" no disk cache
    struct Person
    {
        std::string name, avatar_url;
    };
    std::map<std::string, Person> people_; // the people cache by user id (client thread)
    CallClock call_clock_;          // the call timer's start (client thread, poll_voice)
    MemberTracker members_;         // the focused server's "Loading…" faces, for the log (client thread)
    std::string focus_want_; // who of it is in view without a name ("-" nobody, "" not said)
    std::int64_t last_profile_ms_ = 0;
    void poll_profile();
    std::string focus_guild_;       // the server on screen, sent once with the next /api/chat
    bool focus_pending_ = false;
    std::int64_t voice_since_ = 0;  // call_clock_'s last answer
    bool people_loaded_ = false, people_dirty_ = false;
    std::int64_t people_saved_ms_ = 0;
};

// Starts the bundled core if nothing answers on its port. For main(), before the display and
// fonts open: a half-updated folder whose UI cannot load must still start the core that finishes
// the swap.
void ensure_core();

} // namespace discord
