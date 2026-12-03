// ps5-discord - The voice room and the incoming call (framework frames 10a, 10).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   - the title (room or friend), who is in it and for how long, and the
//     connection pill (state, then the ping);
//   - the faces: speaking ring, muted and deafened badges, Ringing for a call
//     that has not been answered yet;
//   - Mute, Deafen, Audio, Go Live (the game, through Remote Play) and Leave.
// Square mutes, Triangle deafens, Circle goes back and leaves the call running.
// Audio opens the connected input/output device choices.
// L1 on a person whose camera is on (their tile, or their card) opens it full screen; L1 or Circle
// goes back to the grid, on the same tile.
// More people than one page holds: L2 and R2 change the page (discord/call_pages.hpp).

#include "screens/voice.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "screens/style.hpp"
#include "discord/call_devices.hpp"
#include "discord/call_clock.hpp"
#include "discord/call_grid.hpp"
#include "discord/call_pages.hpp"
#include "discord/ui_actions.hpp"
#include "discord/video_viewer.hpp"
#include "screens/hub_model.hpp"
#include "ui/glyphs.hpp"

namespace screens
{

namespace
{

// The Call output / Call input device picked on the call screen while the relay prompt is up
// (one call screen, the UI thread): sent after the relay pick, so the exact port is kept.
discord::CallDevice &relay_device()
{
    static discord::CallDevice d;
    return d;
}

using namespace style;
namespace gfx = hui::gfx;
namespace ui = hui::ui;
using hui::Action;
using hui::Direction;

constexpr int kCols = 6;
constexpr std::size_t kMaxCells = 12; // a page of them (discord/call_pages.hpp)
static_assert(kMaxCells == discord::pages::kPageTiles);
constexpr float kCtrlY = 900.0f;
constexpr float kCtrlR = 50.0f;
constexpr float kCtrlX[] = {480.0f, 720.0f, 960.0f, 1200.0f, 1440.0f};
// While a camera is watched: the viewer's band over where the faces were, and the faces in one
// compact strip under it (every face in a single row, so the grid's navigation is one row too).
constexpr float kBandY = 214.0f, kBandH = 490.0f;
constexpr float kStripY = 762.0f, kStripR = 40.0f, kStripGap = 124.0f;

// The participant grid (discord/call_grid.hpp lays the tiles out in it), see grid_area: wider than the
// text margins, between the title's lines and the controls' focus outline.
constexpr float kGridX = 40.0f, kGridTop = 172.0f, kGridTopLine = 214.0f, kGridBottom = 828.0f;
constexpr float kTileRadius = 18.0f;

// Columns of the faces' strip while the viewer is up (one row).
int face_cols(bool watching)
{
    return watching ? static_cast<int>(kMaxCells) : kCols;
}

enum Control : int
{
    kMute,
    kDeafen,
    kAudio,
    kShare, // Go Live
    kLeave,
    kControls,
};

struct Face
{
    discord::User user;
    bool ringing = false;
    bool muted = false;
    bool deaf = false;
    bool video = false;  // the voice state's self_video
    bool stream = false; // Go Live there: self_stream, or the friend's own flag
};

// A person in the room; someone not known yet shows as loading until the core has their name.
discord::User person_for(const discord::Snapshot &s, const std::string &id)
{
    if (const discord::User *u = discord::find_user(s, id))
        return *u;
    return discord::loading_user(id);
}

const discord::Call *call_in(const discord::Snapshot &s, const std::string &channel)
{
    for (const discord::Call &call : s.calls)
        if (call.channel_id == channel)
            return &call;
    return nullptr;
}

// Everyone in the room: those in voice, then those a call still rings.
std::vector<Face> faces_in(const discord::Snapshot &s, const std::string &channel)
{
    std::vector<Face> out;
    if (const auto seats = s.seats.find(channel); seats != s.seats.end())
        for (const discord::VoiceSeat &seat : seats->second)
        {
            discord::User who = person_for(s, seat.user_id);
            who.speaking = seat.speaking; // the seat knows (strangers have no User entry to flag)
            out.push_back({who, false, seat.muted, seat.deafened, seat.video, seat.stream || who.streaming});
        }
    if (const discord::Call *call = call_in(s, channel))
        for (const std::string &id : call->ringing)
            if (std::none_of(out.begin(), out.end(), [&](const Face &f) { return f.user.id == id; }))
                out.push_back({person_for(s, id), true, false, false, false, false});
    return out;
}

// The other person, while a call we started is still ringing them; empty otherwise.
std::string calling_who(const discord::Snapshot &s, const std::string &channel)
{
    const discord::Call *call = call_in(s, channel);
    if (!call)
        return {};
    for (const std::string &id : call->ringing)
        if (id != s.me.id)
            return person_for(s, id).name;
    return {};
}


// The connection pill's words.
std::string connection_text(const discord::Voice &v)
{
    switch (v.state)
    {
    case discord::VoiceState::idle:
        return "Not connected";
    case discord::VoiceState::joining:
        return "Joining…";
    case discord::VoiceState::connecting:
        return "Connecting…";
    case discord::VoiceState::securing:
        return "Securing…";
    case discord::VoiceState::connected:
        return v.ping_ms > 0 ? "Connected · " + std::to_string(v.ping_ms) + " ms" : std::string("Connected");
    case discord::VoiceState::error:
        return "Connection lost";
    }
    return {};
}

Color connection_dot(const discord::Voice &v)
{
    switch (v.state)
    {
    case discord::VoiceState::connected:
        return kOnline;
    case discord::VoiceState::error:
        return kDnd;
    case discord::VoiceState::idle:
        return kFaint;
    default:
        return kIdle;
    }
}

// A small round badge on a face: the icon drawn by icon on a ground-coloured disc.
template <typename Icon>
void badge(DrawList &list, float cx, float cy, float r, Icon icon)
{
    list.circle(cx, cy, r + 5.0f, kGround);
    list.circle(cx, cy, r, kRaisedHigh);
    icon(list, cx, cy, r * 1.25f);
}

// A monitor with its stand: the screen share the milestone does not have yet.
void monitor(DrawList &list, float cx, float cy, float s, Color c)
{
    list.bordered_rect({cx - s * 0.5f, cy - s * 0.4f, s, s * 0.66f}, s * 0.08f, Color::rgb(0, 0.0f), s * 0.07f, c);
    list.line(cx, cy + s * 0.26f, cx, cy + s * 0.44f, s * 0.07f, c);
    list.line(cx - s * 0.25f, cy + s * 0.44f, cx + s * 0.25f, cy + s * 0.44f, s * 0.07f, c);
}

// A face in the compact strip under the viewer: the picture, the speaking ring, the mute badge
// and the name; this console's own mute shows as a coral dot.
void draw_strip_face(DrawList &list, const Ink &ink, const Face &f, bool muted_for_me, float cx, float cy)
{
    if (f.ringing)
        list.push_opacity(0.5f);
    const bool speaking = f.user.speaking && !f.ringing;
    if (speaking)
        list.ring(cx, cy, kStripR + 5.0f, 4.0f, kCoral);
    discord::User face = f.user;
    face.voice_room.clear();
    avatar(list, ink, face, cx, cy, kStripR, false);
    if (f.muted)
        badge(list, cx + kStripR * 0.72f, cy + kStripR * 0.72f, 13.0f,
              [](DrawList &l, float x, float y, float s) { mic_off(l, x, y, s, kDim); });
    if (muted_for_me)
        list.circle(cx - kStripR * 0.72f, cy - kStripR * 0.72f, 9.0f, kCoral);
    ui::text(list, ink.fonts.semibold, fit(ink.fonts.semibold, f.user.name, 20.0f, kStripGap - 14.0f), cx,
             cy + kStripR + 26.0f, 20.0f, f.user.loading ? kFaint : kText, gfx::Align::center);
    if (f.ringing)
        list.pop_opacity();
}

discord::grid::Seat grid_seat(const Face &f)
{
    return {f.user.id, f.muted, f.deaf, f.user.speaking, f.ringing, f.video, f.stream};
}

// What user has on in our call: a camera, a share, both (discord/video_badge.hpp video_kind).
discord::VideoKind kind_of(const discord::Snapshot &s, const std::string &user)
{
    bool video = false, stream = false;
    if (const auto seats = s.seats.find(s.voice.channel_id); s.voice.active() && seats != s.seats.end())
        for (const discord::VoiceSeat &seat : seats->second)
            if (seat.user_id == user)
                video = seat.video, stream = seat.stream;
    const discord::User *u = discord::find_user(s, user);
    return discord::video_kind(s.voice.cameras.count(user) != 0, s.voice.screens.count(user) != 0,
                               stream || (u && u->streaming), video);
}
// Go Live (its own voice connection, asked for as "0<user>"), not a share over the call's.
bool live_of(const discord::Snapshot &s, const std::string &user)
{
    return discord::has_share(kind_of(s, user)) && !s.voice.screens.count(user);
}

// One mark at the top left of a tile: CAM grey, LIVE / SCREEN red. Returns the next one's x.
float tile_mark(DrawList &list, const Ink &ink, discord::VideoBadge b, float x, float y, float h)
{
    const char *word = discord::video_badge_text(b);
    const float size = h * 0.6f, w = ink.fonts.semibold.measure(word, size) + h * 0.8f;
    const Rect pill{x, y, w, h};
    list.rounded_rect(pill, h * 0.25f, b == discord::VideoBadge::cam ? kRaisedHigh : kDnd);
    ui::text(list, ink.fonts.semibold, word, pill.cx(), pill.cy() + size * 0.36f, size, kText, gfx::Align::center);
    return x + w + 8.0f;
}

// One participant's tile, as desktop draws it. Everything written sits on the picture, in the
// corners: the CAM / LIVE / SCREEN marks top left; deafened or muted and the name in one pill bottom
// left; this console's own mute or volume bottom right; a green outline while they speak.
// In the middle: their camera (cover-cropped, rounded), or for a screen share a monitor with
// "Screen share" and Watch (never its video), or the avatar.
void draw_tile(DrawList &list, const Ink &ink, const discord::Snapshot &s, const Face &f, const discord::grid::Tile &t,
               const discord::grid::Box &c, bool focused)
{
    const Rect r{c.x, c.y, c.w, c.h};
    if (t.ringing)
        list.push_opacity(0.5f);
    const float side = std::min(c.w, c.h);
    const float radius = std::min(kTileRadius, side * 0.12f), pad = std::clamp(side * 0.04f, 6.0f, 14.0f);
    list.rounded_rect(r, radius, Color::rgb(0x1a1c21));
    if (t.shows_video())
    {
        const auto th = s.thumbs.find(t.user_id);
        const discord::grid::Box v = discord::grid::video_box(c);
        const discord::grid::Box uv = discord::grid::cover_uv(th->second.width, th->second.height, v.w, v.h);
        list.image(th->second.texture, {v.x, v.y, v.w, v.h}, {uv.x, uv.y, uv.w, uv.h},
                   Color::rgb(0xffffff, t.still ? 0.6f : 1.0f), radius);
        if (t.still) // its last picture: a pause mark, top right, until its turn comes
        {
            const float h = std::clamp(side * 0.12f, 22.0f, 32.0f), cx = c.x + c.w - pad - h * 0.5f, cy = c.y + pad + h * 0.5f;
            list.circle(cx, cy, h * 0.5f, Color::rgb(0x0d0e12, 0.72f));
            for (const float dx : {-0.14f, 0.14f})
                list.line(cx + dx * h, cy - h * 0.18f, cx + dx * h, cy + h * 0.18f, h * 0.12f, kText);
        }
    }
    else if (t.shows_share())
    {
        const bool words = side >= 150.0f;
        const float glyph = std::clamp(side * 0.34f, 34.0f, 130.0f), text = std::clamp(side * 0.085f, 18.0f, 30.0f);
        const float cy = words ? c.cy() - text * 1.4f : c.cy();
        monitor(list, c.cx(), cy, glyph, kText);
        if (words)
        {
            ui::text(list, ink.fonts.semibold, "Screen share", c.cx(), cy + glyph * 0.5f + text * 1.2f, text, kText,
                     gfx::Align::center);
            const float w = ink.fonts.semibold.measure("Watch", text) + text * 1.8f, h = text * 1.6f;
            const Rect b{c.cx() - w * 0.5f, cy + glyph * 0.5f + text * 1.7f, w, h};
            list.rounded_rect(b, h * 0.5f, focused ? kCoral : kRaisedHigh);
            ui::text(list, ink.fonts.semibold, "Watch", b.cx(), b.cy() + text * 0.36f, text, focused ? kOnCoral : kText,
                     gfx::Align::center);
        }
    }
    else
    {
        discord::User face = f.user;
        face.voice_room.clear();
        const float ar = std::clamp(side * 0.27f, 22.0f, 120.0f);
        avatar(list, ink, face, c.cx(), c.cy(), ar, false);
        const char *note = t.ringing ? "Ringing…" : t.video_on ? "Camera on" : ""; // on, no frame yet (or video is Off)
        if (*note && side >= 200.0f)
            ui::text(list, ink.fonts.regular, note, c.cx(), c.cy() + ar + 32.0f, 22.0f, kDim, gfx::Align::center);
    }
    if (t.speaking) // desktop's green outline
        list.bordered_rect(r, radius, Color::rgb(0, 0.0f), 4.0f, kOnline);
    const float mark_h = std::clamp(side * 0.12f, 22.0f, 32.0f);
    float x = c.x + pad;
    if (t.share_badge() != discord::VideoBadge::none)
        x = tile_mark(list, ink, t.share_badge(), x, c.y + pad, mark_h);
    if (t.cam_badge())
        tile_mark(list, ink, discord::VideoBadge::cam, x, c.y + pad, mark_h);
    // This console's own mute or volume, bottom right; the name keeps clear of it.
    const float size = std::clamp(side * 0.08f, 17.0f, 26.0f), tag_h = size * 1.7f, tag_y = c.y + c.h - pad - tag_h;
    float right = c.x + c.w - pad;
    if (t.muted_for_me)
    {
        const float mr = tag_h * 0.5f, mx = right - mr, my = tag_y + mr;
        list.circle(mx, my, mr, kCoral);
        speaker(list, mx, my, mr * 1.1f, kOnCoral);
        list.line(mx - mr * 0.6f, my - mr * 0.6f, mx + mr * 0.6f, my + mr * 0.6f, 3.0f, kOnCoral);
        right -= tag_h + 8.0f;
    }
    else if (t.volume != 100)
    {
        const std::string pct = std::to_string(t.volume) + "%";
        const float ps = size * 0.8f, pw = ink.fonts.semibold.measure(pct, ps) + ps;
        const Rect p{right - pw, tag_y, pw, tag_h};
        list.rounded_rect(p, tag_h * 0.5f, kRaisedHigh);
        ui::text(list, ink.fonts.semibold, pct, p.cx(), p.cy() + ps * 0.36f, ps, kText, gfx::Align::center);
        right -= pw + 8.0f;
    }
    // Deafened (as desktop, over muted) or muted, then the name.
    const float icon = t.deafened || t.muted ? size * 1.35f : 0.0f;
    const float room = right - (c.x + pad) - size - icon;
    if (room > size)
    {
        const std::string name = fit(ink.fonts.semibold, f.user.name, size, room);
        const Rect tag{c.x + pad, tag_y, ink.fonts.semibold.measure(name, size) + size + icon, tag_h};
        list.rounded_rect(tag, tag_h * 0.5f, Color::rgb(0x0d0e12, 0.72f));
        const float ix = tag.x + size * 0.5f + size * 0.5f;
        if (t.deafened)
            headphones(list, ix, tag.cy(), size * 1.1f, kDnd, true);
        else if (t.muted)
            mic_off(list, ix, tag.cy(), size * 1.1f, kDnd);
        ui::text(list, ink.fonts.semibold, name, tag.x + size * 0.5f + icon, tag.cy() + size * 0.36f, size,
                 f.user.loading ? kFaint : kText);
    }
    if (t.ringing)
        list.pop_opacity();
}

// The viewer's words over a missing picture, and the quality selector with its line under it.
void draw_watch_state(DrawList &list, const Ink &ink, discord::VideoViewer::State state, const Rect &pic, float y)
{
    using VState = discord::VideoViewer::State;
    const char *words = discord::video_state_text(state);
    if (!*words)
        return;
    ui::text(list, ink.fonts.semibold, words, pic.cx(), y, 34.0f, state == VState::ended ? kText : kDim,
             gfx::Align::center);
    if (state == VState::disabled)
        ui::text(list, ink.fonts.regular, "Turn on video decoding (video_decode) to watch", pic.cx(), y + 44.0f,
                 23.0f, kFaint, gfx::Align::center);
}
// A camera without a picture yet: the tile's ground, their avatar and name. Returns the words' baseline.
float draw_watch_placeholder(DrawList &list, const Ink &ink, const discord::User &who, const Rect &pic, float radius)
{
    list.rounded_rect(pic, radius, Color::rgb(0x1a1c21));
    const float r = std::min(150.0f, pic.h * 0.16f), cy = pic.cy() - r * 0.9f;
    discord::User face = who;
    face.voice_room.clear();
    avatar(list, ink, face, pic.cx(), cy, r, false);
    ui::text(list, ink.fonts.semibold, fit(ink.fonts.semibold, who.name, 36.0f, pic.w * 0.6f), pic.cx(), cy + r + 52.0f,
             36.0f, who.loading ? kFaint : kText, gfx::Align::center);
    return cy + r + 102.0f;
}
// Full screen on a camera: the tile's green outline while they speak, and who else is talking.
void draw_watch_speaking(DrawList &list, const Ink &ink, const std::vector<Face> &people, const std::string &watched)
{
    std::string others;
    for (const Face &f : people)
    {
        if (!f.user.speaking || f.ringing)
            continue;
        if (f.user.id == watched)
            list.bordered_rect({8.0f, 8.0f, 1904.0f, 1064.0f}, 0.0f, Color::rgb(0, 0.0f), 8.0f, kOnline);
        else
            others += (others.empty() ? "" : ", ") + f.user.name;
    }
    if (others.empty())
        return;
    others = fit(ink.fonts.semibold, others, 24.0f, 600.0f);
    const float w = ink.fonts.semibold.measure(others, 24.0f) + 64.0f;
    const Rect tag{1920.0f - 44.0f - w, 44.0f, w, 48.0f};
    list.rounded_rect(tag, 24.0f, Color::rgb(0x0d0e12, 0.72f));
    list.circle(tag.x + 24.0f, tag.cy(), 8.0f, kOnline);
    ui::text(list, ink.fonts.semibold, others, tag.x + 44.0f, tag.cy() + 9.0f, 24.0f, kText);
}
// Auto | 720p | 1080p, its bottom left at (x, bottom).
void draw_quality(DrawList &list, const Ink &ink, int picked, const std::string &note, float x, float bottom)
{
    constexpr float kSeg = 92.0f, kH = 44.0f;
    const Rect bar{x, bottom - kH, 3.0f * kSeg + 8.0f, kH};
    list.rounded_rect(bar, kH * 0.5f, Color::rgb(0x0d0e12, 0.72f));
    for (int i = 0; i < 3; ++i)
    {
        const int q = discord::kWatchQualities[i];
        const Rect seg{bar.x + 4.0f + static_cast<float>(i) * kSeg, bar.y + 4.0f, kSeg, kH - 8.0f};
        if (q == picked)
            list.rounded_rect(seg, seg.h * 0.5f, kCoral);
        ui::text(list, ink.fonts.semibold, discord::watch_quality_text(q), seg.cx(), seg.cy() + 8.0f, 21.0f,
                 q == picked ? kOnCoral : kDim, gfx::Align::center);
    }
    if (!note.empty())
        ui::text(list, ink.fonts.regular, note, bar.x + 6.0f, bar.y - 14.0f, 19.0f, kDim);
}

// Whether the sheet offers Moderator actions for user (a server call, rights from the guild's bits).
bool sheet_mod(const discord::Snapshot &s, const std::string &channel, const std::string &user)
{
    for (const discord::Guild &g : s.guilds)
        for (const discord::Room &r : g.rooms)
            if (r.id == channel)
                return ModSheet::offers(s, g.id, user);
    return false;
}

std::string guild_of_room(const discord::Snapshot &s, const std::string &channel)
{
    for (const discord::Guild &g : s.guilds)
        for (const discord::Room &r : g.rooms)
            if (r.id == channel)
                return g.id;
    return {};
}

} // namespace

std::vector<discord::grid::Tile> call_tiles(const discord::Snapshot &s, const std::string &channel,
                                            const discord::VideoBadges &badges)
{
    std::vector<discord::grid::Tile> out;
    for (const Face &f : faces_in(s, channel))
        out.push_back(discord::grid::tile_for(s, grid_seat(f), badges));
    return out;
}

namespace
{
// The page of the grid that is shown, of everyone in the call.
struct PageView
{
    std::vector<Face> everyone, people;             // people: on this page, in its order
    std::vector<discord::grid::Tile> tiles;         // theirs
    int page = 0, pages = 1, cameras = 0;           // cameras: in the whole call
    std::string speaking;                           // who talks on other pages
    int page_of(const std::string &user) const      // -1: not in the call
    {
        for (std::size_t i = 0; i < everyone.size(); ++i)
            if (everyone[i].user.id == user)
                return static_cast<int>(i) / discord::pages::kPageTiles;
        return -1;
    }
    std::vector<std::string> ids(int of) const
    {
        std::vector<std::string> out;
        const int from = discord::pages::first(of), n = discord::pages::size(of, static_cast<int>(everyone.size()));
        for (int i = from; i < from + n; ++i)
            out.push_back(everyone[static_cast<std::size_t>(i)].user.id);
        return out;
    }
};
PageView page_view(const discord::Snapshot &s, const std::string &channel, const discord::VideoBadges &badges, int page)
{
    PageView v;
    const std::vector<Face> faces = faces_in(s, channel);
    const std::vector<discord::grid::Tile> tiles = call_tiles(s, channel, badges);
    const int n = static_cast<int>(faces.size());
    v.pages = discord::pages::count(n);
    v.page = discord::pages::clamp(page, n);
    const std::vector<int> order = discord::pages::order(tiles);
    for (int at = 0; at < n; ++at)
    {
        const Face &f = faces[static_cast<std::size_t>(order[static_cast<std::size_t>(at)])];
        const discord::grid::Tile &t = tiles[static_cast<std::size_t>(order[static_cast<std::size_t>(at)])];
        v.everyone.push_back(f);
        v.cameras += t.video_on && !t.ringing;
        if (at / discord::pages::kPageTiles == v.page)
            v.people.push_back(f), v.tiles.push_back(t);
        else if (t.speaking)
            v.speaking += (v.speaking.empty() ? "" : ", ") + f.user.name;
    }
    return v;
}
} // namespace

// Someone else's camera is on in the shown room: L1 opens it full screen.
static bool camera_opens(const discord::Snapshot &s, const std::string &channel, const std::string &user)
{
    if (user == s.me.id)
        return false;
    for (const discord::grid::Tile &t : call_tiles(s, channel, {}))
        if (t.user_id == user)
            return t.opens_camera();
    return false;
}

PersonActions person_actions(const discord::Snapshot &s, const std::string &user_id)
{
    PersonActions a;
    const discord::User *u = discord::find_user(s, user_id);
    if (user_id == s.me.id)
        a.friend_label = "You";
    else if (u && u->is_friend)
        a.friend_label = "Friends";
    else if (s.requests_out.count(user_id))
        a.friend_label = "Request sent";
    else if (s.requests_in.count(user_id))
        a.friend_label = "Wants to be friends"; // accepting stays Discord's own screen for now
    else
    {
        a.friend_label = "Add friend";
        a.can_add_friend = true;
    }
    a.can_message = user_id != s.me.id && !user_id.empty();
    return a;
}

int sheet_rows(const discord::Snapshot &s, const std::string &user_id)
{
    // Watch stream for a camera, a screen share, or Go Live (the LIVE / SCREEN badge).
    return kind_of(s, user_id) != discord::VideoKind::none ? kSheetRows + 1 : kSheetRows;
}

discord::grid::Box grid_area(const discord::Snapshot &s, const std::string &channel)
{
    const discord::Voice &v = s.voice;
    const bool line = v.active() && v.channel_id == channel &&
                      (v.state == discord::VoiceState::error || (!v.broadcast.empty() && v.broadcast != "off"));
    const float top = line ? kGridTopLine : kGridTop;
    return {kGridX, top, 1920.0f - 2.0f * kGridX, kGridBottom - top};
}

Rect viewer_band()
{
    return {kMargin, kBandY, 1920.0f - 2.0f * kMargin, kBandH};
}

Rect viewer_picture(const Rect &band, int width, int height)
{
    const Rect area = band.inset(16.0f);
    const float aspect = width > 0 && height > 0 ? static_cast<float>(width) / static_cast<float>(height) : 16.0f / 9.0f;
    float w = area.w, h = area.w / aspect;
    if (h > area.h)
        h = area.h, w = area.h * aspect;
    return {area.cx() - w * 0.5f, area.cy() - h * 0.5f, w, h};
}

Profile profile_of(const discord::Snapshot &s, const std::string &user_id, const std::string &channel)
{
    Profile p;
    const discord::User u = person_for(s, user_id);
    p.loading = u.loading;
    p.name = u.name;
    if (!u.username.empty() && u.username != u.name)
        p.username = "@" + u.username;
    else if (!u.username.empty())
        p.username = "@" + u.username;
    // Presence is known for friends (and us); for others Discord sends none to this client.
    if (u.is_friend || user_id == s.me.id)
        switch (u.presence)
        {
        case discord::Presence::online: p.status = "Online"; break;
        case discord::Presence::idle: p.status = "Idle"; break;
        case discord::Presence::dnd: p.status = "Do Not Disturb"; break;
        case discord::Presence::offline: p.status = "Offline"; break;
        }
    p.custom_status = u.custom_status;
    if (u.presence != discord::Presence::offline)
        p.activity = hub::activity_words(u);
    for (const discord::Guild &g : s.guilds)
        for (const discord::Room &r : g.rooms)
            if (r.id == channel)
                p.place = "In " + r.name + " · " + g.name;
    if (p.place.empty())
        p.place = "In this call";
    return p;
}

std::string room_title(const discord::Snapshot &s, const std::string &channel)
{
    if (s.voice.active() && s.voice.channel_id == channel && !s.voice.room_name.empty())
        return s.voice.room_name;
    for (const discord::Guild &g : s.guilds)
        for (const discord::Room &r : g.rooms)
            if (r.id == channel)
                return r.name;
    for (const auto &[user_id, dm] : s.dm_by_user)
        if (dm == channel)
            if (const discord::User *u = discord::find_user(s, user_id))
                return u->name;
    if (const discord::Call *call = call_in(s, channel); call && !call->peer_id.empty())
        return person_for(s, call->peer_id).name;
    return "Voice";
}

void VoiceRoom::open(const std::string &channel_id)
{
    channel_ = channel_id;
    focus_ = kMute;
    watch_feed_.clear();
    watching_.clear(); // a fresh visit starts without the viewer (the client stops on its own)
    watch_notice_ = 0.0f;
    watch_quality_ = VWATCH_AUTO;
    watch_full_ = watch_camera_ = watch_grid_ = false;
    audio_open_ = audio_list_ = relay_prompt_ = false;
    held_notice_ = 0.0f;
    person_ = -1;
    page_ = 0;
    page_ids_.clear();
    turns_.reset();
    sheet_ = false;
}

bool VoiceRoom::update(const discord::Snapshot &s, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback,
                       std::vector<discord::Request> &requests)
{
    const discord::Voice &v = s.voice;
    const bool live = v.active();
    relay_notice_ = std::max(0.0f, relay_notice_ - dt);
    held_notice_ = std::max(0.0f, held_notice_ - dt);
    auto scan_audio = [&] { // the panel opened, or Square: one USB scan now, not at the next poll
        discord::Request r;
        r.kind = discord::Request::Kind::audio_scan;
        requests.push_back(r);
    };
    watch_notice_ = std::max(0.0f, watch_notice_ - dt);
    // The video badges: every face of the shown room, from cameras, screens and Go Live.
    badge_clock_ms_ += static_cast<std::int64_t>(dt * 1000.0f);
    for (const Face &f : faces_in(s, v.active() ? v.channel_id : channel_))
    {
        discord::VideoBadges::In in;
        in.camera = v.cameras.count(f.user.id) != 0;
        in.screen = v.screens.count(f.user.id) != 0;
        in.live = f.stream;
        badges_.update(f.user.id, in, badge_clock_ms_);
    }
    // The viewer: asked for every frame while it is up (the client stops fetching by itself when
    // these stop coming, whichever way the screen was left); Close or leaving says so at once.
    auto watch = [&](const std::string &user, bool camera = false) {
        // Chosen when it opens: their share when they have one on, unless their camera was asked for.
        if (user != watching_ || user.empty() || (camera && !watch_camera_))
        {
            watch_camera_ = !user.empty() && (camera || !discord::has_share(kind_of(s, user)));
            watch_feed_ = discord::watch_feed(user, !user.empty() && !watch_camera_ && live_of(s, user));
        }
        watching_ = user;
        watch_full_ = watch_full_ && !user.empty();
        discord::Request r;
        r.kind = discord::Request::Kind::video_watch;
        r.user_id = watch_feed_;
        r.value = discord::watch_ask(watch_quality_, watch_full_); // client: VideoViewer::set_quality
        requests.push_back(r);
    };
    if (!watching_.empty())
        watch(watching_);
    if (mod_.active()) // the moderator sheet over the call takes the input
    {
        mod_.update(s, input, badge_clock_ms_, feedback, requests);
        return true;
    }
    if (s.overlay_pick.seq != relay_seen_)
    {
        relay_seen_ = s.overlay_pick.seq;
        // Only a pick this app sent: the core keeps the last result for its whole run.
        if (relay_wait_ && s.overlay_pick.result == "failed") relay_notice_ = 5.0f;
        relay_wait_ = false;
    }
    if (relay_wait_ && s.relay_pick_reply != relay_reply_ && !s.relay_pick_error.empty())
    {
        relay_wait_ = false;
        relay_notice_ = 5.0f;
    }
    if (s.overlay_pick.result == "failed" && relay_pending_)
    {
        // A pending pick can finish without changing its sequence.
        relay_notice_ = 5.0f;
    }
    relay_pending_ = s.overlay_pick.result == "pending";
    if (relay_prompt_)
    {
        if (input.is_pressed(Action::back))
        {
            relay_prompt_ = false;
            feedback.play(hui::audio::Cue::modal_close);
        }
        else if (input.is_pressed(Action::confirm))
        {
            discord::Request r;
            r.kind = discord::Request::Kind::relay_pick;
            r.content = relay_input_ ? "input" : "output";
            requests.push_back(r);
            // then the exact device picked (TV / console, Controller, ...): the relay alone is "TV / Controller"
            for (const auto &[key, value] : discord::call_device_prefs(relay_input_, relay_device()))
            {
                discord::Request p;
                p.kind = discord::Request::Kind::set_pref;
                p.content = key;
                p.value = value;
                requests.push_back(p);
            }
            relay_reply_ = s.relay_pick_reply;
            relay_wait_ = true;
            relay_prompt_ = false;
            relay_notice_ = 0.0f;
            feedback.play(hui::audio::Cue::toggle);
        }
        return true;
    }
    if (audio_open_)
    {
        const bool input_device = audio_row_ == 0;
        const auto devices = discord::call_devices(s, input_device);
        audio_at_ = std::clamp(audio_at_, 0, static_cast<int>(devices.size()) - 1);
        if (input.is_pressed(Action::back))
        {
            if (audio_list_) audio_list_ = false;
            else audio_open_ = false;
            feedback.play(hui::audio::Cue::back);
        }
        else if (input.nav == Direction::up || input.nav == Direction::down)
        {
            const int move = input.nav == Direction::down ? 1 : -1;
            if (audio_list_) audio_at_ = (audio_at_ + move + devices.size()) % devices.size();
            else audio_row_ ^= 1;
            held_notice_ = 0.0f;
            feedback.play(hui::audio::Cue::focus);
        }
        else if (input.is_pressed(Action::west))
        {
            scan_audio();
            feedback.play(hui::audio::Cue::select);
        }
        else if (input.is_pressed(Action::confirm))
        {
            if (!audio_list_)
            {
                audio_list_ = true;
                audio_at_ = discord::call_device_selected(s, input_device, devices);
            }
            else
            {
                const auto &d = devices[audio_at_];
                if (!d.selectable) // listed for information: say why, change nothing
                {
                    held_note_ = discord::device_held_note(d, input_device, s.prefs.usb_headset);
                    held_notice_ = 6.0f;
                    feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
                    return true;
                }
                if (relay_wait_ || s.overlay_pick.result == "pending") return true;
                // The PS5's own ports (TV / console, Controller, ...) play through the overlay's relay.
                const bool console_port = input_device ? d.device == AUDIO_IN_CONTROLLER
                                                       : d.device == AUDIO_OUT_TV || d.device == AUDIO_OUT_CONTROLLER ||
                                                             d.device == AUDIO_OUT_PAD_SPEAKER;
                if (console_port && !s.prefs.overlay)
                {
                    relay_device() = d;
                    relay_prompt_ = true;
                    relay_input_ = input_device;
                    audio_list_ = false;
                    audio_at_ = discord::call_device_selected(s, input_device, devices);
                    feedback.play(hui::audio::Cue::focus);
                    return true;
                }
                auto pref = [&](const char *key, int value) {
                    discord::Request r;
                    r.kind = discord::Request::Kind::set_pref;
                    r.content = key;
                    r.value = value;
                    requests.push_back(r);
                };
                // Same prefs as Settings > Voice: the USB id, the older keys, then the device itself.
                for (const auto &[key, value] : discord::call_device_prefs(input_device, d))
                    pref(key, value);
                audio_list_ = false;
                feedback.play(hui::audio::Cue::toggle);
            }
        }
        return true;
    }
    if (v.backend != "remote_play")
        need_pair_ = need_replug_ = false;
    if (need_pair_) // the note over the room: Cross opens Settings, Circle closes it
    {
        if (input.is_pressed(Action::confirm))
        {
            need_pair_ = false;
            open_settings_ = true;
        }
        else if (input.is_pressed(Action::back))
        {
            need_pair_ = false;
            feedback.play(hui::audio::Cue::modal_close);
        }
        return true;
    }
    auto go_live = [&](bool on) {
        discord::Request r;
        r.kind = discord::Request::Kind::voice_broadcast;
        r.on = on;
        requests.push_back(r);
    };
    if (need_replug_) // the question over the room: Cross goes live anyway, Circle waits
    {
        if (input.is_pressed(Action::confirm))
        {
            need_replug_ = false;
            go_live(true);
            feedback.play(hui::audio::Cue::toggle);
        }
        else if (input.is_pressed(Action::back))
        {
            need_replug_ = false;
            feedback.play(hui::audio::Cue::modal_close);
        }
        return true;
    }
    auto set = [&](bool mute, bool deaf) {
        discord::Request r;
        r.kind = discord::Request::Kind::voice_set;
        r.mute = mute;
        r.deaf = deaf;
        requests.push_back(r);
        feedback.play(hui::audio::Cue::toggle);
    };
    // The people: Up from the controls, those on the page shown in the grid's order. Cross opens a
    // person's sheet.
    const std::string shown = v.active() ? v.channel_id : channel_;
    PageView view = page_view(s, shown, badges_, page_);
    if (person_ >= 0 && person_ < static_cast<int>(page_ids_.size())) // the focus stays on its person
    {
        const std::string &user = page_ids_[static_cast<std::size_t>(person_)];
        if (const int at = view.page_of(user); at >= 0)
        {
            if (at != view.page)
                view = page_view(s, shown, badges_, at);
            const std::vector<std::string> ids = view.ids(at);
            person_ = static_cast<int>(std::find(ids.begin(), ids.end(), user) - ids.begin());
        }
    }
    page_ = view.page;
    page_ids_ = view.ids(page_);
    const std::vector<Face> &people = view.people;
    const bool strip = !watching_.empty(); // the viewer is up: one row of faces under it
    const discord::grid::Layout grid = discord::grid::layout(static_cast<int>(people.size()), grid_area(s, shown));
    const int reachable = strip ? static_cast<int>(people.size()) : grid.shown;
    // The grid's video plan for the client (discord/call_grid.hpp plan): the cameras on the page that
    // have a turn (call_pages.hpp), each at the tier its size needs. Sent when it changes and once a
    // second; "" hands tile choice back to the client (not connected, screen left). With the viewer up
    // the same cameras stay, small, so the grid is there when it closes.
    {
        std::string plan;
        if (v.state == discord::VoiceState::connected && v.channel_id == shown)
        {
            if (!strip)
                turns_.update(view.tiles, person_, badge_clock_ms_);
            std::vector<discord::grid::Want> wants =
                discord::grid::plan(grid, view.tiles, strip ? -1 : person_, &turns_.live());
            for (discord::grid::Want &w : wants)
                if (strip)
                    w.tier = 0, w.max_w = discord::grid::kTiers[0].w, w.max_h = discord::grid::kTiers[0].h;
            plan = discord::grid::encode_plan(wants);
        }
        if (plan != plan_sent_ || (!plan.empty() && badge_clock_ms_ - plan_at_ >= 1000))
        {
            discord::UiAction a;
            a.kind = discord::UiAction::Kind::video_tiles;
            a.text = plan;
            discord::Request r;
            if (discord::to_request(a, r)) // an unpatched client picks tiles by itself (first four cameras)
                requests.push_back(r);
            plan_sent_ = plan;
            plan_at_ = badge_clock_ms_;
        }
    }
    // L1 on a camera's tile or card: that camera in the viewer, full screen at once.
    auto open_camera = [&](const std::string &user) {
        if (s.prefs.video_decode <= 0 || s.prefs.video_mode <= 0) // video off: say why, nothing asked
        {
            watch_notice_ = 4.0f;
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            return;
        }
        watch_grid_ = !strip; // over the viewer's band, closing goes back to the band
        watch_full_ = true;
        watch(user, true);
        sheet_ = false;
        feedback.play(hui::audio::Cue::open);
    };
    if (sheet_)
    {
        watch_full_ = false;
        const discord::UserAudio audio = v.audio_of(sheet_user_);
        const PersonActions actions = person_actions(s, sheet_user_);
        const bool mod_row = sheet_mod(s, shown, sheet_user_);
        const int rows = sheet_rows(s, sheet_user_) + (mod_row ? 1 : 0);
        sheet_row_ = std::min(sheet_row_, rows - 1); // their camera went off under the cursor
        auto send = [&](int volume, bool muted) {
            discord::Request r;
            r.kind = discord::Request::Kind::voice_user;
            r.user_id = sheet_user_;
            r.value = std::clamp(volume, 0, 200);
            r.mute = muted;
            requests.push_back(r);
        };
        if (input.is_pressed(Action::back) ||
            view.page_of(sheet_user_) < 0)
        {
            sheet_ = false; // closed, or they left the call
            feedback.play(hui::audio::Cue::modal_close);
        }
        else if (input.nav == Direction::up || input.nav == Direction::down)
        {
            const int next = sheet_row_ + (input.nav == Direction::down ? 1 : -1);
            if (next >= 0 && next < rows)
            {
                sheet_row_ = next;
                feedback.play(hui::audio::Cue::focus);
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        }
        else if (sheet_row_ == 1 && (input.nav == Direction::left || input.nav == Direction::right))
        {
            // 10 % a press; 0 and 200 are the ends.
            const int next = std::clamp(audio.volume + (input.nav == Direction::right ? 10 : -10), 0, 200);
            if (next != audio.volume)
            {
                send(next, audio.muted);
                feedback.play(hui::audio::Cue::focus, 0.8f + static_cast<float>(next) / 400.0f);
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        }
        else if (input.is_pressed(Action::page_prev) && camera_opens(s, shown, sheet_user_))
            open_camera(sheet_user_);
        else if (input.is_pressed(Action::confirm))
        {
            if (sheet_row_ == 0)
            {
                send(audio.volume, !audio.muted);
                feedback.play(hui::audio::Cue::toggle);
            }
            else if (sheet_row_ == 1 && audio.volume != 100) // Cross on the slider: back to 100 %
            {
                send(100, audio.muted);
                feedback.play(hui::audio::Cue::toggle);
            }
            else if (sheet_row_ == 2 && actions.can_add_friend)
            {
                discord::Request r;
                r.kind = discord::Request::Kind::add_friend;
                r.user_id = sheet_user_;
                requests.push_back(r);
                feedback.play(hui::audio::Cue::select);
            }
            else if (sheet_row_ == 3 && actions.can_message) // the app opens their DM (take_message)
            {
                message_user_ = sheet_user_;
                sheet_ = false;
                feedback.play(hui::audio::Cue::open);
            }
            else if (mod_row && sheet_row_ == rows - 1) // Moderator actions: the sheet over the call
            {
                mod_.open(s, guild_of_room(s, shown), sheet_user_);
                sheet_ = false;
                feedback.play(hui::audio::Cue::modal_open);
            }
            else if (sheet_row_ == kWatchRow && sheet_rows(s, sheet_user_) > kWatchRow)
            {
                if (watching_ == sheet_user_) // Stop watching
                {
                    watch({});
                    sheet_ = false;
                    feedback.play(hui::audio::Cue::modal_close);
                }
                else if (s.prefs.video_decode <= 0 || s.prefs.video_mode <= 0) // video off: say why, nothing asked
                {
                    watch_notice_ = 4.0f;
                    feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
                }
                else
                {
                    watch(sheet_user_);
                    sheet_ = false;
                    feedback.play(hui::audio::Cue::open);
                }
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        }
        return true;
    }
    // The pages: R2 the next, L2 the one before, round and round (also under the viewer's band).
    if (view.pages > 1 && !(strip && watch_full_) &&
        (input.is_pressed(Action::jump_next) || input.is_pressed(Action::jump_prev)))
    {
        page_ = (view.page + (input.is_pressed(Action::jump_next) ? 1 : view.pages - 1)) % view.pages;
        page_ids_ = view.ids(page_);
        person_ = person_ >= 0 ? 0 : -1;
        feedback.play(hui::audio::Cue::focus, 1.04f);
        return true;
    }
    // The viewer: R1 picks the quality, L1 fills the screen; full screen takes the rest of the input.
    if (strip && input.is_pressed(Action::page_next))
    {
        watch_quality_ = discord::next_watch_quality(watch_quality_);
        feedback.play(hui::audio::Cue::toggle);
        return true;
    }
    if (strip && watch_full_ && watch_grid_ && (input.is_pressed(Action::page_prev) || input.is_pressed(Action::back)))
    {
        // Back to the grid, on their tile wherever it is now (people come and go); gone: the nearest.
        if (const int at = view.page_of(watching_); at >= 0)
        {
            page_ = at;
            page_ids_ = view.ids(at);
            person_ = static_cast<int>(std::find(page_ids_.begin(), page_ids_.end(), watching_) - page_ids_.begin());
        }
        person_ = std::min(person_, static_cast<int>(page_ids_.size()) - 1);
        watch_grid_ = false;
        watch({});
        feedback.play(hui::audio::Cue::back);
        return true;
    }
    if (strip && (input.is_pressed(Action::page_prev) || (watch_full_ && input.is_pressed(Action::back))))
    {
        watch_full_ = !watch_full_;
        feedback.play(watch_full_ ? hui::audio::Cue::open : hui::audio::Cue::back);
        return true;
    }
    if (strip && watch_full_)
    {
        if (input.is_pressed(Action::west) && live)
            set(!(v.muted || v.system_mute), v.deafened);
        if (input.is_pressed(Action::north) && live)
            set(v.muted || v.system_mute, !v.deafened);
        return true;
    }
    const int cols = strip ? face_cols(true) : std::max(1, grid.cols);
    if (person_ >= 0)
    {
        person_ = std::min(person_, reachable - 1);
        if (!strip && person_ >= 0 && input.is_pressed(Action::page_prev))
        {
            const std::string user = people[static_cast<std::size_t>(person_)].user.id;
            if (camera_opens(s, shown, user))
            {
                open_camera(user);
                return true;
            }
        }
        const bool off_bottom = strip ? person_ + cols >= reachable : discord::grid::move(grid, person_, 0, 1) < 0;
        if (person_ < 0 || input.is_pressed(Action::back) || (input.nav == Direction::down && off_bottom))
        {
            person_ = -1; // back to the controls
            feedback.play(hui::audio::Cue::focus, 0.96f);
            return true;
        }
        int next = person_;
        if (input.nav == Direction::left)
            next = person_ - 1;
        else if (input.nav == Direction::right)
            next = person_ + 1;
        else if (input.nav == Direction::up)
            next = person_ - cols;
        else if (input.nav == Direction::down)
            next = std::min(person_ + cols, reachable - 1);
        if (!strip && input.nav != Direction::none) // the grid: reading order across, columns up and down
        {
            const int dx = input.nav == Direction::left ? -1 : input.nav == Direction::right ? 1 : 0;
            const int dy = input.nav == Direction::up ? -1 : input.nav == Direction::down ? 1 : 0;
            next = discord::grid::move(grid, person_, dx, dy);
            if (next >= reachable) // onto the "+N" tile: stay on a person
                next = dy > 0 ? reachable - 1 : person_;
            if (next == person_ && dx != 0)
                next = person_ + dx; // at an end: the error cue below
        }
        if (next != person_)
        {
            if (next >= 0 && next < reachable)
            {
                person_ = next;
                feedback.play(hui::audio::Cue::focus, 1.0f + 0.02f * static_cast<float>(next % cols));
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        }
        if (input.is_pressed(Action::confirm))
        {
            const Face &f = people[static_cast<std::size_t>(person_)];
            if (f.user.id == s.me.id || f.ringing) // nothing to do to ourselves or a ring
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            else
            {
                sheet_ = true;
                sheet_user_ = f.user.id;
                // A screen share's tile says Watch: its card opens on that row.
                sheet_row_ = !strip && kind_of(s, f.user.id) == discord::VideoKind::share ? kWatchRow : 0;
                feedback.play(hui::audio::Cue::modal_open);
            }
        }
        if (input.is_pressed(Action::west) && live)
            set(!(v.muted || v.system_mute), v.deafened);
        if (input.is_pressed(Action::north) && live)
            set(v.muted || v.system_mute, !v.deafened);
        return true;
    }
    if (input.nav == Direction::up && reachable > 0)
    {
        // Into the faces: the first tile (reading order), as desktop's Tab order starts.
        person_ = 0;
        feedback.play(hui::audio::Cue::focus, 1.04f);
        return true;
    }
    if (input.is_pressed(Action::back) && !watching_.empty()) // Circle closes the viewer first
    {
        watch({});
        feedback.play(hui::audio::Cue::modal_close);
        return true;
    }
    if (input.is_pressed(Action::back))
    {
        feedback.play(hui::audio::Cue::back);
        return false; // the call goes on, on the screen behind
    }
    if (input.nav == Direction::left || input.nav == Direction::right)
    {
        int next = focus_ + (input.nav == Direction::right ? 1 : -1);
        if (next >= 0 && next < kControls)
        {
            focus_ = next;
            feedback.play(hui::audio::Cue::focus, 1.0f + 0.02f * static_cast<float>(focus_));
        }
        else
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
    }
    if (input.is_pressed(Action::west) && live)
        set(!(v.muted || v.system_mute), v.deafened);
    if (input.is_pressed(Action::north) && live)
        set(v.muted || v.system_mute, !v.deafened); // keep the system mute as is
    if (false && input.is_pressed(Action::page_prev) && live) // parked with controller audio
    {
        discord::Request r;
        r.kind = discord::Request::Kind::voice_output;
        r.tv = !v.output_tv;
        requests.push_back(r);
        feedback.play(hui::audio::Cue::toggle);
    }
    if (input.is_pressed(Action::confirm))
    {
        if (focus_ == kMute && live)
            set(!(v.muted || v.system_mute), v.deafened);
        else if (focus_ == kDeafen && live)
            set(v.muted || v.system_mute, !v.deafened); // keep the system mute as is
        else if (focus_ == kAudio)
        {
            audio_open_ = true;
            scan_audio();
            audio_list_ = false;
            audio_row_ = 0;
            feedback.play(hui::audio::Cue::modal_open);
        }
        else if (focus_ == kShare && live && v.backend == "remote_play" && !v.paired &&
                 v.broadcast != "live" && v.broadcast != "starting")
        {
            need_pair_ = true;
            feedback.play(hui::audio::Cue::modal_open);
        }
        else if (focus_ == kShare && live && v.backend == "remote_play" &&
                 v.broadcast != "live" && v.broadcast != "starting" &&
                 (v.replug == "replug" || v.replug == "unknown"))
        {
            need_replug_ = true;
            feedback.play(hui::audio::Cue::modal_open);
        }
        else if (focus_ == kShare && live)
        {
            go_live(v.broadcast != "live" && v.broadcast != "starting");
            feedback.play(hui::audio::Cue::toggle);
        }
        else if (focus_ == kLeave)
        {
            if (!watching_.empty())
                watch({});
            discord::Request r;
            r.kind = discord::Request::Kind::voice_leave;
            requests.push_back(r);
            feedback.play(hui::audio::Cue::back);
            return false;
        }
    }
    return true;
}

void VoiceRoom::draw(const discord::Snapshot &s, DrawList &list) const
{
    const discord::Voice &v = s.voice;
    const bool muted = v.muted || v.system_mute;
    const std::string channel = v.active() ? v.channel_id : channel_;
    const bool dm = v.active() ? v.dm() : call_in(s, channel) != nullptr;
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, kGround);

    // Title and what the room is doing.
    ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, room_title(s, channel), 60.0f, 1200.0f), kMargin,
             kTitleBaseline, 60.0f, kText);
    const std::string calling = calling_who(s, channel);
    const bool here = v.active() && v.channel_id == channel;
    if (!calling.empty())
        ui::text(list, ink_.fonts.regular, "Calling " + calling + "…", kMargin, 150.0f, 28.0f, kDim);
    else if (here)
    {
        list.circle(kMargin + 9.0f, 140.0f, 9.0f, kCoral);
        // The call timer from this app's own clock (call_clock.hpp): ticks every second by itself.
        const std::string timer = discord::call_timer(v, discord::steady_now_ms());
        const std::string line = std::to_string(v.member_count) + (dm ? " in call" : " in voice") +
                                 (timer.empty() ? std::string() : " · " + timer);
        ui::text(list, ink_.fonts.regular, line, kMargin + 28.0f, 150.0f, 28.0f, kDim);
        if (v.state == discord::VoiceState::connected)
        {
            // The meter sits after the line: "Mic" then the bar.
            const float x = kMargin + 28.0f + ink_.fonts.regular.measure(line, 28.0f) + 40.0f;
            ui::text(list, ink_.fonts.regular, "Mic", x, 150.0f, 24.0f, kDim);
            mic_meter(list, x + 66.0f, 143.0f, 200.0f, v.mic_level, muted);
        }
    }
    else
        ui::text(list, ink_.fonts.regular, "Not in voice", kMargin, 150.0f, 28.0f, kDim);
    if (here && v.state == discord::VoiceState::error)
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, v.error, 26.0f, 1300.0f), kMargin, 196.0f, 26.0f,
                 kDnd);
    else if (here && !v.broadcast.empty() && v.broadcast != "off")
    {
        // Go Live: what it is doing, or why it stopped.
        const bool failed = v.broadcast == "error";
        const std::string line = v.broadcast == "live" && v.effective_owner == "remote_play"
                                     ? "Live · controller mic, speaker and game input"
                                 : v.broadcast == "live" && v.effective_owner == "controller"
                                     ? "Live · call audio on the controller"
                                 : v.broadcast == "live"     ? "Live"
                                 : v.broadcast == "starting" ? "Going live…"
                                                             : v.broadcast_error;
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 26.0f, 1300.0f), kMargin, 196.0f, 26.0f,
                 failed ? kDnd : kDim);
    }
    else if (false && here) // parked with controller audio
    {
        // Where the call's audio is.
        const bool missing = v.controller == "missing";
        const std::string line = v.controller == "on" ? "Audio on the controller"
                                 : missing ? "Plug the controller in by USB to use its mic and speaker"
                                           : "Audio on the TV · in a game it moves to a USB controller";
        const bool failed = missing;
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 26.0f, 1300.0f), kMargin, 196.0f, 26.0f,
                 failed ? kDnd : kDim);
    }

    // The connection, always in the top right.
    const std::string link = here ? connection_text(v) : std::string("Not connected");
    const float right = 1920.0f - kMargin;
    const float pw = ink_.fonts.regular.measure(link, 24.0f) + 84.0f;
    const Rect pill{right - pw, 46.0f, pw, 64.0f};
    list.rounded_rect(pill, 32.0f, kRaised);
    list.circle(pill.x + 36.0f, pill.cy(), 9.0f, here ? connection_dot(v) : kFaint);
    ui::text(list, ink_.fonts.regular, link, pill.x + 60.0f, pill.cy() + 9.0f, 24.0f, kText);

    // The viewer: the watched camera over the faces (discord/video_viewer.hpp for the states).
    const bool watching = !watching_.empty();
    if (watching)
    {
        using VState = discord::VideoViewer::State;
        const discord::Snapshot::VideoView &vv = s.video;
        const bool ours = vv.user_id == watch_feed_;
        // Until the client has taken the watch (a frame or two), it is waiting.
        const VState state = ours ? static_cast<VState>(vv.state) : VState::waiting;
        const Rect band = watch_full_ ? Rect{0, 0, 1920, 1080} : viewer_band();
        if (watch_full_)
            list.rounded_rect(band, 0.0f, Color::rgb(0x000000));
        else
            list.rounded_rect(band, 24.0f, kRaised);
        // Full screen: the picture to the edges (viewer_picture leaves 16 px in the band).
        const Rect pic = viewer_picture(watch_full_ ? Rect{-16, -16, 1952, 1112} : band, ours ? vv.width : 0,
                                        ours ? vv.height : 0);
        const float radius = watch_full_ ? 0.0f : 14.0f;
        list.rounded_rect(pic, radius, Color::rgb(0x000000));
        const bool picture = ours && vv.texture && (state == VState::playing || state == VState::ended);
        if (picture)
            list.image(vv.texture, pic, gfx::kFullUv, Color::rgb(0xffffff, state == VState::ended ? 0.35f : 1.0f), radius);
        const discord::User who = person_for(s, watching_);
        float words_y = pic.cy() + 4.0f;
        if (discord::watch_placeholder(watch_stream(), state, ours && vv.texture))
            words_y = draw_watch_placeholder(list, ink_, who, pic, radius);
        draw_watch_state(list, ink_, state, pic, words_y);
        if (watch_full_ && watch_camera_)
            draw_watch_speaking(list, ink_, faces_in(s, channel), watching_);
        // Whose, and what: CAM, or LIVE / SCREEN for a share.
        const float inset = watch_full_ ? 44.0f : 30.0f;
        const std::string name = fit(ink_.fonts.semibold, who.name, 28.0f, 420.0f);
        const float nw = ink_.fonts.semibold.measure(name, 28.0f);
        const Rect tag{band.x + inset, band.y + inset, nw + 40.0f, 48.0f};
        list.rounded_rect(tag, 24.0f, Color::rgb(0x0d0e12, 0.72f));
        ui::text(list, ink_.fonts.semibold, name, tag.x + 20.0f, tag.cy() + 10.0f, 28.0f, kText);
        const discord::VideoBadge what = watch_camera_              ? discord::VideoBadge::cam
                                         : watch_feed_ != watching_ ? discord::VideoBadge::live
                                         : s.voice.screens.count(watching_) ? discord::VideoBadge::screen
                                                                            : discord::VideoBadge::cam;
        tile_mark(list, ink_, what, tag.x + tag.w + 10.0f, tag.y + 8.0f, 32.0f);
        draw_quality(list, ink_, watch_quality_,
                     picture ? discord::watch_quality_note(watch_quality_, vv.width, vv.height, vv.src_width, vv.src_height)
                             : std::string(),
                     band.x + inset, band.y + band.h - inset);
        const ui::Hint watch_hints[] = {{ui::Button::l1, watch_full_ ? "Show call" : "Full screen"},
                                        {ui::Button::r1, "Quality"},
                                        {ui::Button::circle, watch_full_ ? "Show call" : "Close video"}};
        ui::HintLayout cl;
        cl.size = 30.0f;
        cl.text_size = 21.0f;
        cl.cy = watch_full_ ? band.h - inset - 22.0f : band.y + 52.0f;
        cl.item_gap = 30.0f;
        ui::draw_hints(list, ink_.fonts, hint_glyphs(), watch_hints, 3, band.x + band.w - inset, true, cl);
        if (watch_full_)
            return; // nothing else is on screen (no card or sheet can be open: see update)
    }

    // Faces.
    const PageView view = page_view(s, channel, badges_, page_);
    const std::vector<Face> &people = view.people; // at most kMaxCells
    const std::size_t shown = people.size();
    // In the strip: centred, one row (face_cols), as the navigation has it.
    const std::size_t strip_n = people.size();
    const float strip_x0 = 960.0f - (static_cast<float>(strip_n) - 1.0f) * kStripGap * 0.5f;
    for (std::size_t i = 0; watching && i < shown; ++i)
    {
        const float cx = strip_x0 + static_cast<float>(i) * kStripGap;
        draw_strip_face(list, ink_, people[i], v.audio_of(people[i].user.id).muted, cx, kStripY);
        if (people[i].user.id == watching_) // whose stream is up
            list.ring(cx, kStripY, kStripR + 11.0f, 2.0f, kDnd);
        if (person_ == static_cast<int>(i))
            focus_outline(list, {cx - kStripR - 8.0f, kStripY - kStripR - 8.0f, 2 * kStripR + 16.0f, 2 * kStripR + 16.0f},
                          kStripR + 8.0f, 1.0f);
    }
    // The grid (discord/call_grid.hpp): a tile per person over the whole area, sized by how many are in the call.
    if (!watching)
    {
        const discord::grid::Layout grid = discord::grid::layout(static_cast<int>(people.size()), grid_area(s, channel));
        const std::vector<discord::grid::Tile> &tiles = view.tiles;
        for (int i = 0; i < grid.shown; ++i)
        {
            const discord::grid::Box &c = grid.cells[static_cast<std::size_t>(i)];
            draw_tile(list, ink_, s, people[static_cast<std::size_t>(i)], tiles[static_cast<std::size_t>(i)], c,
                      person_ == i);
            if (person_ == i)
                focus_outline(list, {c.x - 6.0f, c.y - 6.0f, c.w + 12.0f, c.h + 12.0f}, kTileRadius + 6.0f, 1.0f);
        }
        if (grid.overflow > 0)
        {
            const discord::grid::Box &c = grid.cells.back();
            list.rounded_rect({c.x, c.y, c.w, c.h}, kTileRadius, kRaised);
            ui::text(list, ink_.fonts.semibold, "+" + std::to_string(grid.overflow), c.cx(), c.cy() + 14.0f, 40.0f,
                     kText, gfx::Align::center);
        }
    }

    // Left of the controls: the page with its buttons, how many are here, and who talks on another page.
    const int playing = static_cast<int>(turns_.live().size());
    if (view.pages > 1 || view.cameras > VLIVE_BUDGET)
    {
        const float room = kCtrlX[0] - kCtrlR - 30.0f - kMargin; // up to the Mute button
        float y = kCtrlY - 8.0f;
        if (view.pages > 1)
        {
            const std::string words = "Page " + std::to_string(view.page + 1) + "/" + std::to_string(view.pages);
            const ui::Hint turn[] = {{ui::Button::l2, words.c_str(), ui::Button::r2}};
            ui::HintLayout pl;
            pl.size = 34.0f;
            pl.text_size = 28.0f;
            pl.cy = kCtrlY - 30.0f;
            ui::draw_hints(list, ink_.fonts, hint_glyphs(), turn, 1, kMargin, false, pl);
            y = kCtrlY + 18.0f;
        }
        ui::text(list, ink_.fonts.regular,
                 fit(ink_.fonts.regular, discord::pages::line(static_cast<int>(view.everyone.size()), view.cameras, playing),
                     22.0f, room), kMargin, y, 22.0f, kDim);
        if (!view.speaking.empty())
        {
            list.circle(kMargin + 7.0f, y + 25.0f, 7.0f, kOnline);
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, view.speaking, 22.0f, room - 24.0f), kMargin + 24.0f,
                     y + 33.0f, 22.0f, kText);
        }
    }

    // Controls. Mute and Deafen need a connection; Share is drawn faint.
    const bool usable = v.active();
    for (int c = 0; c < kControls; ++c)
    {
        const float x = kCtrlX[c];
        const bool share = false;
        const bool lit = c == kMute ? muted : c == kDeafen ? v.deafened : c == kShare ? v.broadcast == "live" : false;
        const float alpha = share || (!usable && c != kLeave) ? 0.4f : 1.0f;
        list.push_opacity(alpha);
        Color fill = kRaised;
        if (c == kLeave)
            fill = kDnd;
        else if (lit)
            fill = kRaisedHigh;
        list.circle(x, kCtrlY, kCtrlR, fill);
        switch (c)
        {
        case kMute:
            if (muted)
                mic_off(list, x, kCtrlY, 46.0f, kDnd);
            else
                mic(list, x, kCtrlY, 46.0f, kOnline);
            break;
        case kDeafen:
            headphones(list, x, kCtrlY, 46.0f, kText, v.deafened);
            break;
        case kAudio:
            // Three mixer sliders: device and level choices, unlike Deafen's headphones.
            for (int i = 0; i < 3; ++i)
            {
                const float sx = x + (i - 1) * 16.0f, knob = kCtrlY + (i == 1 ? 10.0f : -10.0f);
                list.line(sx, kCtrlY - 24.0f, sx, kCtrlY + 24.0f, 4.0f, kText);
                list.circle(sx, knob, 7.0f, kText);
            }
            break;
        case kShare:
            monitor(list, x, kCtrlY, 44.0f, kText);
            break;
        case kLeave:
            hang_up(list, x, kCtrlY, 44.0f, kText);
            break;
        }
        const char *label = c == kMute ? (muted ? "Unmute" : "Mute")
                            : c == kDeafen ? (v.deafened ? "Undeafen" : "Deafen")
                            : c == kAudio ? "Audio"
                            : c == kShare ? (v.broadcast == "live" || v.broadcast == "starting" ? "Stop live" : "Go Live")
                                          : "Leave";
        ui::text(list, ink_.fonts.semibold, label, x, kCtrlY + kCtrlR + 38.0f, 24.0f, kText, gfx::Align::center);
        list.pop_opacity();
        if (focus_ == c)
            focus_outline(list, {x - kCtrlR - 6.0f, kCtrlY - kCtrlR - 6.0f, 2 * kCtrlR + 12.0f, 2 * kCtrlR + 12.0f},
                          kCtrlR + 6.0f, 1.0f);
    }

    const ui::Hint hints[] = {{ui::Button::cross, person_ >= 0 ? "Person" : "Select"},
                              {ui::Button::circle, watching && person_ < 0 ? "Close video" : "Back"},
                              {ui::Button::square, "Mute"},
                              {ui::Button::triangle, "Deafen"},
                              {ui::Button::dpad, person_ >= 0 ? "People" : "Up: people"},
                              {ui::Button::l1, "Full screen"}};
    const bool full_hint = !watching && person_ >= 0 && person_ < static_cast<int>(people.size()) &&
                           camera_opens(s, channel, people[static_cast<std::size_t>(person_)].user.id);
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = kHintsBaseline;
    layout.item_gap = 38.0f;
    ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints, people.empty() ? 4 : full_hint ? 6 : 5, right, true, layout);

    if (audio_open_)
    {
        const bool input_device = audio_row_ == 0;
        const auto devices = discord::call_devices(s, input_device);
        const int selected = discord::call_device_selected(s, input_device, devices);
        const int at = std::clamp(audio_at_, 0, static_cast<int>(devices.size()) - 1);
        const int first = at / 6 * 6;
        const int count = audio_list_ ? std::min(6, static_cast<int>(devices.size()) - first) : 2;
        // Under the rows: the highlighted device's state (or what USB audio is plugged in), live,
        // and where the PS5 keeps the choice.
        // The two-row view also carries the standing note (discord::kAudioPanelNote): two lines more.
        const float foot = audio_list_ ? 84.0f : 84.0f + 64.0f;
        const Rect panel{470.0f, kCtrlY - 136.0f - count * 68.0f - foot, 980.0f, 76.0f + count * 68.0f + foot};
        list.shadow(panel, 20.0f, 40.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(panel, 20.0f, kRaised);
        ui::text(list, ink_.fonts.semibold, audio_list_ ? (input_device ? "Call input" : "Call output") : "Audio",
                 panel.x + 28.0f, panel.y + 48.0f, 30.0f, kText);
        const ui::Hint refresh[] = {{ui::Button::square, "Refresh"}};
        ui::HintLayout small;
        small.size = 28.0f;
        small.text_size = 21.0f;
        small.cy = panel.y + 38.0f;
        ui::draw_hints(list, ink_.fonts, hint_glyphs(), refresh, 1, panel.x + panel.w - 28.0f, true, small);
        for (int i = 0; i < count; ++i)
        {
            const Rect r{panel.x + 16.0f, panel.y + 68.0f + i * 68.0f, panel.w - 32.0f, 60.0f};
            const bool focused = audio_list_ ? first + i == at : i == audio_row_;
            if (focused) list.rounded_rect(r, 12.0f, kRaisedHigh);
            if (audio_list_)
            {
                list.circle(r.x + 26.0f, r.cy(), 10.0f, kDim);
                list.circle(r.x + 26.0f, r.cy(), 7.0f, kRaised);
                if (first + i == selected) list.circle(r.x + 26.0f, r.cy(), 5.0f, kCoral);
                ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, devices[first + i].name, 26.0f, r.w - 80.0f),
                         r.x + 52.0f, r.cy() + 9.0f, 26.0f, devices[first + i].selectable ? kText : kDim);
            }
            else
            {
                const auto options = discord::call_devices(s, i == 0);
                const int saved = discord::call_device_selected(s, i == 0, options);
                ui::text(list, ink_.fonts.regular, i == 0 ? "Call input" : "Call output", r.x + 16.0f,
                         r.cy() + 9.0f, 26.0f, kText);
                // "Automatic (DAC)" closed shows the device itself; the open list keeps the full label.
                std::string shown = options[saved].name;
                if (shown.size() > 12 && shown.rfind("Automatic (", 0) == 0 && shown.back() == ')')
                    shown = shown.substr(11, shown.size() - 12);
                ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, shown, 24.0f, 540.0f),
                         r.x + r.w - 38.0f, r.cy() + 9.0f, 24.0f, kDim, gfx::Align::right);
                chevron(list, r.x + r.w - 22.0f, r.cy(), kDim);
            }
            if (focused) focus_outline(list, r, 12.0f, 1.0f);
        }
        const float fx = panel.x + 28.0f, fy = panel.y + panel.h - foot + 32.0f, fw = panel.w - 56.0f;
        const std::string state = audio_list_ && at ? devices[at].status : discord::usb_status_line(s, input_device);
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, state, 22.0f, fw), fx, fy, 22.0f, kText);
        const std::string hint = held_notice_ > 0.0f ? held_note_ : input_device ? discord::kInputHint : discord::kOutputHint;
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, hint, 22.0f, fw), fx, fy + 32.0f, 22.0f,
                 held_notice_ > 0.0f ? kCoral : kDim);
        if (!audio_list_)
            ui::paragraph(list, ink_.fonts.regular, discord::kAudioPanelNote, fx, fy + 64.0f, 22.0f, fw, 30.0f, kDim, 2);
    }

    // A participant's profile card: who they are and what they are doing (as Discord's profile
    // popout shows it, basics only), then this console's own playback of them, the friend
    // action and Send message.
    if (sheet_)
    {
        const discord::User who = person_for(s, sheet_user_);
        const Profile profile = profile_of(s, sheet_user_, channel);
        const discord::UserAudio audio = v.audio_of(sheet_user_);
        const PersonActions actions = person_actions(s, sheet_user_);
        list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.6f));
        const Rect card{460.0f, 60.0f, 1000.0f, 900.0f};
        list.shadow(card, 26.0f, 50.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(card, 26.0f, kRaised);
        list.rounded_rect({card.x, card.y, card.w, 120.0f}, 26.0f, kRaisedHigh); // the banner band
        list.rounded_rect({card.x, card.y + 94.0f, card.w, 26.0f}, 0.0f, kRaisedHigh);
        discord::User face = who;
        face.voice_room.clear();
        list.circle(card.x + 110.0f, card.y + 124.0f, 72.0f, kRaised);
        avatar(list, ink_, face, card.x + 110.0f, card.y + 124.0f, 64.0f, profile.status.size() > 0);
        float ty = card.y + 248.0f;
        ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, profile.name, 44.0f, card.w - 96.0f), card.x + 48.0f,
                 ty, 44.0f, profile.loading ? kFaint : kText);
        ty += 38.0f;
        if (!profile.username.empty())
        {
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, profile.username, 24.0f, card.w - 96.0f),
                     card.x + 48.0f, ty, 24.0f, kDim);
            ty += 36.0f;
        }
        // Status, then the custom status, the activity and where they are.
        std::string status = profile.status;
        if (!profile.custom_status.empty())
            status += (status.empty() ? "" : " · ") + profile.custom_status;
        const std::string lines[] = {status, profile.activity, profile.place};
        for (const std::string &line : lines)
            if (!line.empty())
            {
                ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 23.0f, card.w - 96.0f), card.x + 48.0f,
                         ty, 23.0f, &line == &lines[2] ? kFaint : kText);
                ty += 34.0f;
            }
        ui::text(list, ink_.fonts.regular, "Mute and volume: only you hear these changes", card.x + 48.0f,
                 card.y + 470.0f, 20.0f, kFaint);
        const bool mod_row = sheet_mod(s, channel, sheet_user_);
        const int base_rows = sheet_rows(s, sheet_user_);
        const int rows = base_rows + (mod_row ? 1 : 0);
        const char *labels[] = {"Mute for me", "Volume", actions.friend_label, "Send message",
                                watching_ == sheet_user_ ? "Stop watching"
                                : discord::has_share(kind_of(s, sheet_user_)) ? "Watch screen share"
                                                                              : "Watch camera"};
        const float pitch = rows > kSheetRows + 1 ? 68.0f : rows > kSheetRows ? 80.0f : 94.0f; // six rows still fit
        for (int i = 0; i < rows; ++i)
        {
            const Rect r{card.x + 32.0f, card.y + 490.0f + static_cast<float>(i) * pitch, card.w - 64.0f, pitch - 12.0f};
            const bool focused = sheet_row_ == i;
            list.rounded_rect(r, 16.0f, focused ? kRaisedHigh : Color::rgb(0x1d2026));
            if (mod_row && i == rows - 1) // Moderator actions: opens the moderator sheet
            {
                shield(list, r.x + 40.0f, r.cy(), 30.0f, kCoral);
                ui::text(list, ink_.fonts.semibold, "Moderator actions…", r.x + 76.0f, r.cy() + 9.0f, 27.0f, kText);
                chevron(list, r.x + r.w - 30.0f, r.cy(), kDim);
                if (focused)
                    focus_outline(list, r, 16.0f, 1.0f);
                continue;
            }
            const bool dim = (i == 2 && !actions.can_add_friend) || (i == 3 && !actions.can_message) ||
                             (i == kWatchRow && (s.prefs.video_decode <= 0 || s.prefs.video_mode <= 0));
            if (i == kWatchRow) // a camera mark at the row's end
            {
                list.rounded_rect({r.x + r.w - 92.0f, r.cy() - 13.0f, 40.0f, 26.0f}, 6.0f, dim ? kFaint : kCoral);
                list.triangle({r.x + r.w - 54.0f, r.cy() - 10.0f, 20.0f, 20.0f}, dim ? kFaint : kCoral, 0.0f, -1.5708f);
            }
            ui::text(list, ink_.fonts.semibold, labels[i], r.x + 28.0f, r.cy() + 9.0f, 27.0f, dim ? kFaint : kText);
            if (i == 0) // a switch
            {
                const Rect sw{r.x + r.w - 104.0f, r.cy() - 20.0f, 76.0f, 40.0f};
                list.rounded_rect(sw, 20.0f, audio.muted ? kCoral : kLine);
                list.circle(audio.muted ? sw.x + sw.w - 20.0f : sw.x + 20.0f, sw.cy(), 15.0f, kText);
            }
            else if (i == 1) // a 0-200 % slider, 100 % marked
            {
                const float sx = r.x + 200.0f, sw = r.w - 360.0f;
                list.rounded_rect({sx, r.cy() - 4.0f, sw, 8.0f}, 4.0f, kLine);
                list.rounded_rect({sx, r.cy() - 4.0f, sw * static_cast<float>(audio.volume) / 200.0f, 8.0f}, 4.0f,
                                  audio.muted ? kFaint : kCoral);
                list.rounded_rect({sx + sw * 0.5f - 1.5f, r.cy() - 14.0f, 3.0f, 28.0f}, 1.5f, kDim);
                list.circle(sx + sw * static_cast<float>(audio.volume) / 200.0f, r.cy(), 14.0f, kText);
                ui::text(list, ink_.fonts.semibold, std::to_string(audio.volume) + "%", r.x + r.w - 28.0f,
                         r.cy() + 9.0f, 25.0f, kText, gfx::Align::right);
            }
            if (focused)
                focus_outline(list, r, 16.0f, 1.0f);
        }
        if (watch_notice_ > 0.0f)
            ui::text(list, ink_.fonts.regular,
                     "Video feeds are Off: Settings > Voice > Video feeds to watch streams.",
                     card.x + 32.0f, card.y + card.h - 26.0f, 20.0f, kDnd);
        else if (!s.friend_error.empty())
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, s.friend_error, 20.0f, card.w - 64.0f),
                     card.x + 32.0f, card.y + card.h - 26.0f, 20.0f, kDnd);
        const ui::Hint sheet_hints[] = {{ui::Button::cross, sheet_row_ == 1 ? "100%" : "Select"},
                                        {ui::Button::dpad, sheet_row_ == 1 ? "Volume" : "Move"},
                                        {ui::Button::circle, "Close"},
                                        {ui::Button::l1, "Full screen camera"}};
        ui::HintLayout l = layout;
        l.cy = card.y + card.h + 50.0f;
        ui::draw_hints(list, ink_.fonts, hint_glyphs(), sheet_hints, camera_opens(s, channel, sheet_user_) ? 4 : 3, card.x + card.w, true, l);
    }
    mod_.draw(s, ink_, list);
    if (relay_wait_ || s.overlay_pick.result == "pending")
        ui::text(list, ink_.fonts.regular, "Loading the overlay…", right, 150.0f, 24.0f, kDim, gfx::Align::right);
    else if (relay_notice_ > 0.0f)
        ui::text(list, ink_.fonts.regular,
                 s.relay_pick_error.empty() ? "The overlay didn’t load. Source unchanged." : s.relay_pick_error,
                 right, 150.0f, 24.0f, kDnd, gfx::Align::right);
    else if (watch_notice_ > 0.0f && !sheet_) // L1 on a camera's tile while video is off
        ui::text(list, ink_.fonts.regular, "Video feeds are Off: Settings > Voice > Video feeds", right, 150.0f, 24.0f,
                 kDnd, gfx::Align::right);
    if (relay_prompt_)
        confirm_card(list, ink_, "Overlay needs to be loaded",
                     "To capture your mic and send call audio to the TV or controller while the app is paused or a game is running, "
                     "the app loads the in-game overlay. The home screen restarts.", "Load overlay", "Dismiss");

    if (need_pair_ && v.backend == "remote_play") // Remote Play needs pairing: Cross goes there
    {
        list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
        const Rect card{510.0f, 300.0f, 900.0f, 440.0f};
        list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(card, 28.0f, kRaised);
        ui::text(list, ink_.fonts.display, "Pair Go Live first", card.x + 56.0f, card.y + 92.0f, 48.0f, kText);
        ui::paragraph(list, ink_.fonts.regular,
                      "Remote Play needs pairing once with this console. Open "
                      "Settings, Go Live, Pairing, and enter the PIN from the PS5's Link Device "
                      "screen. Remote Play must be on for a console user signed in to PSN.",
                      card.x + 58.0f, card.y + 150.0f, 26.0f, card.w - 116.0f, 38.0f, kDim, 6, gfx::Align::left);
        const ui::Hint pair_hints[] = {{ui::Button::cross, "Open Settings"}, {ui::Button::circle, "Close"}};
        ui::HintLayout l = layout;
        l.cy = card.y + card.h - 44.0f;
        ui::draw_hints(list, ink_.fonts, hint_glyphs(), pair_hints, 2, card.x + card.w - 48.0f, true, l);
    }
    if (need_replug_ && v.backend == "remote_play") // Includes the controller-audio worker's handback.
        confirm_card(list, ink_, "Replug your controller",
                     v.replug == "unknown"
                         ? "The console can't tell how your controller is connected. If USB call audio used it since it "
                           "was plugged in, unplug and replug it first, or the PS button may end the stream."
                         : "USB call audio has used your controller since it was last plugged in. Unplug its USB cable "
                           "and plug it back in first, or the PS button may ask who is using it and end the "
                           "stream.",
                     "Go Live");
}

void draw_incoming(DrawList &list, const Ink &ink, const discord::Snapshot &s, const discord::Call &call)
{
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.72f));
    const Rect card{560.0f, 268.0f, 800.0f, 520.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, kRaised);
    const discord::User caller = person_for(s, call.peer_id);
    const float cx = card.cx(), cy = card.y + 136.0f;
    list.ring(cx, cy, 104.0f, 5.0f, kCoral);
    discord::User face = caller;
    face.voice_room.clear();
    avatar(list, ink, face, cx, cy, 94.0f, false);
    ui::text(list, ink.fonts.semibold, "Incoming call", cx, card.y + 292.0f, 26.0f, kCoral, gfx::Align::center);
    ui::text(list, ink.fonts.display, fit(ink.fonts.display, caller.name, 52.0f, card.w - 80.0f), cx, card.y + 364.0f,
             52.0f, kText, gfx::Align::center);
    ui::text(list, ink.fonts.regular, "Direct voice call", cx, card.y + 410.0f, 25.0f, kDim, gfx::Align::center);
    const ui::Hint hints[] = {{ui::Button::cross, "Answer"}, {ui::Button::circle, "Decline"}};
    ui::HintLayout layout;
    layout.size = 32.0f;
    layout.text_size = 22.0f;
    layout.cy = card.y + card.h - 50.0f;
    layout.item_gap = 34.0f;
    ui::draw_hints(list, ink.fonts, hint_glyphs(), hints, 2, card.x + card.w - 40.0f, true, layout);
}

} // namespace screens
