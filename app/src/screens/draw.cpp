// ps5-discord - Drawing pieces every screen shares.
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "screens/draw.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <cctype>
#include <cstdio>

#include "discord/emoji.hpp"
#include "discord/call_clock.hpp"
#include "screens/style.hpp"

namespace screens
{

namespace
{

using namespace style;
namespace gfx = hui::gfx;
namespace ui = hui::ui;

// Flat stand-ins while (or if) the art is missing: deep, distinct hues.
const Color kArtFallback[] = {
    Color::rgb(0x8a3f54), Color::rgb(0x283c8a), Color::rgb(0x3d5a5c), Color::rgb(0x8a4a6e),
    Color::rgb(0x23463a), Color::rgb(0x1f2f66), Color::rgb(0x4d2f7a), Color::rgb(0x7a3d6a),
    Color::rgb(0x5a4a2a), Color::rgb(0x2f5a73), Color::rgb(0x6a3a3a), Color::rgb(0x3a5a3a),
};

Color fallback(discord::ArtIndex art)
{
    constexpr int n = sizeof kArtFallback / sizeof kArtFallback[0];
    return kArtFallback[((art % n) + n) % n];
}

std::uint32_t texture(const std::vector<std::uint32_t> &set, discord::ArtIndex art)
{
    if (set.empty())
        return 0;
    const int n = static_cast<int>(set.size());
    return set[static_cast<std::size_t>(((art % n) + n) % n)];
}

std::string initial(const std::string &name)
{
    return gfx::first_letter(name);
}

} // namespace

void chevron(DrawList &list, float x, float cy, Color c)
{
    list.line(x - 6.0f, cy - 10.0f, x + 4.0f, cy, 3.0f, c);
    list.line(x + 4.0f, cy, x - 6.0f, cy + 10.0f, 3.0f, c);
}

void focus_outline(DrawList &list, const Rect &r, float radius, float strength)
{
    if (strength <= 0.01f)
        return;
    // Outline only: the focused card keeps its own colours. A wider, faint
    // ring outside it gives the soft edge a glow would, without tinting the card.
    const Rect halo{r.x - 5.0f, r.y - 5.0f, r.w + 10.0f, r.h + 10.0f};
    list.bordered_rect(halo, radius + 5.0f, Color::rgb(0, 0.0f), 6.0f, kCoral.with_alpha(0.22f * strength));
    list.bordered_rect(r, radius, Color::rgb(0, 0.0f), kFocusWidth, kCoral.with_alpha(strength));
}

void art_circle(DrawList &list, const Ink &ink, discord::ArtIndex art, const std::string &letter, float cx,
                float cy, float radius, const std::string &url)
{
    const Rect r{cx - radius, cy - radius, radius * 2, radius * 2};
    if (!url.empty() && ink.art.remote)
        if (const std::uint32_t tex = ink.art.remote(url).texture)
        {
            list.image(tex, r, gfx::kFullUv, Color::rgb(0xffffff), radius);
            return;
        }
    if (const std::uint32_t tex = texture(ink.art.avatars, art))
        list.image(tex, r, gfx::kFullUv, Color::rgb(0xffffff), radius);
    else
        list.rounded_rect(r, radius, fallback(art));
    const float size = radius * 1.05f;
    // A soft shadow under the letter keeps it readable on bright art.
    ui::text(list, ink.fonts.semibold, letter, cx + 2, cy + size * 0.36f + 3, size, Color::rgb(0, 0.35f),
             gfx::Align::center);
    ui::text(list, ink.fonts.semibold, letter, cx, cy + size * 0.36f, size, kText, gfx::Align::center);
}

void avatar(DrawList &list, const Ink &ink, const discord::User &user, float cx, float cy, float radius,
            bool show_status)
{
    const bool in_voice = !user.voice_room.empty();
    if (in_voice)
        list.ring(cx, cy, radius + 5.0f, 4.0f, kOnline);
    if (user.loading && user.avatar_url.empty())
    {
        // Not known yet: a plain disc with three dots, never another person's art or letter.
        list.circle(cx, cy, radius, kRaisedHigh);
        const float d = std::max(2.0f, radius * 0.11f);
        for (int i = -1; i <= 1; ++i)
            list.circle(cx + static_cast<float>(i) * d * 3.0f, cy, d, kFaint);
        return;
    }
    art_circle(list, ink, user.art, initial(user.name), cx, cy, radius, user.avatar_url);
    if (!show_status)
        return;

    // Badge at 45 degrees on the lower right, cut out of the avatar by a ring of ground.
    const float br = std::max(9.0f, radius * 0.26f);
    const float bx = cx + radius * 0.72f;
    const float by = cy + radius * 0.72f;
    if (user.speaking)
    {
        list.circle(bx, by, br + 4.0f, kGround);
        list.circle(bx, by, br, kCoral);
        speaking_bars(list, bx, by, br * 1.0f, kText);
        return;
    }
    Color dot = kFaint;
    switch (user.presence)
    {
    case discord::Presence::online:
        dot = kOnline;
        break;
    case discord::Presence::idle:
        dot = kIdle;
        break;
    case discord::Presence::dnd:
        dot = kDnd;
        break;
    case discord::Presence::offline:
        break;
    }
    const float r = br * 0.62f;
    list.circle(bx, by, r + 4.0f, kGround);
    list.circle(bx, by, r, dot);
    if (user.presence == discord::Presence::idle) // a moon bite tells idle apart without colour
        list.circle(bx - r * 0.45f, by - r * 0.45f, r * 0.62f, kGround);
}

void scene(DrawList &list, const Ink &ink, discord::ArtIndex art, const Rect &r, float radius, const std::string &url)
{
    hui::app::ArtSet::Remote real;
    if (!url.empty() && ink.art.remote)
        real = ink.art.remote(url);
    const std::uint32_t tex = real.texture ? real.texture : texture(ink.art.scenes, art);
    if (tex)
    {
        // Crop the picture to the card's aspect, centred.
        const float aspect = r.w / r.h;
        const float kArtAspect = real.texture && real.h > 0 ? static_cast<float>(real.w) / real.h : 16.0f / 9.0f;
        Rect uv = gfx::kFullUv;
        if (aspect > kArtAspect)
        {
            uv.h = kArtAspect / aspect;
            uv.y = (1.0f - uv.h) * 0.5f;
        }
        else
        {
            uv.w = aspect / kArtAspect;
            uv.x = (1.0f - uv.w) * 0.5f;
        }
        list.image(tex, r, uv, Color::rgb(0xffffff), radius);
    }
    else
    {
        list.gradient_rect(r, radius, fallback(art), fallback(art + 3));
    }
}

void speaking_bars(DrawList &list, float cx, float cy, float height, Color color)
{
    const float heights[] = {0.45f, 0.85f, 1.0f, 0.65f};
    const float w = height * 0.13f;
    const float gap = height * 0.12f;
    const float total = 4 * w + 3 * gap;
    float x = cx - total * 0.5f;
    for (float h : heights)
    {
        const float bh = height * h;
        list.rounded_rect({x, cy - bh * 0.5f, w, bh}, w * 0.5f, color);
        x += w + gap;
    }
}

float count_badge_width(const Ink &ink, int count, float height)
{
    return std::max(height, ink.fonts.semibold.measure(count_text(count), height * 0.62f) + height * 0.6f);
}

void empty_note(DrawList &list, const Ink &ink, const Rect &r, const std::string &title, const std::string &body)
{
    list.rounded_rect(r, kCardRadius, kRaised);
    const float top = r.cy() - 14.0f;
    hui::ui::text(list, ink.fonts.semibold, title, r.x + 48.0f, top, 34.0f, kText);
    hui::ui::text(list, ink.fonts.regular, body, r.x + 48.0f, top + 46.0f, kBodySize, kDim);
}

float count_badge(DrawList &list, const Ink &ink, int count, float right, float cy, float height)
{
    const std::string text = count_text(count);
    const float size = height * 0.62f;
    const float w = count_badge_width(ink, count, height);
    list.rounded_rect({right - w, cy - height * 0.5f, w, height}, height * 0.5f, kCoral);
    hui::ui::text(list, ink.fonts.semibold, text, right - w * 0.5f, cy + size * 0.36f, size, kText,
                  hui::gfx::Align::center);
    return w;
}

std::string ago(std::int64_t now_ms, std::int64_t then_ms)
{
    const std::int64_t minutes = std::max<std::int64_t>(0, (now_ms - then_ms) / 60000);
    char out[24];
    if (minutes < 1)
        return "now";
    if (minutes < 60)
        std::snprintf(out, sizeof out, "%lldm ago", static_cast<long long>(minutes));
    else if (minutes < 24 * 60)
        std::snprintf(out, sizeof out, "%lldh ago", static_cast<long long>(minutes / 60));
    else
        std::snprintf(out, sizeof out, "%lldd ago", static_cast<long long>(minutes / (24 * 60)));
    return out;
}

std::string status_line(const discord::User &u)
{
    if (!u.voice_room.empty())
        return "In voice";
    if (!u.activity.empty())
        return u.activity;
    switch (u.presence)
    {
    case discord::Presence::idle:
        return "Away";
    case discord::Presence::dnd:
        return "Do not disturb";
    case discord::Presence::offline:
        return "Offline";
    default:
        return "Online";
    }
}

// Cuts text to max_width with an ellipsis.
std::string fit(const hui::ui::FontRef &font, const std::string &text, float size, float max_width)
{
    // Called for every row every frame: remembered, and found by halving rather
    // than trimming a letter at a time (that measured long mentions hundreds of times).
    static std::unordered_map<std::string, std::string> memo;
    std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(font.font)) + '|' +
                      std::to_string(static_cast<int>(size * 4)) + '|' + std::to_string(static_cast<int>(max_width)) +
                      '|' + text;
    if (const auto found = memo.find(key); found != memo.end())
        return found->second;
    if (memo.size() > 4096) // ponytail: dropped wholesale; an LRU if it churns
        memo.clear();
    std::string out;
    if (font.measure(text, size) <= max_width)
        out = text;
    else
    {
        std::vector<std::size_t> cuts; // ends of whole UTF-8 letters
        for (std::size_t i = 1; i <= text.size(); ++i)
            if (i == text.size() || (static_cast<unsigned char>(text[i]) & 0xc0) != 0x80)
                cuts.push_back(i);
        std::size_t lo = 0, hi = cuts.size(); // letters kept: lo fits, hi does not
        while (hi - lo > 1)
        {
            const std::size_t mid = (lo + hi) / 2;
            if (font.measure(text.substr(0, cuts[mid - 1]) + "…", size) <= max_width)
                lo = mid;
            else
                hi = mid;
        }
        out = (lo == 0 ? std::string() : text.substr(0, cuts[lo - 1])) + "…";
    }
    return memo.emplace(std::move(key), std::move(out)).first->second;
}

void row_label(DrawList &list, const Ink &ink, float baseline, const std::string &text, const std::string &count,
           bool count_hot)
{
    float x = style::kMargin;
    x += ui::text(list, ink.fonts.semibold, text, x, baseline, kLabelSize, kDim);
    if (count.empty())
        return;
    x += ui::text(list, ink.fonts.semibold, " · ", x, baseline, kLabelSize, kFaint);
    ui::text(list, ink.fonts.semibold, count, x, baseline, kLabelSize, count_hot ? kCoral : kDim);
}


void mic_off(DrawList &list, float cx, float cy, float s, Color c)
{
    mic(list, cx, cy, s, c);
    list.line(cx - s * 0.42f, cy - s * 0.5f, cx + s * 0.42f, cy + s * 0.42f, s * 0.08f, c);
}

// "Joining Raid Night…", "In Raid Night · 12", "Voice lost": what the voice pill and dock say.
std::string voice_status(const discord::Voice &voice)
{
    const std::string room = voice.room_name.empty() ? std::string("voice") : voice.room_name;
    switch (voice.state)
    {
    case discord::VoiceState::joining:
        return "Joining " + room + "…";
    case discord::VoiceState::connecting:
        return "Connecting…";
    case discord::VoiceState::securing:
        return "Securing…";
    case discord::VoiceState::connected:
    {
        // The call timer (call_clock.hpp), as Discord shows it under the room's name.
        const std::string timer = discord::call_timer(voice, discord::steady_now_ms());
        const std::string tail = timer.empty() ? std::string() : " · " + timer;
        if (voice.guild_id.empty()) // a DM call
            return "Call with " + room + tail;
        return "In " + room + " · " + std::to_string(voice.member_count) + tail;
    }
    case discord::VoiceState::error:
        return "Voice lost";
    case discord::VoiceState::idle:
        break;
    }
    return {};
}

// The state's dot: coral while live, red when it failed, dim while it is still coming up.
Color voice_dot(const discord::Voice &voice)
{
    if (voice.state == discord::VoiceState::error)
        return kDnd;
    return voice.state == discord::VoiceState::connected ? kCoral : kDim;
}

float voice_pill(DrawList &list, const Ink &ink, const discord::Voice &voice, float y, float h)
{
    if (!voice.active())
        return 0.0f;
    const std::string text = voice_status(voice) + ((voice.muted || voice.system_mute) && voice.state == discord::VoiceState::connected ? " · muted" : "");
    const float right = 1920.0f - style::kMargin;
    const float tw = ink.fonts.regular.measure(text, 24.0f);
    const bool muted = (voice.muted || voice.system_mute) && voice.state == discord::VoiceState::connected;
    const float w = tw + (muted ? 120.0f : 84.0f);
    const Rect pill{right - w, y, w, h};
    list.rounded_rect(pill, pill.h * 0.5f, kRaised);
    list.circle(pill.x + 36.0f, pill.cy(), 9.0f, voice_dot(voice));
    hui::ui::text(list, ink.fonts.regular, text, pill.x + 60.0f, pill.cy() + 9.0f, 24.0f, kText);
    if (muted)
        mic_off(list, right - 38.0f, pill.cy(), 30.0f, kDim);
    return w;
}

void headphones(DrawList &list, float cx, float cy, Color c)
{
    list.line(cx - 14.0f, cy + 2.0f, cx - 14.0f, cy - 6.0f, 4.0f, c);
    list.line(cx - 14.0f, cy - 6.0f, cx - 6.0f, cy - 15.0f, 4.0f, c);
    list.line(cx - 6.0f, cy - 15.0f, cx + 6.0f, cy - 15.0f, 4.0f, c);
    list.line(cx + 6.0f, cy - 15.0f, cx + 14.0f, cy - 6.0f, 4.0f, c);
    list.line(cx + 14.0f, cy - 6.0f, cx + 14.0f, cy + 2.0f, 4.0f, c);
    list.rounded_rect({cx - 19.0f, cy, 10.0f, 17.0f}, 4.0f, c);
    list.rounded_rect({cx + 9.0f, cy, 10.0f, 17.0f}, 4.0f, c);
}

float overlay_pill(DrawList &list, const Ink &ink, const discord::Snapshot &s, float right, float y, float h)
{
    if (!s.prefs.overlay || s.overlay_state != "stopped")
        return 0.0f;
    const char *text = "Overlay not loaded";
    const float w = ink.fonts.regular.measure(text, 22.0f) + 64.0f;
    const Rect pill{right - w, y, w, h};
    list.rounded_rect(pill, h * 0.5f, kRaised);
    // Two layers, as Settings' Overlay icon, dim: off.
    const float cx = pill.x + 32.0f, cy = pill.cy();
    list.rounded_rect({cx - 11.0f, cy - 3.0f, 18.0f, 14.0f}, 4.0f, kDim);
    list.rounded_rect({cx - 5.0f, cy - 11.0f, 18.0f, 14.0f}, 4.0f, kRaised);
    list.rounded_rect({cx - 3.0f, cy - 9.0f, 14.0f, 10.0f}, 3.0f, kDim);
    hui::ui::text(list, ink.fonts.regular, text, pill.x + 52.0f, cy + 8.0f, 22.0f, kDim);
    return w;
}

void headset_badge(DrawList &list, const Ink &ink, const discord::Bluetooth &bt, float right, float y, float h,
                   float open, float t)
{
    bool paired = false;
    for (const discord::Bluetooth::Device &d : bt.devices)
        paired = paired || d.paired;
    if (!paired)
        return;
    const char *text = "Connecting headset…";
    const float full = h + 30.0f + ink.fonts.regular.measure(text, 24.0f);
    const float w = h + (full - h) * open;
    const Rect pill{right - w, y, w, h};
    const float cx = pill.x + h * 0.5f, cy = pill.cy();
    const bool connected = !bt.name.empty();
    list.rounded_rect(pill, h * 0.5f, kRaised);
    headphones(list, cx, cy - 1.0f, connected ? kText : kFaint);
    if (connected)
        list.circle(cx + 16.0f, cy + 16.0f, 7.0f, kOnline);
    if (bt.state == "connecting") // a spinner around the icon
        list.arc(cx, cy, h * 0.5f - 6.0f, 3.5f, t * 4.2f, 1.6f, kCoral);
    const float fade = std::clamp((open - 0.6f) / 0.4f, 0.0f, 1.0f); // the text once there is room
    if (fade > 0.0f)
    {
        list.push_opacity(fade);
        hui::ui::text(list, ink.fonts.regular, text, pill.x + h + 6.0f, cy + 9.0f, 24.0f, kText);
        list.pop_opacity();
    }
}

void voice_dock(DrawList &list, const Ink &ink, const discord::Snapshot &s, float y, float h, float right)
{
    const discord::Voice &voice = s.voice;
    if (!voice.active())
        return;
    const std::string text = voice_status(voice);
    const bool muted = (voice.muted || voice.system_mute) && voice.state == discord::VoiceState::connected;
    const auto seats = s.seats.find(voice.channel_id);
    const std::size_t people = seats == s.seats.end() ? 0 : seats->second.size();
    // Faces: up to four, overlapping; a "+N" chip for the rest.
    constexpr std::size_t kFaces = 4;
    constexpr float kFaceR = 20.0f, kFaceStep = 28.0f;
    const std::size_t shown = std::min(people, kFaces);
    const float faces_w = shown == 0 ? 0.0f : kFaceStep * static_cast<float>(shown - 1) + kFaceR * 2.0f + 16.0f;
    const float more_w = people > shown ? 64.0f : 0.0f;
    const float tw = ink.fonts.regular.measure(text, 24.0f);
    const float icons_w = muted ? 44.0f : 0.0f;
    const float w = 60.0f + tw + faces_w + more_w + icons_w + 24.0f;
    const Rect dock{right - w, y, w, h};
    list.rounded_rect(dock, dock.h * 0.5f, kRaised);
    list.circle(dock.x + 36.0f, dock.cy(), 9.0f, voice_dot(voice));
    hui::ui::text(list, ink.fonts.regular, text, dock.x + 60.0f, dock.cy() + 9.0f, 24.0f, kText);
    float x = dock.x + 60.0f + tw + 24.0f;
    if (seats != s.seats.end())
        for (std::size_t i = 0; i < shown; ++i)
        {
            const discord::User *u = discord::find_user(s, seats->second[i].user_id);
            if (!u)
                continue;
            const float cx = x + kFaceR;
            list.circle(cx, dock.cy(), kFaceR + 3.0f, kRaised);
            discord::User face = *u;
            face.voice_room.clear();
            avatar(list, ink, face, cx, dock.cy(), kFaceR, false);
            if (seats->second[i].speaking)
                list.ring(cx, dock.cy(), kFaceR + 3.0f, 3.0f, kCoral);
            x += kFaceStep;
        }
    if (more_w > 0.0f)
        hui::ui::text(list, ink.fonts.semibold, "+" + std::to_string(people - shown), x + 14.0f, dock.cy() + 8.0f,
                      21.0f, kDim);
    if (muted)
        mic_off(list, right - 38.0f, dock.cy(), 30.0f, kDim);
}

std::string compact(int n)
{
    char out[16];
    if (n >= 1000000)
        std::snprintf(out, sizeof out, "%.1fM", n / 1e6);
    else if (n >= 10000)
        std::snprintf(out, sizeof out, "%.1fK", n / 1e3);
    else
        std::snprintf(out, sizeof out, "%d", n);
    return out;
}

hui::ui::GlyphStyle hint_glyphs()
{
    hui::ui::GlyphStyle g = hui::ui::GlyphStyle::dark();
    g.body = Color::rgb(0x16181d, 0.9f);
    g.tinted_rims = true;
    return g;
}

std::string count_text(int count)
{
    return count > 99 ? std::string("99+") : std::to_string(count);
}

// A curve of the circle round (cx, cy) from angle a0 to a1 (radians, anticlockwise on screen), in short lines.
static void curve(DrawList &list, float cx, float cy, float r, float a0, float a1, float thickness, Color c)
{
    constexpr int kSteps = 16;
    float px = cx + r * std::cos(a0);
    float py = cy - r * std::sin(a0);
    for (int i = 1; i <= kSteps; ++i)
    {
        const float a = a0 + (a1 - a0) * static_cast<float>(i) / kSteps;
        const float x = cx + r * std::cos(a);
        const float y = cy - r * std::sin(a);
        list.line(px, py, x, y, thickness, c);
        px = x;
        py = y;
    }
}

// Headphones: a band over the top and a cup each side; slashed when off.
void headphones(DrawList &list, float cx, float cy, float s, Color c, bool slash)
{
    curve(list, cx, cy + s * 0.05f, s * 0.42f, 0.0f, 3.14159f, s * 0.08f, c);
    list.rounded_rect({cx - s * 0.48f, cy + s * 0.02f, s * 0.18f, s * 0.36f}, s * 0.08f, c);
    list.rounded_rect({cx + s * 0.30f, cy + s * 0.02f, s * 0.18f, s * 0.36f}, s * 0.08f, c);
    if (slash)
        list.line(cx - s * 0.42f, cy - s * 0.5f, cx + s * 0.42f, cy + s * 0.42f, s * 0.08f, c);
}

// A microphone, the same shape mic_off slashes.
void mic(DrawList &list, float cx, float cy, float s, Color c)
{
    list.rounded_rect({cx - s * 0.18f, cy - s * 0.5f, s * 0.36f, s * 0.62f}, s * 0.18f, c);
    list.arc(cx, cy - s * 0.05f, s * 0.34f, s * 0.07f, 1.5708f, 3.14159f, c); // arc angles start at 12 o'clock: the U under the capsule
    list.line(cx, cy + s * 0.3f, cx, cy + s * 0.48f, s * 0.07f, c);
}

void speaker(DrawList &list, float cx, float cy, float s, Color c)
{
    const float t = s * 0.10f;
    list.rounded_rect({cx - s * 0.45f, cy - s * 0.14f, s * 0.18f, s * 0.28f}, t, c);
    list.line(cx - s * 0.28f, cy - s * 0.14f, cx, cy - s * 0.36f, t, c);
    list.line(cx, cy - s * 0.36f, cx, cy + s * 0.36f, t, c);
    list.line(cx, cy + s * 0.36f, cx - s * 0.28f, cy + s * 0.14f, t, c);
    curve(list, cx, cy, s * 0.24f, -0.8f, 0.8f, t, c);
    curve(list, cx, cy, s * 0.44f, -0.8f, 0.8f, t, c);
}

void broadcast(DrawList &list, float cx, float cy, float s, Color c)
{
    const float t = s * 0.10f;
    list.circle(cx, cy, s * 0.10f, c);
    for (float r : {s * 0.28f, s * 0.47f})
    {
        curve(list, cx, cy, r, -0.8f, 0.8f, t, c);
        curve(list, cx, cy, r, 3.14159f - 0.8f, 3.14159f + 0.8f, t, c);
    }
}

void shield(DrawList &list, float cx, float cy, float s, Color c)
{
    // Sloping shoulders and tapered sides meet at a pointed base.
    const float points[][2] = {{0, -0.46f}, {0.36f, -0.30f}, {0.30f, 0.12f},
                               {0.18f, 0.32f}, {0, 0.47f}, {-0.18f, 0.32f},
                               {-0.30f, 0.12f}, {-0.36f, -0.30f}, {0, -0.46f}};
    const float t = s * 0.10f;
    for (int i = 1; i < 9; ++i)
        list.line(cx + points[i - 1][0] * s, cy + points[i - 1][1] * s,
                  cx + points[i][0] * s, cy + points[i][1] * s, t, c);
    list.line(cx - s * 0.14f, cy, cx - s * 0.03f, cy + s * 0.11f, t, c);
    list.line(cx - s * 0.03f, cy + s * 0.11f, cx + s * 0.16f, cy - s * 0.12f, t, c);
}

// The handset: an arch with its two ends turned down.
void hang_up(DrawList &list, float cx, float cy, float s, Color c)
{
    curve(list, cx, cy + s * 0.12f, s * 0.42f, 0.0f, 3.14159f, s * 0.16f, c);
    list.rounded_rect({cx - s * 0.56f, cy + s * 0.04f, s * 0.22f, s * 0.2f}, s * 0.08f, c);
    list.rounded_rect({cx + s * 0.34f, cy + s * 0.04f, s * 0.22f, s * 0.2f}, s * 0.08f, c);
}

void mic_meter(DrawList &list, float x, float cy, float w, float level, bool muted)
{
    constexpr float kH = 10.0f;
    list.rounded_rect({x, cy - kH * 0.5f, w, kH}, kH * 0.5f, kRaisedHigh);
    if (!muted && level > 0.0f)
        list.rounded_rect({x, cy - kH * 0.5f, std::max(kH, w * std::sqrt(std::min(1.0f, level))), kH}, kH * 0.5f,
                          kOnline);
}

void emoji_picture(DrawList &list, const Ink &ink, const std::string &text, const std::string &id, const Rect &r)
{
    const int at = id.empty() ? discord::emoji_index(text) : -1;
    if (at >= 0 && ink.art.emoji && ink.art.emoji_w > 0)
    {
        const float cw = static_cast<float>(discord::kEmojiCell) / ink.art.emoji_w;
        const float ch = static_cast<float>(discord::kEmojiCell) / ink.art.emoji_h;
        const Rect uv{(at % discord::kEmojiColumns) * cw, (at / discord::kEmojiColumns) * ch, cw, ch};
        list.image(ink.art.emoji, r, uv, Color::rgb(0xffffff), 0.0f);
        return;
    }
    const std::string url = !id.empty() ? "https://cdn.discordapp.com/emojis/" + id + ".png?size=48"
                                        : discord::twemoji_url(text);
    const hui::app::ArtSet::Remote pic = ink.art.remote && !url.empty() ? ink.art.remote(url) : hui::app::ArtSet::Remote{};
    if (!pic.texture)
    {
        list.rounded_rect(r, 6.0f, style::kRaisedHigh); // loading
        return;
    }
    const float aspect = pic.h > 0 ? static_cast<float>(pic.w) / pic.h : 1.0f;
    const float iw = aspect >= 1.0f ? r.w : r.w * aspect, ih = aspect >= 1.0f ? r.h / aspect : r.h;
    list.image(pic.texture, {r.x + (r.w - iw) * 0.5f, r.y + (r.h - ih) * 0.5f, iw, ih}, gfx::kFullUv,
               Color::rgb(0xffffff), 4.0f);
}

float draw_marked(DrawList &list, const Ink &ink, const hui::ui::FontRef &font, const std::string &line, float x,
                  float baseline, float size, Color color, const std::vector<discord::Emoji> &emojis,
                  std::size_t &next)
{
    // Text runs between the marks; each emoji is its picture in the slot the mark takes.
    namespace ui = hui::ui;
    const float slot = font.measure(discord::kEmojiMark, size);
    const float pic = slot * 0.96f; // in its slot, so emoji side by side do not touch
    float cx = x;
    std::size_t from = 0;
    while (true)
    {
        const std::size_t at = line.find(discord::kEmojiMark, from);
        const std::string run = line.substr(from, at == std::string::npos ? std::string::npos : at - from);
        if (!run.empty())
            cx += ui::text(list, font, run, cx, baseline, size, color);
        if (at == std::string::npos)
            break;
        const Rect box{cx + (slot - pic) * 0.5f, baseline - size * 0.82f - (pic - size) * 0.5f, pic, pic};
        if (next < emojis.size())
            emoji_picture(list, ink, emojis[next].name, emojis[next].id, box);
        ++next;
        cx += slot;
        from = at + 3;
    }
    return cx - x;
}

void sticker_picture(DrawList &list, const Ink &ink, const discord::Sticker &sticker, const Rect &r)
{
    namespace ui = hui::ui;
    const hui::app::ArtSet::Remote pic =
        ink.art.remote ? ink.art.remote(discord::sticker_url(sticker)) : hui::app::ArtSet::Remote{};
    if (!pic.texture || pic.w <= 0 || pic.h <= 0)
    {
        list.rounded_rect(r, 18.0f, style::kRaisedHigh);
        ui::paragraph(list, ink.fonts.semibold, sticker.name, r.cx(), r.cy() + 8.0f, 22.0f, r.w - 28.0f, 28.0f,
                      style::kDim, 2, hui::gfx::Align::center);
        return;
    }
    // The frame for now, from the sheet (one frame for a still).
    const int rows = (pic.frames + pic.columns - 1) / pic.columns;
    int frame = 0;
    if (pic.frames > 1 && pic.fps > 0.0f)
    {
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        frame = static_cast<int>(t * pic.fps) % pic.frames;
    }
    const float cw = 1.0f / static_cast<float>(pic.columns), ch = 1.0f / static_cast<float>(rows);
    const Rect uv{(frame % pic.columns) * cw, (frame / pic.columns) * ch, cw, ch};
    const float fw = static_cast<float>(pic.w) / pic.columns, fh = static_cast<float>(pic.h) / rows;
    const float scale = std::min(r.w / fw, r.h / fh);
    list.image(pic.texture, {r.cx() - fw * scale * 0.5f, r.cy() - fh * scale * 0.5f, fw * scale, fh * scale}, uv,
               Color::rgb(0xffffff), 0.0f);
}

void confirm_card(DrawList &list, const Ink &ink, const std::string &title, const std::string &text,
                  const char *yes, const char *no)
{
    namespace ui = hui::ui;
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
    const bool notice = no == nullptr;
    const Rect card = notice ? Rect{400.0f, 230.0f, 1120.0f, 620.0f} : Rect{560.0f, 340.0f, 800.0f, 400.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, style::kRaised);
    const float title_size = notice ? 44.0f : 50.0f;
    ui::text(list, ink.fonts.display, fit(ink.fonts.display, title, title_size, card.w - 112.0f),
             card.x + 56.0f, card.y + 92.0f, title_size, style::kText);
    ui::paragraph(list, ink.fonts.regular, text, card.x + 58.0f, card.y + 150.0f, 26.0f, card.w - 116.0f, 36.0f,
                  style::kDim, notice ? 10 : 4, hui::gfx::Align::left);
    const ui::Hint hints[] = {{ui::Button::cross, yes}, {ui::Button::circle, no}};
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = card.y + card.h - 44.0f;
    ui::draw_hints(list, ink.fonts, hint_glyphs(), hints, notice ? 1 : 2, card.x + card.w - 48.0f, true, layout);
}

void spinner(DrawList &list, float cx, float cy, float r, float t)
{
    list.ring(cx, cy, r, 7.0f, style::kRaisedHigh);
    list.arc(cx, cy, r, 7.0f, t * 4.2f, 1.6f, style::kCoral);
}

void busy_card(DrawList &list, const Ink &ink, const std::string &title, const std::string &note, const char *back,
               float t)
{
    namespace ui = hui::ui;
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
    const Rect card{560.0f, 380.0f, 800.0f, 320.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, style::kRaised);
    if (note.empty())
    {
        spinner(list, card.cx(), card.y + 110.0f, 40.0f, t);
        ui::text(list, ink.fonts.display, fit(ink.fonts.display, title, 44.0f, card.w - 112.0f), card.cx(),
                 card.y + 222.0f, 44.0f, style::kText, hui::gfx::Align::center);
    }
    else
    {
        ui::text(list, ink.fonts.display, fit(ink.fonts.display, title, 50.0f, card.w - 112.0f), card.x + 56.0f,
                 card.y + 92.0f, 50.0f, style::kText);
        ui::paragraph(list, ink.fonts.regular, note, card.x + 58.0f, card.y + 150.0f, 26.0f, card.w - 116.0f, 36.0f,
                      style::kDim, 3, hui::gfx::Align::left);
    }
    if (!back)
        return;
    const ui::Hint hints[] = {{ui::Button::circle, back}};
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = card.y + card.h - 44.0f;
    ui::draw_hints(list, ink.fonts, hint_glyphs(), hints, 1, card.x + card.w - 48.0f, true, layout);
}

} // namespace screens
