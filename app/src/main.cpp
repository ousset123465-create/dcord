// ps5-homebrew-ui - Application entry point.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Opens the display, controller and audio, then runs the shell every frame:
// read input, update, play the sounds it asked for, draw, present. Lifecycle
// markers and frame pacing are logged for hardware runs.

#include "app/shell.hpp"
#include "app/tour.hpp"
#include "audio/cues.hpp"
#include "audio/mixer.hpp"
#include "audio/music.hpp"
#include "audio/voice_note_player.hpp"
#include "core/fatal_teardown.hpp"
#include "core/frame_stats.hpp"
#include "core/input.hpp"
#include "core/save_file.hpp"
#include "core/settings.hpp"
#include "core/startup_timing.hpp"
#include "core/version.hpp"
#include "app/art.hpp"
#include "app/text_engine.hpp"
#include "discord/client.hpp"
#include "discord/sample.hpp"
#include "gfx/canvas.hpp"
#include "gfx/renderer.hpp"
#include "gfx/yuv_pass.hpp"
#include "gfx/yuv_video.hpp"
#include "../../src/video_upload.h"
#include "platform/ps5/audio_out.hpp"
#include "platform/ps5/display_egl.hpp"
#include "platform/ps5/ime.hpp"
#include "screens/emoji_picker.hpp"
#include "platform/ps5/voice_audio.hpp"
#include "platform/ps5/pad.hpp"
#include "platform/ps5/system.hpp"
#include "platform/ps5/vdec_probe.hpp"
#include "ui/fonts.hpp"

#include <cstring>
#include <GL/glcorearb.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <pthread.h>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void hui_heap_stats(std::size_t *live_bytes, std::size_t *peak_bytes,
                               std::size_t *blocks, std::size_t *failures);

namespace
{

constexpr const char *kAssets = "/app0/assets";
// Settings live in the title's own save area.
constexpr const char *kDataRoot = "/download0/hui";
// Development output (the tour's pictures and report, the log). A title's
// sandbox has no /data, so it lives in the title's own storage. While the
// title runs, a PC can *read* the folder over FTP as
// /mnt/sandbox/<TITLE_ID>_000/download0/hui/dev, but cannot write there.
constexpr const char *kDevRoot = "/download0/hui/dev";
// Requests therefore come in through the install folder, which a PC can
// write: /data/homebrew/<TITLE_ID>/dev/request.txt is /app0/dev/request.txt
// here. One line: "tour <design id|all> <token>", "quit - <token>",
// "shot <name> <token>" (the live frame to kDevRoot/<name>.bmp) or
// "press <key,key,...> <token>" (up down left right cross circle triangle
// square l1 r1 l2 r2 options, one every kPressSeconds; "key~N" holds it N frames). A request is honoured
// once per token (the last one is remembered in kDevRoot).
constexpr const char *kRequestPath = "/app0/dev/request.txt";
// How long a finished tour stays up so the PC can copy its evidence (the
// storage is unmounted when the title closes) before the app closes itself.
constexpr double kCollectSeconds = 240.0;
// Quarter of a quarter: the title's storage is small and a tour takes
// hundreds of pictures. Enough to compare layout and colour with the PC's.
constexpr int kCaptureWidth = 480;
constexpr int kCaptureHeight = 270;
// Live screenshots ("shot") are half size: enough to read the text.
constexpr int kShotWidth = 960;
constexpr int kShotHeight = 540;
constexpr double kPressSeconds = 0.35;

extern "C" int sceSystemServiceParamGetInt(int id, int *value);

// SceSystemServiceStatus: whether the app is the one on screen. On the home screen (the
// app minimised) it runs on in the background; under the PS menu it is overlaid.
struct SystemStatus
{
    std::int32_t event_count;
    bool ui_overlaid;
    bool in_background;
    bool cpu_mode7_normal;
    bool streaming;
    bool out_of_vr_area;
    std::uint8_t reserved[125];
};
extern "C" int sceSystemServiceGetStatus(SystemStatus *status);

// The console's offset from UTC (Settings > Date and Time), in minutes:
// system parameter 4 is the zone's offset, 5 is summer time (as spot5).
int console_utc_minutes()
{
    int zone = 0;
    int summer = 0;
    const int zone_rc = sceSystemServiceParamGetInt(4, &zone);
    const int summer_rc = sceSystemServiceParamGetInt(5, &summer);
    hui::sys::log("[HUI] time zone offset=%d summer=%d", zone, summer);
    return (zone_rc == 0 ? zone : 0) + (summer_rc == 0 && summer ? 60 : 0);
}

// One remote key ("press" request) as the pad would have produced it.
hui::InputFrame remote_key(const std::string &key)
{
    using namespace hui;
    static const struct
    {
        const char *name;
        Action action;
        Direction nav;
    } keys[] = {
        {"up", Action::up, Direction::up},          {"down", Action::down, Direction::down},
        {"left", Action::left, Direction::left},    {"right", Action::right, Direction::right},
        {"cross", Action::confirm, Direction::none}, {"circle", Action::back, Direction::none},
        {"triangle", Action::north, Direction::none}, {"square", Action::west, Direction::none},
        {"l1", Action::page_prev, Direction::none}, {"r1", Action::page_next, Direction::none},
        {"l2", Action::jump_prev, Direction::none}, {"r2", Action::jump_next, Direction::none},
        {"options", Action::menu, Direction::none},
        {"l3", Action::l3, Direction::none},         {"r3", Action::r3, Direction::none},
    };
    InputFrame input;
    input.connected = true;
    for (const auto &k : keys)
        if (key == k.name)
        {
            input.pressed = action_bit(k.action);
            input.held = input.pressed;
            input.nav = k.nav;
        }
    return input;
}

void log_heap(std::uint64_t frames)
{
    std::size_t live = 0;
    std::size_t peak = 0;
    std::size_t blocks = 0;
    std::size_t failures = 0;
    hui_heap_stats(&live, &peak, &blocks, &failures);
    hui::sys::log("[HUI] heap frames=%llu live=%zu peak=%zu blocks=%zu failures=%zu",
                  static_cast<unsigned long long>(frames), live, peak, blocks, failures);
}

// Opens at *resolution (an index into Settings::kResolutions), falling back
// to 1080p; *resolution reports the mode that opened.
bool open_display(hui::ps5::Display &display, int *resolution)
{
    using hui::Settings;
    const Settings::Resolution &mode = Settings::kResolutions[*resolution];
    if (display.open(mode.width, mode.height))
    {
        hui::sys::log("[HUI] display mode %s %dx%d", mode.label, display.width(), display.height());
        return true;
    }
    if (*resolution == 0)
        return false;
    hui::sys::log("[HUI] display mode %s failed, using 1080p", mode.label);
    *resolution = 0;
    return display.open(Settings::kResolutions[0].width, Settings::kResolutions[0].height);
}

bool load_font(hui::gfx::Renderer &renderer, const char *name, hui::gfx::Font *font,
               hui::ui::FontRef *ref)
{
    std::string data;
    const std::string path = std::string(kAssets) + "/fonts/" + name;
    if (!hui::save::read_file(path, &data) || !font->load(data))
    {
        hui::sys::log("[HUI] font %s failed: %s", name, font->error().c_str());
        return false;
    }
    ref->font = font;
    ref->texture = renderer.batch().create_font_texture(*font);
    return true;
}

// The frame as drawn, bottom row first, as a 24-bit BMP (tour pictures).
bool save_picture(const std::string &path, int width, int height)
{
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    const std::uint32_t row = (static_cast<std::uint32_t>(width) * 3 + 3) & ~3u;
    const std::uint32_t size = 54 + row * static_cast<std::uint32_t>(height);
    unsigned char header[54] = {'B', 'M'};
    const auto put = [&](int at, std::uint32_t value)
    {
        for (int i = 0; i < 4; ++i)
            header[at + i] = static_cast<unsigned char>(value >> (8 * i));
    };
    put(2, size);
    put(10, 54);
    put(14, 40);
    put(18, static_cast<std::uint32_t>(width));
    put(22, static_cast<std::uint32_t>(height));
    header[26] = 1;
    header[28] = 24;
    put(34, size - 54);
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr)
        return false;
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
    std::vector<unsigned char> line(row);
    for (int y = 0; ok && y < height; ++y)
    {
        const unsigned char *in = pixels.data() + static_cast<std::size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x)
        {
            line[static_cast<std::size_t>(x) * 3 + 0] = in[x * 4 + 2];
            line[static_cast<std::size_t>(x) * 3 + 1] = in[x * 4 + 1];
            line[static_cast<std::size_t>(x) * 3 + 2] = in[x * 4 + 0];
        }
        ok = std::fwrite(line.data(), 1, line.size(), file) == line.size();
    }
    return std::fclose(file) == 0 && ok;
}

// The fatal teardown's steps in this process (core/fatal_teardown.hpp; deliverables-29, change 2).
struct TeardownContext
{
    hui::ps5::Pad *pad;
    hui::ps5::VoiceAudio *voice;
    hui::ps5::AudioOut *out;
    discord::Client *client;
};

void teardown_release_controller(void *context, bool quiet)
{
    // The app holds no controller focus and never takes the PS button: only its own pad handle.
    // From a watchdog the screen thread may be inside scePadRead with that handle, so it is left
    // to the exit (which closes it). The overlay panel is the core's, and the core keeps running.
    if (!quiet)
    {
        hui::sys::log("[HUI] teardown: pad handle left to the exit (the screen thread may be using it)");
        return;
    }
    static_cast<TeardownContext *>(context)->pad->close();
    hui::sys::log("[HUI] teardown: pad closed");
}

void teardown_restore_input(void *, bool)
{
    hui::sys::log("[HUI] teardown: no system input events to restore (the app never suspends them; the "
                  "overlay in ShellUI resumes its own when its panel closes)");
}

void teardown_unmute_output(void *, bool)
{
    hui::sys::log("[HUI] teardown: system audio not muted by the app (the TV mute belongs to the core, "
                  "which undoes it on every exit of its own)");
}

void teardown_close_audio(void *context, bool)
{
    // Both stop through an atomic flag and a join of their own threads; safe from any thread,
    // and a second stop does nothing.
    TeardownContext &c = *static_cast<TeardownContext *>(context);
    c.voice->stop(); // the mic and the core's audio socket
    c.out->stop();   // the app's output port
    hui::sys::log("[HUI] teardown: mic, voice link and audio output closed");
}

void teardown_leave_voice(void *context, bool)
{
    const int status = static_cast<TeardownContext *>(context)->client->leave_voice_now(3000);
    hui::sys::log("[HUI] teardown: leave voice answered %d", status);
}

void teardown_exit(void *, bool)
{
    hui::sys::exit_failed();
}

// The screen thread's watchdog: 60 s of time in front without a presented frame (ticks of 1 s;
// the background, a system menu over the app, and a suspended title do not count).
hui::fatal::StallClock g_screen_clock{60000, 1000};

void *screen_watchdog(void *)
{
    for (;;)
    {
        hui::sys::sleep_us(1000000);
        SystemStatus status{};
        const bool front =
            sceSystemServiceGetStatus(&status) == 0 && !status.in_background && !status.ui_overlaid;
        if (g_screen_clock.check(static_cast<std::uint64_t>(hui::sys::monotonic_us() / 1000), front))
        {
            hui::sys::log("[HUI] watchdog: no frame for %llu ms in front",
                          static_cast<unsigned long long>(g_screen_clock.stalled_ms()));
            hui::sys::fatal("screen thread stopped (watchdog)");
        }
    }
    return nullptr;
}

} // namespace

int main()
{
    using namespace hui;
    sys::log("[HUI] entry");
    StartupTiming startup(sys::monotonic_us()); // logged once, at the first presented frame
    sys::log("[HUI] storage dir=%d", save::ensure_directory(kDataRoot) ? 1 : 0);
    screens::EmojiPicker::set_store(std::string(kDataRoot) + "/emoji-recent.txt");

    // First, before anything that can fail: a half-updated folder must still start the core
    // that finishes the swap (or rolls it back).
    discord::ensure_core();
    startup.mark("core-probe", sys::monotonic_us());

    // The display opens at the saved resolution (1080p if that fails).
    const Settings saved = app::Shell::load_settings(kDataRoot);
    int resolution = ps5::Display::supports_display_modes() ? saved.resolution : 0;
    ps5::Display display;
    if (!open_display(display, &resolution))
    {
        sys::log("[HUI] fatal: display open failed");
        sys::quit(); // ends this launch, so a broken build counts as a failed one
    }

    startup.mark("display", sys::monotonic_us());
    gfx::Renderer renderer;
    gfx::Font regular;
    gfx::Font semibold;
    gfx::Font display_font;
    gfx::Font mono;
    gfx::Font pixel;
    gfx::Font hand;
    ui::Fonts fonts;
    if (!renderer.init() ||
        !load_font(renderer, "nunito-sans-regular.huifont", &regular, &fonts.regular) ||
        !load_font(renderer, "nunito-sans-bold.huifont", &semibold, &fonts.semibold) ||
        !load_font(renderer, "nunito-sans-extrabold.huifont", &display_font, &fonts.display) ||
        !load_font(renderer, "dejavu-sans-mono.huifont", &mono, &fonts.mono) ||
        !load_font(renderer, "press-start-2p.huifont", &pixel, &fonts.pixel) ||
        !load_font(renderer, "patrick-hand.huifont", &hand, &fonts.hand))
    {
        sys::log("[HUI] fatal: renderer init failed");
        sys::quit();
    }
    startup.mark("renderer+baked-fonts", sys::monotonic_us());
    gfx::Shaper shaper;
    app::attach_text_engine(shaper, renderer, std::string(kAssets) + "/fonts",
                            {&regular, &semibold, &display_font, &mono, &pixel, &hand});
    startup.mark("fallback-fonts", sys::monotonic_us());
    app::ArtSet art = app::load_art(renderer, std::string(kAssets) + "/art");
    startup.mark("art", sys::monotonic_us());
    // The account comes from the core payload over loopback (discord::Client);
    // a sample account stands in only for the scripted tour run.
    discord::Snapshot snapshot;
    discord::Client client;
    const int utc_offset = console_utc_minutes();
    // Discord images: asked for while drawing, downloaded by the client, uploaded here.
    // Big ones are forgotten when their screen closes (art.forget); past kTextureBudget the
    // least recently drawn go (evict_textures), and a failed one is asked for again after 10 s.
    struct RemoteTexture
    {
        app::ArtSet::Remote art; // texture 0: on its way or failed
        std::int64_t used_us = 0, failed_us = 0;
        std::size_t bytes = 0;
    };
    std::unordered_map<std::string, RemoteTexture> remote_textures;
    std::size_t texture_bytes = 0;
    art.remote = [&](const std::string &url) -> app::ArtSet::Remote {
        const std::int64_t now = sys::monotonic_us();
        const auto found = remote_textures.find(url);
        if (found == remote_textures.end())
        {
            // An avatar or icon a past launch fetched: decoded from disk now, so the first
            // frame that asks for it already shows it. A new avatar is a new URL (its hash),
            // so this never shows a stale one; anything not on disk is downloaded as before.
            discord::Image cached;
            if (client.cached_image(url, cached))
            {
                RemoteTexture t{{renderer.batch().create_texture(cached.w, cached.h, cached.rgba.data()), cached.w,
                                 cached.h},
                                now};
                t.bytes = static_cast<std::size_t>(cached.w) * cached.h * 4;
                texture_bytes += t.bytes;
                return remote_textures.emplace(url, t).first->second.art;
            }
            remote_textures.emplace(url, RemoteTexture{{}, now});
            client.want_image(url);
            return {};
        }
        RemoteTexture &t = found->second;
        t.used_us = now;
        if (!t.art.texture && t.failed_us && now - t.failed_us > 10000000) // one more try
        {
            t.failed_us = 0;
            client.want_image(url);
        }
        return t.art;
    };
    const auto drop_texture = [&](std::unordered_map<std::string, RemoteTexture>::iterator it) {
        if (it->second.art.texture)
            renderer.batch().destroy_texture(it->second.art.texture);
        texture_bytes -= it->second.bytes;
        return remote_textures.erase(it); // one still on its way is dropped when it lands
    };
    art.forget = [&](const std::string &url) {
        if (const auto found = remote_textures.find(url); found != remote_textures.end())
            drop_texture(found);
    };
    // Avatars and emoji are small, but a long session on busy servers adds them up, and a
    // GIF sticker's sheet is megabytes: keep the most recently drawn within the budget. One
    // drawn in the last two seconds is on screen and stays.
    constexpr std::size_t kTextureBudget = 256u << 20;
    const auto evict_textures = [&] {
        const std::int64_t recent = sys::monotonic_us() - 2000000;
        while (texture_bytes > kTextureBudget)
        {
            auto oldest = remote_textures.end();
            for (auto it = remote_textures.begin(); it != remote_textures.end(); ++it)
                if (it->second.bytes && it->second.used_us < recent &&
                    (oldest == remote_textures.end() || it->second.used_us < oldest->second.used_us))
                    oldest = it;
            if (oldest == remote_textures.end())
                return;
            drop_texture(oldest);
        }
    };

    // The watched camera (Client::watch_video): two textures of the frame's size, the newest
    // frame uploaded into the one not drawn last (so an upload never rewrites a texture a frame
    // in flight may still read), both freed when nobody is watched.
    struct VideoTextures
    {
        std::uint32_t tex[2] = {0, 0};
        int front = 0, w = 0, h = 0;
        std::uint64_t seq = 0;
        unsigned src_w = 0, src_h = 0;
        bool live = false; // a tile's: frames are coming (else it is the last picture)
    } video_tex;
    discord::Client::VideoFrame video_frame;
    // prefs video_yuv_shader (deliverables-34): the planes of the newest NV12 frames, one pair per
    // texture of video_tex (the pass writes video_tex.tex[front] from planes[front]). Empty at pref 0.
    gfx::YuvPass yuv_pass;
    int yuv_probed = -1; // -1: the GL probe has not run (it runs the first time the pref is on)
    gfx::YuvPass::Planes video_planes[2];
    const auto drop_video = [&] {
        for (std::uint32_t &t : video_tex.tex)
            if (t)
                renderer.batch().destroy_texture(t), t = 0;
        video_tex = VideoTextures{};
        for (gfx::YuvPass::Planes &p : video_planes)
            yuv_pass.release(p);
    };
    // prefs video_hwdec: frames the hardware decoder made, measured where they reach a texture (the
    // upload call, and the latency from the core's forward of the unit). hw_test_tex holds the
    // synthetic stream's frames (video_hwdec_synth): uploaded, never drawn.
    // video_yuv_shader: upload_us is the planes' upload plus the conversion pass (planes_us + pass_us);
    // prep_us the client's CPU work per frame (the RGBA conversion, or the NV12 pack); ui_frame_us the
    // UI loop's frame times in the window.
    struct HwUploads
    {
        std::int64_t window_us = 0;
        unsigned frames = 0, synthetic = 0, yuv = 0;
        std::vector<std::uint64_t> upload_us, latency_us, planes_us, pass_us, prep_us, ui_frame_us;
    } hw_up;
    std::uint32_t hw_test_tex = 0;
    int hw_test_w = 0, hw_test_h = 0;
    discord::Client::VideoFrame hw_test_frame;
    const auto hw_uploaded = [&](const discord::Client::VideoFrame &f, std::int64_t t0, std::int64_t t1, bool synthetic) {
        hw_up.frames++;
        hw_up.synthetic += synthetic ? 1u : 0u;
        hw_up.yuv += f.yuv ? 1u : 0u;
        hw_up.prep_us.push_back(f.prep_us);
        hw_up.upload_us.push_back(static_cast<std::uint64_t>(t1 - t0));
        if (f.core_at_us && static_cast<std::uint64_t>(t1) > f.core_at_us)
            hw_up.latency_us.push_back(static_cast<std::uint64_t>(t1) - f.core_at_us);
        if (!hw_up.window_us)
            hw_up.window_us = t1;
        if (t1 - hw_up.window_us < 2000000)
            return;
        auto at = [](std::vector<std::uint64_t> v, unsigned p) -> double {
            if (v.empty())
                return 0.0;
            std::sort(v.begin(), v.end());
            return static_cast<double>(v[std::min<std::size_t>(v.size() - 1, v.size() * p / 100)]);
        };
        const double secs = static_cast<double>(t1 - hw_up.window_us) / 1e6;
        sys::log("[HWDEC] texture frames=%u (synthetic %u) fps=%.1f %dx%d upload_us med=%.0f max=%.0f "
                 "latency_ms(core forward->texture) min=%.1f med=%.1f p95=%.1f max=%.1f",
                 hw_up.frames, hw_up.synthetic, hw_up.frames / secs, f.width, f.height, at(hw_up.upload_us, 50),
                 at(hw_up.upload_us, 100), at(hw_up.latency_us, 0) / 1000.0, at(hw_up.latency_us, 50) / 1000.0,
                 at(hw_up.latency_us, 95) / 1000.0, at(hw_up.latency_us, 100) / 1000.0);
        // deliverables-34: the cost per frame in both modes (yuv=0 today's path, yuv=N the GPU conversion).
        sys::log("[HWDEC] cost yuv=%u/%u prep_us med=%.0f max=%.0f upload_us med=%.0f p95=%.0f planes_us med=%.0f "
                 "pass_us med=%.0f total_us med=%.0f ui_frame_ms med=%.2f p95=%.2f max=%.2f ui_fps=%.1f",
                 hw_up.yuv, hw_up.frames, at(hw_up.prep_us, 50), at(hw_up.prep_us, 100), at(hw_up.upload_us, 50),
                 at(hw_up.upload_us, 95), at(hw_up.planes_us, 50), at(hw_up.pass_us, 50),
                 at(hw_up.prep_us, 50) + at(hw_up.upload_us, 50), at(hw_up.ui_frame_us, 50) / 1000.0,
                 at(hw_up.ui_frame_us, 95) / 1000.0, at(hw_up.ui_frame_us, 100) / 1000.0,
                 hw_up.ui_frame_us.empty() ? 0.0 : hw_up.ui_frame_us.size() / secs);
        hw_up = HwUploads{};
    };
    // prefs video_yuv_shader: a packed NV12 frame into tex[front ^ 1] (two RGBA8 textures, as today's
    // path, so a frame in flight never has its texture rewritten): its planes into planes[front], then
    // the pass. A failing upload or pass converts that frame on the CPU (today's conversion, into the
    // same texture) and turns the GPU conversion off for this launch. Some frames are read back and
    // compared with the CPU's conversion of the same bytes: the [YUV] check lines.
    unsigned yuv_frames_done = 0;
    const auto yuv_frame_ok = [](const discord::Client::VideoFrame &f) {
        return f.width > 0 && f.height > 0 &&
               f.nv12.size() == gfx::yuv::packed_size(static_cast<unsigned>(f.width), static_cast<unsigned>(f.height));
    };
    const auto yuv_into = [&](const discord::Client::VideoFrame &f, std::uint32_t (&tex)[2], int &front, int &tw, int &th,
                              gfx::YuvPass::Planes (&planes)[2]) {
        const unsigned w = static_cast<unsigned>(f.width), h = static_cast<unsigned>(f.height);
        if (f.width != tw || f.height != th || !tex[0])
        {
            for (std::uint32_t &t : tex)
            {
                if (t)
                    renderer.batch().destroy_texture(t);
                t = renderer.batch().create_texture(f.width, f.height, nullptr);
            }
            for (gfx::YuvPass::Planes &p : planes)
                yuv_pass.release(p);
            tw = f.width;
            th = f.height;
        }
        else
            front ^= 1;
        const std::int64_t a = sys::monotonic_us();
        GLenum e = yuv_pass.upload(planes[front], f.nv12.data(), f.width, f.height);
        const std::int64_t b = sys::monotonic_us();
        if (e == GL_NO_ERROR)
            e = yuv_pass.convert(planes[front], tex[front]);
        const std::int64_t c = sys::monotonic_us();
        hw_up.planes_us.push_back(static_cast<std::uint64_t>(b - a));
        hw_up.pass_us.push_back(static_cast<std::uint64_t>(c - b));
        if (e != GL_NO_ERROR)
        {
            sys::log("[YUV] frame %ux%u: GL error 0x%04x, converting on the CPU; GPU conversion off for this launch", w, h,
                     e);
            client.set_yuv_supported(false);
            std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4);
            vframe_nv12_to_rgba(f.nv12.data(), w, f.nv12.data() + gfx::yuv::packed_uv_offset(w, h),
                                2 * gfx::yuv::chroma_width(w), w, h, rgba.data());
            renderer.batch().update_texture(tex[front], f.width, f.height, rgba.data());
            return;
        }
        ++yuv_frames_done;
        if (yuv_frames_done <= 3 || yuv_frames_done % 150 == 0)
        {
            // The colour check: the GPU's pixels against today's CPU conversion of the same NV12 bytes.
            std::vector<std::uint8_t> gpu, cpu(static_cast<std::size_t>(w) * h * 4);
            const std::int64_t r0 = sys::monotonic_us();
            const bool read = yuv_pass.read_back(tex[front], f.width, f.height, gpu);
            const std::int64_t r1 = sys::monotonic_us();
            vframe_nv12_to_rgba(f.nv12.data(), w, f.nv12.data() + gfx::yuv::packed_uv_offset(w, h),
                                2 * gfx::yuv::chroma_width(w), w, h, cpu.data());
            const gfx::yuv::Diff d = read ? gfx::yuv::compare(gpu.data(), cpu.data(), static_cast<std::size_t>(w) * h)
                                          : gfx::yuv::Diff{};
            sys::log("[YUV] check frame=%u %ux%u read=%d differing_bytes=%zu differing_pixels=%zu max_diff=%d first=%ld "
                     "gpu_fnv=%016llx cpu_fnv=%016llx nv12_fnv=%016llx readback_us=%lld",
                     yuv_frames_done, w, h, read ? 1 : 0, d.bytes, d.pixels, d.max, d.first,
                     static_cast<unsigned long long>(read ? gfx::yuv::fnv1a(gpu.data(), gpu.size()) : 0),
                     static_cast<unsigned long long>(gfx::yuv::fnv1a(cpu.data(), cpu.size())),
                     static_cast<unsigned long long>(gfx::yuv::fnv1a(f.nv12.data(), f.nv12.size())),
                     static_cast<long long>(r1 - r0));
        }
    };
    struct
    {
        std::uint32_t tex[2] = {0, 0};
        int front = 0, w = 0, h = 0;
        gfx::YuvPass::Planes planes[2];
    } hw_test_yuv; // the synthetic stream's frames at video_yuv_shader 1 (uploaded, never drawn)
    // Live camera tiles (src/video_policy.h): two textures per tile like the viewer (an upload
    // never rewrites the one a frame in flight may read), freed when the tile goes.
    std::map<std::string, VideoTextures> thumb_tex;
    // Tile pictures waiting for their upload (src/video_upload.h): only the newest per tile, uploaded
    // while the frame's tile budget lasts (VUP_BUDGET_US, less what the watched stream's upload took).
    struct ThumbPending
    {
        discord::Client::VideoFrame f;
        vup_item it{};
    };
    std::map<std::string, ThumbPending> thumb_pending;
    vup_cost vup;
    vup_cost_init(&vup);
    struct
    {
        std::int64_t window_us = 0;
        unsigned frames = 0, uploads = 0, coalesced = 0, deferred = 0, over = 0;
        std::uint64_t max_us = 0, watch_max_us = 0;
    } vup_log;
    startup.mark("client-setup", sys::monotonic_us());
    ps5::Pad pad;
    pad.open();
    InputTracker tracker;
    ps5::Ime ime;
    art.keyboard_open = [&](const std::string &title, const std::string &initial) {
        return ime.open(pad.user(), title, initial);
    };
    art.keyboard_poll = [&](std::string &out) {
        switch (ime.poll())
        {
        case ps5::Ime::State::done:
            out = ime.text();
            return 1;
        case ps5::Ime::State::cancelled:
            return 2;
        default:
            return 0;
        }
    };
    audio::Mixer mixer;
    // The music stream attaches to the mixer before the audio thread starts.
    audio::MusicPlayer music;
    const int tracks = music.init(mixer, std::string(kAssets) + "/audio/music",
                                  static_cast<std::uint64_t>(sys::monotonic_us()));
    sys::log("[HUI] music songs=%d", tracks);
    // Voice audio: the mic and the core's audio socket. Its playback is a
    // voice ring on the mixer, attached before the audio thread starts.
    ps5::VoiceAudio voice_audio;
    voice_audio.start(pad.user());
    mixer.attach_voice(&voice_audio.playback());
    // Voice messages: the mic records here (voice_audio), the client uploads, and a received one
    // plays on the mixer's second stream deck (the first is the music), attached before the
    // audio thread starts.
    audio::StreamRing note_ring{1u << 15};
    audio::VoiceNotePlayer note_player;
    mixer.attach_stream(1, &note_ring);
    mixer.set_stream_gain(1, 1.0f, 0.0f);
    ps5::AudioOut audio_out;
    audio_out.start(mixer);
    audio::SoundBank sounds;
    const auto bank = sounds.load(std::string(kAssets) + "/audio/sfx");
    sys::log("[HUI] sounds files=%d rejected=%d", bank.files, bank.rejected);
    for (const std::string &error : bank.errors)
        sys::log("[HUI] sound rejected %s", error.c_str());

    const std::function<void(const discord::Request &)> submit = [&client, &voice_audio](const discord::Request &r) {
        if (r.kind == discord::Request::Kind::mic_test) // stays in this process: no core, no channel
        {
            if (r.on)
                voice_audio.ask_mic_test(sys::monotonic_us(), client.front());
            else
                voice_audio.stop_mic_test();
            return;
        }
        if (r.kind == discord::Request::Kind::voice_note_start)
        {
            voice_audio.start_recording();
            return;
        }
        if (r.kind == discord::Request::Kind::voice_note_cancel)
        {
            voice_audio.stop_recording();
            return;
        }
        if (r.kind == discord::Request::Kind::voice_note_send)
        {
            discord::Request send = r;
            send.pcm = std::make_shared<const std::vector<std::int16_t>>(voice_audio.stop_recording());
            sys::log("[HUI] voice message recorded: %zu samples", send.pcm->size());
            client.submit(send);
            return;
        }
        client.submit(r);
    };
    app::Shell shell(fonts, snapshot, art, submit, kDataRoot, renderer.glass_texture());
    startup.mark("audio+sounds", sys::monotonic_us());
    // Avatars and the people last seen, kept across launches (a crash and relaunch included).
    const std::string avatar_dir = std::string(kDataRoot) + "/avatars";
    if (save::ensure_directory(avatar_dir))
        client.set_cache_dir(avatar_dir);
    // prefs video_hwdec (default 1, feature/hwdecode-live): the hardware decoder the client uses when its
    // startup probe is sound (on the decode thread, after the GPU runtime exists; the client, declared after
    // the display and renderer, tears every decoder down before them).
    client.set_hw_backend_factory(&ps5::make_hw_backend);
    client.start();
    // Debug pref vdec_probe (default 0): the videodec2 stage-1 probe, once, on a thread of its own.
    ps5::vdec_probe_start_if_enabled();
    const std::string version = read_content_version("/app0/sce_sys/param.json");
    shell.set_version(version);
    sys::log("[HUI] version %s designs=%zu", version.empty() ? "unknown" : version.c_str(),
             shell.concept_count());

    // A tour request turns this launch into an unattended validation run:
    // every design is shown with scripted input, pictures and a report are
    // written to kDevRoot, and the app closes itself a while later.
    std::unique_ptr<app::Tour> tour;
    save::ensure_directory(kDevRoot);
    const std::string handled_path = std::string(kDevRoot) + "/handled.txt";
    const std::string report_path = std::string(kDevRoot) + "/tour/report.txt";
    bool quit_requested = false;
    std::string shot_name;               // a live screenshot is due
    std::deque<std::string> remote_keys; // "press" keys still to play
    double remote_wait = 0.0;
    int remote_hold = 0;         // frames the held remote key stays down
    bool remote_fast = false;    // "press fast,...": 0.1 s apart (bursts, for rate-limit tests)
    std::string remote_hold_key;
    std::string remote_typed; // "type" text, as a hardware keyboard would give it
    const auto poll_request = [&]()
    {
        std::string request;
        if (!save::read_file(kRequestPath, &request, 1024))
            return;
        char verb[16] = {};
        char argument[768] = {};
        char token[64] = {};
        if (std::sscanf(request.c_str(), "%15s %767s %63s", verb, argument, token) != 3)
            return;
        std::string handled;
        save::read_file(handled_path, &handled, 128);
        if (handled == token)
            return; // this request was honoured by an earlier launch (or frame)
        save::write_atomic(handled_path, token);
        if (std::strcmp(verb, "quit") == 0)
        {
            quit_requested = true;
        }
        else if (std::strcmp(verb, "notice") == 0)
        {
            std::string text = argument;
            std::replace(text.begin(), text.end(), '_', ' ');
            client.test_notice(text);
        }
        else if (std::strcmp(verb, "type") == 0)
        {
            // _ space, | Enter, < Backspace: the request line has no spaces.
            for (const char c : std::string(argument))
                remote_typed += c == '_' ? ' ' : c == '|' ? '\n' : c == '<' ? '\b' : c;
        }
        else if (std::strcmp(verb, "shot") == 0)
        {
            shot_name = argument;
        }
        else if (std::strcmp(verb, "press") == 0)
        {
            std::string keys = argument;
            for (std::size_t at = 0; at <= keys.size();)
            {
                const std::size_t comma = std::min(keys.find(',', at), keys.size());
                remote_keys.push_back(keys.substr(at, comma - at));
                at = comma + 1;
            }
            remote_fast = !remote_keys.empty() && remote_keys.front() == "fast";
            if (remote_fast)
                remote_keys.pop_front();
            sys::log("[HUI] press %s", argument);
        }
        else if (std::strcmp(verb, "tour") == 0 && !tour)
        {
            save::ensure_directory(std::string(kDevRoot) + "/tour");
            std::remove(report_path.c_str()); // a new report must not be taken for an old one
            const bool all = std::strcmp(argument, "all") == 0;
            tour = std::make_unique<app::Tour>(shell, all ? std::string() : std::string(argument));
            snapshot = discord::sample_snapshot();
            sys::log("[HUI] tour requested: %s token=%s", argument, token);
        }
    };
    poll_request();
    double collect_wait = -1.0; // seconds a finished tour has waited to be collected

    std::int64_t previous = sys::monotonic_us();
    std::uint64_t frames = 0;
    FrameStats stats;
    // The FPS readout averages over half a second so the number is readable.
    double fps_seconds = 0.0;
    int fps_frames = 0;
    PadSample samples[64];
    gfx::Canvas capture;
    std::int64_t last_frame_start = sys::monotonic_us();
    // From here a fatal error on this thread, or this thread stopping, ends in the teardown
    // instead of a frozen title.
    TeardownContext teardown_context{&pad, &voice_audio, &audio_out, &client};
    {
        fatal::Teardown &teardown = sys::teardown();
        teardown.set_log([](const char *line) { sys::log("[HUI] %s", line); });
        teardown.set(fatal::release_controller, teardown_release_controller, &teardown_context);
        teardown.set(fatal::restore_input, teardown_restore_input, nullptr);
        teardown.set(fatal::unmute_output, teardown_unmute_output, nullptr);
        teardown.set(fatal::close_audio, teardown_close_audio, &teardown_context);
        teardown.set(fatal::leave_voice, teardown_leave_voice, &teardown_context);
        teardown.set(fatal::exit_process, teardown_exit, nullptr);
        teardown.set_screen_thread(pthread_self());
        pthread_t watchdog;
        if (pthread_create(&watchdog, nullptr, screen_watchdog, nullptr) == 0)
            pthread_detach(watchdog);
        else
            sys::log("[HUI] watchdog: thread not started");
    }
    for (;;)
    {
        const std::int64_t now = sys::monotonic_us();
        // Animation time is start-to-start (one full frame), not the gap
        // between the previous swap returning and this frame beginning.
        float dt = frames == 0 ? 1.0f / 60.0f : static_cast<float>(now - last_frame_start) / 1e6f;
        last_frame_start = now;
        if (dt > 0.05f)
            dt = 0.05f; // a hitch must not teleport the animations
        const std::size_t count = pad.read(samples);
        InputFrame input = tracker.update(std::span<const PadSample>(samples, count),
                                          static_cast<std::uint64_t>(now));
        if (!remote_typed.empty())
        {
            // One key a frame, as typing would arrive.
            input.typed += remote_typed.front();
            if (remote_typed.front() == '\n')
                input.pressed |= action_bit(Action::confirm);
            remote_typed.erase(remote_typed.begin());
        }
        if (tour)
            input = tour->step(dt);
        else if (remote_hold > 0)
        {
            // "key~N": the key stays down for N frames after its press.
            input = remote_key(remote_hold_key);
            input.pressed = 0;
            input.nav = Direction::none;
            --remote_hold;
        }
        else if (!remote_keys.empty() && (remote_wait += dt) >= (remote_fast ? 0.1 : kPressSeconds))
        {
            std::string key = remote_keys.front();
            remote_keys.pop_front();
            if (const std::size_t tilde = key.find('~'); tilde != std::string::npos)
            {
                remote_hold = std::atoi(key.c_str() + tilde + 1);
                key.resize(tilde);
                remote_hold_key = key;
            }
            input = remote_key(key);
            remote_wait = 0.0;
        }

        if (!tour) // the tour runs on the sample account
        {
            // In front or not: the core shows the PS5's alert instead of our banner when not.
            if (frames % 30 == 0)
            {
                SystemStatus status{};
                if (sceSystemServiceGetStatus(&status) == 0)
                {
                    const bool front = !status.in_background && !status.ui_overlaid;
                    if (front != client.front())
                        sys::log("[HUI] in front %d (background %d, overlaid %d)", front, status.in_background,
                                 status.ui_overlaid);
                    client.set_front(front);
                }
            }
            client.take(snapshot);
            // The mic is open while connected and neither muted nor deafened (deafen mutes too,
            // as in Discord); playback while not deafened.
            const bool linked = snapshot.voice.state == discord::VoiceState::connected;
            const bool hearing = !snapshot.voice.deafened;
            voice_audio.set_wanted(linked, linked && hearing && !snapshot.voice.muted && !snapshot.voice.system_mute, linked && hearing);
            snapshot.voice.mic_level = voice_audio.mic_level();
            snapshot.mic_test = voice_audio.mic_test_level(sys::monotonic_us(), client.front());
        }
        for (discord::Client::Audio &a : client.take_audio())
        {
            if (a.pcm.empty() || a.url == note_player.playing())
                note_player.stop();
            else
                note_player.play(std::move(a.url), std::move(a.pcm));
        }
        note_player.pump(note_ring);
        snapshot.note_playing = note_player.playing();
        // prefs video_yuv_shader: the GL probe once, the first time the pref is on (never at 0).
        if (yuv_probed < 0 && client.yuv_wanted() > 0)
        {
            const gfx::YuvPass::ProbeResult probe = yuv_pass.probe();
            yuv_probed = probe.r8 && probe.rg8 && probe.pass_ok ? 1 : 0;
            client.set_yuv_supported(yuv_probed == 1);
        }
        std::int64_t watch_upload_us = 0; // the watched stream's upload this frame
        {
            std::string watched;
            const discord::VideoViewer::State vs = client.video_state(watched);
            if (vs == discord::VideoViewer::State::idle)
            {
                if (video_tex.tex[0])
                    drop_video();
            }
            else if (client.take_video_frame(video_frame) && video_frame.width > 0 &&
                     (video_frame.yuv ? yuv_frame_ok(video_frame)
                                      : video_frame.rgba.size() >=
                                            static_cast<std::size_t>(video_frame.width) * video_frame.height * 4))
            {
                const std::int64_t up0 = sys::monotonic_us();
                if (video_frame.yuv) // prefs video_yuv_shader: planes + the GPU pass into the same two textures
                    yuv_into(video_frame, video_tex.tex, video_tex.front, video_tex.w, video_tex.h, video_planes);
                else if (video_frame.width != video_tex.w || video_frame.height != video_tex.h || !video_tex.tex[0])
                {
                    drop_video();
                    for (std::uint32_t &t : video_tex.tex)
                        t = renderer.batch().create_texture(video_frame.width, video_frame.height, video_frame.rgba.data());
                    video_tex.w = video_frame.width;
                    video_tex.h = video_frame.height;
                }
                else
                {
                    video_tex.front ^= 1;
                    renderer.batch().update_texture(video_tex.tex[video_tex.front], video_frame.width, video_frame.height,
                                                    video_frame.rgba.data());
                }
                video_tex.seq = video_frame.seq;
                video_tex.src_w = video_frame.src_width;
                video_tex.src_h = video_frame.src_height;
                const std::int64_t up1 = sys::monotonic_us();
                watch_upload_us = up1 - up0; // the tiles' budget this frame is what is left (video_upload.h)
                if (video_frame.hw)
                    hw_uploaded(video_frame, up0, up1, false);
            }
            snapshot.video.user_id = watched;
            snapshot.video.state = static_cast<int>(vs);
            snapshot.video.texture = video_tex.tex[video_tex.front];
            snapshot.video.width = video_tex.w;
            snapshot.video.height = video_tex.h;
            snapshot.video.seq = video_tex.seq;
            snapshot.video.src_width = video_tex.src_w;
            snapshot.video.src_height = video_tex.src_h;
        }
        // prefs video_hwdec_synth (debug): the synthetic stream's newest frame into its own texture.
        if (client.take_hw_test_frame(hw_test_frame) && hw_test_frame.width > 0 &&
            (hw_test_frame.yuv ? yuv_frame_ok(hw_test_frame)
                               : hw_test_frame.rgba.size() >=
                                     static_cast<std::size_t>(hw_test_frame.width) * hw_test_frame.height * 4))
        {
            const std::int64_t up0 = sys::monotonic_us();
            if (hw_test_frame.yuv) // prefs video_yuv_shader: planes + the GPU pass
                yuv_into(hw_test_frame, hw_test_yuv.tex, hw_test_yuv.front, hw_test_yuv.w, hw_test_yuv.h,
                         hw_test_yuv.planes);
            else if (!hw_test_tex || hw_test_frame.width != hw_test_w || hw_test_frame.height != hw_test_h)
            {
                if (hw_test_tex)
                    renderer.batch().destroy_texture(hw_test_tex);
                hw_test_tex = renderer.batch().create_texture(hw_test_frame.width, hw_test_frame.height,
                                                              hw_test_frame.rgba.data());
                hw_test_w = hw_test_frame.width;
                hw_test_h = hw_test_frame.height;
            }
            else
                renderer.batch().update_texture(hw_test_tex, hw_test_frame.width, hw_test_frame.height,
                                                hw_test_frame.rgba.data());
            hw_uploaded(hw_test_frame, up0, sys::monotonic_us(), true);
        }
        {
            // Tile pictures (src/video_upload.h): a newer picture replaces one still waiting; this frame
            // uploads only what fits its tile budget, the longest waiting first, so a frame never
            // carries every tile's 12.5 ms upload at once and no tile starves another.
            for (discord::Client::VideoFrame &f : client.take_thumb_frames())
            {
                if (f.width <= 0 || f.rgba.size() < static_cast<std::size_t>(f.width) * f.height * 4)
                    continue;
                ThumbPending &p = thumb_pending[f.user_id];
                vup_log.coalesced += p.it.pending ? 1u : 0u;
                vup_arrive(&p.it, static_cast<std::uint32_t>(f.width) * static_cast<std::uint32_t>(f.height) * 4u, 0);
                p.f = std::move(f);
            }
            {
                std::string keys[VUP_MAX];
                vup_item items[VUP_MAX];
                int n = 0;
                for (auto &kv : thumb_pending)
                    if (kv.second.it.pending && n < VUP_MAX)
                        keys[n] = kv.first, items[n++] = kv.second.it;
                const double budget = watch_upload_us >= static_cast<std::int64_t>(VUP_BUDGET_US)
                                          ? 0.0
                                          : static_cast<double>(VUP_BUDGET_US) - static_cast<double>(watch_upload_us);
                int done[VUP_MAX];
                double planned = 0.0;
                const int k = vup_plan(items, n, &vup, budget, done, &planned);
                std::uint64_t spent = 0;
                for (int j = 0; j < k; ++j)
                {
                    discord::Client::VideoFrame &f = thumb_pending[keys[done[j]]].f;
                    VideoTextures &t = thumb_tex[f.user_id];
                    const std::int64_t u0 = sys::monotonic_us();
                    if (f.width != t.w || f.height != t.h || !t.tex[0])
                    {
                        for (std::uint32_t &x : t.tex)
                        {
                            if (x)
                                renderer.batch().destroy_texture(x);
                            x = renderer.batch().create_texture(f.width, f.height, f.rgba.data());
                        }
                        t.w = f.width;
                        t.h = f.height;
                    }
                    else
                    {
                        t.front ^= 1;
                        renderer.batch().update_texture(t.tex[t.front], f.width, f.height, f.rgba.data());
                    }
                    const std::uint64_t us = static_cast<std::uint64_t>(sys::monotonic_us() - u0);
                    vup_learn(&vup, items[done[j]].bytes, us);
                    spent += us;
                    t.seq = f.seq;
                    t.live = true;
                }
                vup_frame_end(items, n, done, k);
                for (int i = 0; i < n; ++i)
                    thumb_pending[keys[i]].it = items[i];
                // [VUP] every 2 s: what the tiles cost per frame on this console (the model's seed is a guess).
                const std::int64_t now_us = sys::monotonic_us();
                vup_log.frames++;
                vup_log.uploads += static_cast<unsigned>(k);
                vup_log.deferred += static_cast<unsigned>(n - k);
                vup_log.over += spent > VUP_BUDGET_US && k > 1 ? 1u : 0u;
                vup_log.max_us = std::max(vup_log.max_us, spent);
                vup_log.watch_max_us = std::max(vup_log.watch_max_us, static_cast<std::uint64_t>(watch_upload_us));
                if (!vup_log.window_us)
                    vup_log.window_us = now_us;
                if (now_us - vup_log.window_us >= 2000000 && vup_log.uploads)
                {
                    sys::log("[VUP] tiles: %u uploads in %u frames, tile_us max %llu (budget %u), watched_us max %llu, "
                             "deferred %u, coalesced %u, over-budget multi %u, ns/byte %.2f",
                             vup_log.uploads, vup_log.frames, static_cast<unsigned long long>(vup_log.max_us),
                             VUP_BUDGET_US, static_cast<unsigned long long>(vup_log.watch_max_us), vup_log.deferred,
                             vup_log.coalesced, vup_log.over, vup.ns_per_byte);
                    vup_log = {};
                    vup_log.window_us = now_us;
                }
            }
            const std::vector<std::string> active = client.thumb_users();
            for (auto it = thumb_pending.begin(); it != thumb_pending.end();) // tiles that went: nothing waits
                it = std::find(active.begin(), active.end(), it->first) != active.end() && it->second.it.pending
                         ? std::next(it)
                         : thumb_pending.erase(it);
            for (auto it = thumb_tex.begin(); it != thumb_tex.end();)
            {
                if (std::find(active.begin(), active.end(), it->first) != active.end())
                {
                    ++it;
                    continue;
                }
                it->second.live = false;
                if (discord::pages::keep_still(snapshot, it->first)) // its last picture stays in its tile
                {
                    ++it;
                    continue;
                }
                for (std::uint32_t x : it->second.tex)
                    if (x)
                        renderer.batch().destroy_texture(x);
                it = thumb_tex.erase(it);
            }
            snapshot.thumbs.clear();
            for (const auto &kv : thumb_tex)
                if (kv.second.tex[0])
                    snapshot.thumbs[kv.first] = {kv.second.tex[kv.second.front], kv.second.w, kv.second.h, kv.second.seq,
                                                 kv.second.live};
        }
        snapshot.utc_offset_minutes = utc_offset;
        for (const discord::Image &image : client.take_images())
        {
            const auto wanted = remote_textures.find(image.url);
            if (wanted == remote_textures.end())
                continue;
            RemoteTexture &t = wanted->second;
            if (image.w <= 0)
            {
                t.failed_us = sys::monotonic_us();
                continue;
            }
            if (t.art.texture) // a second download of the same picture: the first one goes
                renderer.batch().destroy_texture(t.art.texture);
            texture_bytes -= t.bytes;
            t.art = {renderer.batch().create_texture(image.w, image.h, image.rgba.data()), image.w, image.h,
                     image.frames, image.columns, image.fps};
            t.bytes = static_cast<std::size_t>(image.w) * image.h * 4;
            texture_bytes += t.bytes;
        }
        evict_textures();
        shell.update(input, dt);
        if (shell.take_settings_changed())
        {
            const Settings &settings = shell.settings();
            mixer.set_bus_gain(audio::Bus::music, Settings::gain(settings.music_volume));
            mixer.set_bus_gain(audio::Bus::sfx, Settings::gain(settings.sfx_volume));
            mixer.set_bus_gain(audio::Bus::ui, Settings::gain(settings.ui_volume));
            InputSettings input_settings = tracker.settings();
            input_settings.swap_confirm = settings.swap_confirm;
            tracker.set_settings(input_settings);
        }
        const app::Feedback &feedback = shell.feedback();
        for (const audio::CueEvent &event : feedback.cues)
        {
            sounds.play(mixer, event.set == audio::SoundSet::count ? shell.sound_set() : event.set,
                        event);
            if (event.cue == audio::Cue::complete || event.cue == audio::Cue::welcome)
                music.duck();
        }
        if (shell.settings().haptics && feedback.rumble_strength > 0.0f)
            pad.rumble(feedback.rumble_strength, feedback.rumble_seconds);
        pad.tick(dt);
        if (shell.settings().light_bar)
        {
            const gfx::Color accent = shell.accent();
            pad.set_light_bar(static_cast<std::uint8_t>(accent.r * 255.0f),
                              static_cast<std::uint8_t>(accent.g * 255.0f),
                              static_cast<std::uint8_t>(accent.b * 255.0f));
        }
        music.pump(dt);

        shell.compose(renderer);
        shaper.upload(renderer.batch());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        renderer.present(0, display.width(), display.height());
        if (tour && !tour->capture().empty())
        {
            // The picture is the same frame drawn once more into a small
            // off-screen target: reading the display surface back is slow, and
            // a quarter-size picture is enough to compare with the PC render.
            if (capture.texture() == 0)
                capture.create(kCaptureWidth, kCaptureHeight, 1);
            capture.bind();
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            renderer.present(capture.framebuffer(), kCaptureWidth, kCaptureHeight);
            glBindFramebuffer(GL_FRAMEBUFFER, capture.framebuffer());
            const std::string path = std::string(kDevRoot) + "/tour/" + tour->capture() + ".bmp";
            const bool ok = save_picture(path, kCaptureWidth, kCaptureHeight);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            sys::log("[HUI] tour picture %s ok=%d", tour->capture().c_str(), ok ? 1 : 0);
            tour->capture_done();
            last_frame_start = sys::monotonic_us(); // saving is slow; the frame was not
        }
        if (!shot_name.empty())
        {
            gfx::Canvas shot;
            shot.create(kShotWidth, kShotHeight, 1);
            shot.bind();
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            renderer.present(shot.framebuffer(), kShotWidth, kShotHeight);
            glBindFramebuffer(GL_FRAMEBUFFER, shot.framebuffer());
            const bool ok = save_picture(std::string(kDevRoot) + "/" + shot_name + ".bmp", kShotWidth, kShotHeight);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            sys::log("[HUI] shot %s ok=%d", shot_name.c_str(), ok ? 1 : 0);
            shot_name.clear();
            last_frame_start = sys::monotonic_us();
        }
        if (!display.swap())
        {
            sys::log("[HUI] fatal: swap failed frame=%llu error=%s",
                     static_cast<unsigned long long>(frames),
                     ps5::egl_error_name(display.last_error()));
            sys::fatal("swap failed"); // was park(): a frozen title
        }
        g_screen_clock.beat();
        ++frames;
        const std::int64_t presented = sys::monotonic_us();
        const float frame_ms = static_cast<float>(presented - previous) / 1000.0f;
        app::Telemetry &telemetry = shell.telemetry();
        if (frames == 1)
        {
            sys::log("[HUI] first-swap ok shapes=%zu draws=%zu", renderer.last_instances(),
                     renderer.last_draw_calls());
            startup.mark("shell+first-frame", presented);
            sys::log("[HUI] %s", startup.summary(presented).c_str());
            const bool hidden = sys::hide_splash_screen();
            sys::log("[HUI] ready splash_hidden=%d", hidden ? 1 : 0);
            log_heap(frames);
        }
        else
        {
            stats.add(static_cast<double>(frame_ms));
            telemetry.push(frame_ms);
            if (tour)
                tour->record_frame(frame_ms, renderer.last_draw_calls(), renderer.last_instances());
        }
        previous = presented;
        if (hw_up.window_us) // a hardware-decoded frame was uploaded in this window: the UI's frame times too
            hw_up.ui_frame_us.push_back(static_cast<std::uint64_t>(frame_ms * 1000.0f));
        telemetry.draw_calls = renderer.last_draw_calls();
        telemetry.instances = renderer.last_instances();
        telemetry.voices = mixer.active_voices();
        fps_seconds += static_cast<double>(frame_ms) / 1000.0;
        ++fps_frames;
        if (fps_seconds >= 0.5)
        {
            telemetry.fps = static_cast<float>(fps_frames / fps_seconds);
            telemetry.average_ms = static_cast<float>(fps_seconds * 1000.0 / fps_frames);
            fps_seconds = 0.0;
            fps_frames = 0;
        }

        if (tour && tour->finished())
        {
            std::string report;
            for (const std::string &line : tour->report())
            {
                sys::log("[HUI] %s", line.c_str());
                report += line + "\n";
            }
            save::write_atomic(report_path, report);
            sys::log("[HUI] tour finished designs=%zu", tour->report().size());
            // The storage is unmounted when the title closes, so the app stays
            // up for a while: the PC copies the evidence, then the app closes.
            tour.reset();
            collect_wait = 0.0;
        }
        if (collect_wait >= 0.0)
            collect_wait += static_cast<double>(frame_ms) / 1000.0;
        if (frames % 20 == 0)
        {
            poll_request();
            if (quit_requested || client.quit_wanted() || collect_wait > kCollectSeconds)
            {
                sys::log("[HUI] closing: %s",
                         quit_requested || client.quit_wanted() ? "quit requested" : "tour evidence window over");
                voice_audio.stop();
                pad.close();
                sys::quit();
            }
        }
        if (stats.count() == 600)
        {
            char summary[160];
            stats.format(summary, sizeof(summary));
            sys::log("[HUI] %s draws=%zu shapes=%zu", summary, renderer.last_draw_calls(),
                     renderer.last_instances());
            sys::log("[HUI] audio grains=%llu errors=%llu voices=%d music=%s underruns=%llu voice_underruns=%llu",
                     static_cast<unsigned long long>(audio_out.grains()),
                     static_cast<unsigned long long>(audio_out.errors()), mixer.active_voices(),
                     music.current().c_str(),
                     static_cast<unsigned long long>(mixer.stream_underruns()),
                     static_cast<unsigned long long>(mixer.voice_underruns()));
            stats.reset();
            if (frames % 3600 < 600)
                log_heap(frames);
        }
    }
}
