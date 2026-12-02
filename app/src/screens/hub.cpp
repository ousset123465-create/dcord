// ps5-discord - The Hub (hub.hpp): rail, channel or DM column, content.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The layout follows the information architecture of Discord's tablet app (a persistent server
// rail, the channel list beside it, the content filling the rest) in this app's own look: its
// charcoal ground, its coral accent for focus / unread / live, its own glyphs. No Discord logo,
// fonts or brand colours.

#include "screens/hub.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "discord/call_clock.hpp"
#include "screens/style.hpp"
#include "ui/glyphs.hpp"

namespace screens
{

namespace
{

using namespace style;
namespace gfx = hui::gfx;
namespace ui = hui::ui;
using hui::Action;
using hui::Direction;
using hub::ChannelRow;
using hub::RailItem;
using hub::RowRange;
using ColumnRow = hub::RowSpan; // a row of the column or of Home's content, laid out

// Columns.
constexpr float kRailW = 128.0f;
constexpr float kColX = kRailW;
constexpr float kColW = 488.0f;
constexpr float kContentX = kColX + kColW;
constexpr float kContentW = 1920.0f - kContentX;
// Rail.
constexpr float kRailTop = 74.0f;
constexpr float kRailStep = 96.0f;
constexpr float kRailR = 36.0f;
// Column.
constexpr float kHeaderH = 112.0f;
constexpr float kListTop = 128.0f;
constexpr float kMeH = 104.0f;
constexpr float kListBottom = 1080.0f - kMeH - 12.0f;
// Content.
constexpr float kContentTop = 132.0f;
constexpr float kContentBottom = 1000.0f;
constexpr int kStageFaces = 15; // people shown in a voice channel's content: three rows of five

const Color kRailGround = Color::rgb(0x101216);
const Color kColumnGround = Color::rgb(0x1b1e24);

double clock_now_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The occupant marks after a name in a voice channel (discord/occupant_badges.hpp): a camera, and a
// monitor for a screen share or Go Live.
void camera_mark(DrawList &list, float cx, float cy, float s, Color c)
{
    list.rounded_rect({cx - s * 0.5f, cy - s * 0.3f, s * 0.66f, s * 0.6f}, s * 0.12f, c);
    list.triangle({cx + s * 0.12f, cy - s * 0.25f, s * 0.38f, s * 0.5f}, c, 0.0f, -1.5708f);
}
void screen_mark(DrawList &list, float cx, float cy, float s, Color c)
{
    list.bordered_rect({cx - s * 0.5f, cy - s * 0.4f, s, s * 0.66f}, s * 0.08f, Color::rgb(0, 0.0f), s * 0.09f, c);
    list.line(cx, cy + s * 0.26f, cx, cy + s * 0.44f, s * 0.09f, c);
    list.line(cx - s * 0.25f, cy + s * 0.44f, cx + s * 0.25f, cy + s * 0.44f, s * 0.09f, c);
}

// Home: Friends, a "Direct messages" label, then every DM.
std::vector<ColumnRow> home_layout(const discord::Snapshot &s)
{
    std::vector<ColumnRow> out;
    float y = kListTop;
    out.push_back({y, 64.0f, true});
    y += 64.0f + 8.0f;
    out.push_back({y, 52.0f, false});
    y += 52.0f;
    for (std::size_t i = 0; i < s.dms.size(); ++i, y += 72.0f)
        out.push_back({y, 72.0f, true});
    return out;
}

float row_height(const ChannelRow &r)
{
    switch (r.kind)
    {
    case ChannelRow::Kind::category:
        return 52.0f;
    case ChannelRow::Kind::member:
        return 42.0f;
    default:
        return 54.0f;
    }
}

std::vector<ColumnRow> guild_layout(const std::vector<ChannelRow> &rows)
{
    std::vector<ColumnRow> out;
    float y = kListTop;
    for (const ChannelRow &r : rows)
    {
        const float h = row_height(r);
        const float gap = r.kind == ChannelRow::Kind::category && !out.empty() ? 14.0f : 0.0f;
        y += gap;
        out.push_back({y, h, r.focusable()});
        y += h;
    }
    return out;
}

// Home's content: Active Now, then the friends list (section headers and people).
std::vector<ColumnRow> friends_layout(const std::vector<hub::HomeRow> &rows)
{
    std::vector<ColumnRow> out;
    float y = kContentTop;
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        const hub::HomeRow &r = rows[i];
        const bool header = r.kind == hub::HomeRow::Kind::header || r.kind == hub::HomeRow::Kind::section;
        if (header && i > 0)
            y += 18.0f; // air between sections
        const float h = header ? 56.0f
                        : r.kind == hub::HomeRow::Kind::active_empty ? 76.0f
                                                                      : 84.0f;
        out.push_back({y, h, r.focusable()});
        y += h;
    }
    return out;
}

// Where a friend is in voice: the channel and its server ("" for a DM call).
std::pair<std::string, std::string> voice_place(const discord::Snapshot &s, const std::string &user_id)
{
    for (const auto &[channel, seats] : s.seats)
        for (const discord::VoiceSeat &seat : seats)
            if (seat.user_id == user_id)
            {
                for (const discord::Guild &g : s.guilds)
                    for (const discord::Room &r : g.rooms)
                        if (r.id == channel)
                            return {g.id, channel};
                return {std::string(), channel};
            }
    return {};
}

// Keeps [y, y + h) inside [top, bottom) by moving the spring's target.
void keep_visible(hui::tween::Spring &scroll, float y, float h, float top, float bottom, float dt)
{
    float target = scroll.target;
    if (y - target < top)
        target = y - top;
    if (y + h - target > bottom)
        target = y + h - bottom;
    scroll.target = std::max(0.0f, target);
    scroll.update(dt, 16.0f);
}

// ---- glyphs of our own ----
// Home: two speech bubbles overlapping.
void home_glyph(DrawList &list, float cx, float cy, float s, Color c, Color ground)
{
    list.rounded_rect({cx - s * 0.48f, cy - s * 0.40f, s * 0.62f, s * 0.46f}, s * 0.16f, c);
    list.rounded_rect({cx - s * 0.10f, cy - s * 0.10f, s * 0.58f, s * 0.44f}, s * 0.16f, ground);
    list.rounded_rect({cx - s * 0.06f, cy - s * 0.06f, s * 0.50f, s * 0.36f}, s * 0.13f, c);
    list.line(cx + s * 0.28f, cy + s * 0.28f, cx + s * 0.36f, cy + s * 0.42f, s * 0.08f, c);
}

// Friends: two heads and shoulders.
void people_glyph(DrawList &list, float cx, float cy, float s, Color c)
{
    list.circle(cx - s * 0.16f, cy - s * 0.16f, s * 0.16f, c);
    list.rounded_rect({cx - s * 0.42f, cy + s * 0.04f, s * 0.52f, s * 0.30f}, s * 0.14f, c);
    list.circle(cx + s * 0.22f, cy - s * 0.10f, s * 0.13f, Color::rgb(0x8c93a1));
    list.rounded_rect({cx + s * 0.04f, cy + s * 0.08f, s * 0.40f, s * 0.24f}, s * 0.12f, Color::rgb(0x8c93a1));
}

// A small down (open) or right (closed) caret for categories and folders.
void caret(DrawList &list, float cx, float cy, float s, bool open, Color c)
{
    if (open)
    {
        list.line(cx - s, cy - s * 0.4f, cx, cy + s * 0.5f, 2.5f, c);
        list.line(cx, cy + s * 0.5f, cx + s, cy - s * 0.4f, 2.5f, c);
    }
    else
    {
        list.line(cx - s * 0.4f, cy - s, cx + s * 0.5f, cy, 2.5f, c);
        list.line(cx + s * 0.5f, cy, cx - s * 0.4f, cy + s, 2.5f, c);
    }
}

discord::User face_of(const hub::People &people, const std::string &id, const std::string &fallback_name)
{
    if (const discord::User *u = people.find(id))
        return *u;
    if (fallback_name.empty() || fallback_name == discord::loading_user(id).name)
        return discord::loading_user(id); // asked for (op 8): "Loading…", not a made-up name
    discord::User u;
    u.id = id;
    u.name = fallback_name;
    return u;
}

// The rail's voice badge: a small speaker on a disc in the icon's lower left corner, green
// when we are in a call there. Drawn over the icon; the rail's layout does not move.
void voice_badge(DrawList &list, float cx, float cy, bool mine)
{
    const float bx = cx - kRailR * 0.74f, by = cy + kRailR * 0.74f, r = 13.0f;
    list.circle(bx, by, r + 4.0f, kRailGround);
    list.circle(bx, by, r, mine ? kOnline : kRaisedHigh);
    speaker(list, bx, by, 16.0f, mine ? kGround : kOnline);
}

std::vector<int> focusable_rows(const std::vector<ColumnRow> &rows)
{
    std::vector<int> out;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i)
        if (rows[static_cast<std::size_t>(i)].focusable)
            out.push_back(i);
    return out;
}

// The at-th of focus (clamped), -1 when there is none.
int focused_row(const std::vector<int> &focus, int at)
{
    return focus.empty() ? -1
                         : focus[static_cast<std::size_t>(std::clamp(at, 0, static_cast<int>(focus.size()) - 1))];
}

void draw_hints(DrawList &list, const Ink &ink, const ui::Hint *hints, int count)
{
    ui::HintLayout layout;
    layout.size = 32.0f;
    layout.text_size = 22.0f;
    layout.cy = kHintsBaseline;
    layout.item_gap = 34.0f;
    ui::draw_hints(list, ink.fonts, hint_glyphs(), hints, count, 1920.0f - kMargin, true, layout);
}

} // namespace

// ---- state ----------------------------------------------------------------------

Hub::Hub(const Ink &ink) : art_(ink.art), ink_{ink.fonts, art_}
{
    // The app's pictures, a few new ones a frame: the loader reads and decodes a cached one there
    // and then, on this thread, and a busy server would ask for a hundred at once.
    if (!art_.remote)
        return;
    art_.remote = [this, load = ink.art.remote](const std::string &url) -> hui::app::ArtSet::Remote {
        if (pictures_.known(url))
            return load(url);
        if (!pictures_.admit(url))
            return {};
        const double begun = clock_now_ms();
        const hui::app::ArtSet::Remote out = load(url);
        pictures_.spent(clock_now_ms() - begun);
        return out;
    };
}

void Hub::show(const std::string &guild_id)
{
    selected_ = guild_id;
    zone_ = Zone::column;
}

const Hub::Model &Hub::model(const discord::Snapshot &s) const
{
    Key key;
    key.snapshot = &s;
    key.friends = s.friends.data();
    key.now_ms = s.now_ms;
    key.second = clock_ms_ / 1000; // whatever the rest misses is a second old at most
    key.users = s.friends.size();
    key.guilds = s.guilds.size();
    key.folders = s.folders.size();
    key.dms = s.dms.size();
    key.seats = s.seats.size();
    key.asks = s.requests_in.size() * 1000003 + s.requests_out.size();
    key.speaking = s.voice.speaking.size();
    key.voice_state = static_cast<int>(s.voice.state);
    key.ui = ui_;
    key.voice_channel = s.voice.channel_id;
    key.selected = selected_;
    if (built_ && key == key_ && s.now_ms != 0) // no time: a snapshot made by hand, never trusted to hold
        return model_;
    const double begun = clock_now_ms();
    key_ = std::move(key);
    build(s);
    built_ = true;
    frame_.rebuilt = true;
    frame_.built_ms += clock_now_ms() - begun;
    return model_;
}

void Hub::build(const discord::Snapshot &s) const
{
    Model &m = model_;
    m = {};
    m.people = hub::People(s);
    m.rail = hub::rail_items(s, open_folders_);
    for (const RailItem &it : m.rail)
    {
        RailMark mark;
        if (it.kind == RailItem::Kind::home)
            for (const discord::Conversation &c : s.dms)
                mark.unread += c.unread;
        else if (it.kind == RailItem::Kind::guild)
        {
            const discord::Guild &g = s.guilds[static_cast<std::size_t>(it.guild)];
            mark.unread = g.unread;
            for (const discord::Channel &c : g.channels)
                mark.dot |= c.has_unread;
            mark.voice = hub::guild_voice(s, g);
        }
        else if (!it.open) // an open folder's servers say it themselves
        {
            const discord::GuildFolder &f = s.folders[static_cast<std::size_t>(it.folder)];
            mark.unread = hub::folder_unread(s, f);
            mark.voice = hub::folder_voice(s, f);
        }
        m.marks.push_back(mark);
    }
    if (selected_.empty())
    {
        m.dms = hub::dm_rows(s);
        m.column = home_layout(s);
        m.home = hub::home_rows(s, sections_);
        m.content = friends_layout(m.home);
        m.content_focus = focusable_rows(m.content);
    }
    else if (const discord::Guild *g = discord::find_guild(s, selected_))
    {
        const auto collapsed = collapsed_.find(selected_);
        m.channels = hub::channel_rows(s, *g, collapsed == collapsed_.end() ? std::set<std::string>{} : collapsed->second,
                                       m.people);
        m.column = guild_layout(m.channels);
    }
    m.column_focus = focusable_rows(m.column);
}

int Hub::column_row(const Model &m) const
{
    const auto at = column_at_.find(selected_);
    return focused_row(m.column_focus, at == column_at_.end() ? 0 : at->second);
}

int Hub::content_row(const Model &m) const
{
    return focused_row(m.content_focus, friend_at_);
}

void Hub::select_rail(const Model &m, int index)
{
    if (index < 0 || index >= static_cast<int>(m.rail.size()))
        return;
    rail_at_ = index;
    const RailItem &it = m.rail[static_cast<std::size_t>(index)];
    if (it.kind == RailItem::Kind::home)
        selected_.clear();
    else if (it.kind == RailItem::Kind::guild)
        selected_ = it.id;
    // A folder keeps what was shown: Cross opens it.
}

std::vector<std::string> Hub::unnamed_in_view(const discord::Snapshot &s) const
{
    std::vector<std::string> out;
    const Model &m = model(s);
    if (selected_.empty())
        return out;
    const RowRange seen = hub::rows_in_view(m.column, column_scroll_.value, kHeaderH, kListBottom);
    const RowRange near = hub::rows_near_view(m.column, column_scroll_.value, kHeaderH, kListBottom);
    for (int pass = 0; pass < 2; ++pass)
        for (int i = near.first; i < near.last; ++i)
            if (const ChannelRow &r = m.channels[static_cast<std::size_t>(i)];
                r.kind == ChannelRow::Kind::member && r.loading && seen.has(i) == (pass == 0))
                out.push_back(r.id);
    // The voice channel the focus is on shows its first people in the content too.
    if (const int at = column_row(m); at >= 0 && m.channels[static_cast<std::size_t>(at)].kind == ChannelRow::Kind::voice)
        for (int i = at + 1; i < std::min(at + 1 + kStageFaces, static_cast<int>(m.channels.size())); ++i)
        {
            const ChannelRow &r = m.channels[static_cast<std::size_t>(i)];
            if (r.kind != ChannelRow::Kind::member)
                break;
            if (r.loading && !near.has(i))
                out.push_back(r.id);
        }
    return out;
}

void Hub::update(const discord::Snapshot &s, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback)
{
    // The selected server may be gone (left, removed): back to Home.
    if (!selected_.empty() && !discord::find_guild(s, selected_))
        selected_.clear();
    const double begun = clock_now_ms();
    frame_ = {};
    struct Timed // the update's share of the frame, however it returns
    {
        double begun, &out;
        ~Timed()
        {
            out = clock_now_ms() - begun;
        }
    } timed{begun, frame_.update_ms};
    clock_rest_ += dt * 1000.0f;
    clock_ms_ += static_cast<std::int64_t>(clock_rest_);
    clock_rest_ -= std::floor(clock_rest_);
    friend_requests_.sync(s, clock_ms_);
    note_left_ = std::max(0.0f, note_left_ - dt);
    if (mod_.active()) // the moderator sheet over the Hub takes the input
    {
        mod_.update(s, input, clock_ms_, feedback, requests_);
        return;
    }
    const Model &m = model(s); // holds until the next model(): what is opened below shows after it
    const std::vector<RailItem> &rail = m.rail;
    rail_at_ = std::clamp(rail_at_, 0, static_cast<int>(rail.size()) - 1);
    // Keep the rail focus on the selected server (it may have moved: a folder closed, a reorder).
    if (zone_ != Zone::rail)
        for (int i = 0; i < static_cast<int>(rail.size()); ++i)
        {
            const RailItem &it = rail[static_cast<std::size_t>(i)];
            if ((selected_.empty() && it.kind == RailItem::Kind::home) ||
                (it.kind == RailItem::Kind::guild && it.id == selected_))
                rail_at_ = i;
        }

    const std::vector<int> &col = m.column_focus;
    int &col_at = column_at_[selected_];
    col_at = std::clamp(col_at, 0, std::max(0, static_cast<int>(col.size()) - 1));
    const std::vector<int> &people = m.content_focus;
    // The Friend requests row came or went above the focus: it stays on the person it was on.
    if (selected_.empty())
    {
        const bool has = !m.home.empty() && m.home.front().kind == hub::HomeRow::Kind::section &&
                         m.home.front().section == hub::Section::requests;
        if (has != had_requests_ && zone_ == Zone::content)
            friend_at_ += has ? 1 : sections_.requests_open ? -2 : -1;
        had_requests_ = has;
    }
    friend_at_ = std::clamp(friend_at_, 0, std::max(0, static_cast<int>(people.size()) - 1));
    const int dy = input.nav == Direction::down ? 1 : input.nav == Direction::up ? -1 : 0;

    auto step = [&](int &at, int count) {
        const int next = at + dy;
        if (next >= 0 && next < count)
        {
            at = next;
            feedback.play(hui::audio::Cue::focus, 1.0f + 0.01f * static_cast<float>(next % 8));
        }
        else
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
    };

    switch (zone_)
    {
    case Zone::rail: {
        if (dy != 0)
        {
            int at = rail_at_;
            step(at, static_cast<int>(rail.size()));
            select_rail(m, at);
        }
        const RailItem &it = rail[static_cast<std::size_t>(rail_at_)];
        if (input.is_pressed(Action::confirm) && it.kind == RailItem::Kind::folder)
        {
            if (!open_folders_.erase(it.id))
                open_folders_.insert(it.id);
            ++ui_;
            feedback.play(hui::audio::Cue::toggle);
        }
        else if ((input.is_pressed(Action::confirm) || input.nav == Direction::right) &&
                 it.kind != RailItem::Kind::folder)
        {
            zone_ = Zone::column;
            feedback.play(hui::audio::Cue::focus, 1.05f);
        }
        break;
    }
    case Zone::column: {
        if (input.nav == Direction::left || input.is_pressed(Action::back))
        {
            zone_ = Zone::rail;
            feedback.play(hui::audio::Cue::back);
            break;
        }
        if (dy != 0)
            step(col_at, static_cast<int>(col.size()));
        if (col.empty())
            break;
        const int row = col[static_cast<std::size_t>(col_at)];
        if (selected_.empty())
        {
            const bool friends = row == 0;
            if (friends && (input.is_pressed(Action::confirm) || input.nav == Direction::right) && !people.empty())
            {
                zone_ = Zone::content;
                feedback.play(hui::audio::Cue::focus, 1.05f);
            }
            else if (!friends && input.is_pressed(Action::confirm))
            {
                const std::vector<hub::DmRow> &dms = m.dms;
                const std::size_t i = static_cast<std::size_t>(row - 2);
                if (i < dms.size())
                {
                    open_ = HomeOpen{"", dms[i].channel_id, {}};
                    feedback.play(hui::audio::Cue::open);
                }
            }
            break;
        }
        const discord::Guild *g = discord::find_guild(s, selected_);
        if (!g || !input.is_pressed(Action::confirm))
            break;
        std::set<std::string> &collapsed = collapsed_[selected_];
        const ChannelRow &r = m.channels[static_cast<std::size_t>(row)];
        if (r.kind == ChannelRow::Kind::category)
        {
            if (!collapsed.erase(r.id))
                collapsed.insert(r.id);
            ++ui_;
            feedback.play(hui::audio::Cue::toggle);
        }
        else if (r.kind == ChannelRow::Kind::text)
        {
            open_ = HomeOpen{g->id, r.id, {}};
            feedback.play(hui::audio::Cue::open);
        }
        else if (r.kind == ChannelRow::Kind::voice)
        {
            open_ = HomeOpen{g->id, r.id, {}, true}; // joins (or opens the call we are in)
            feedback.play(hui::audio::Cue::open);
        }
        else if (r.kind == ChannelRow::Kind::member && r.moderatable) // focusable only with the guild's rights
        {
            mod_.open(s, g->id, r.id);
            feedback.play(hui::audio::Cue::modal_open);
        }
        break;
    }
    case Zone::content: {
        if (input.nav == Direction::left || input.is_pressed(Action::back) || people.empty())
        {
            zone_ = Zone::column;
            feedback.play(hui::audio::Cue::back);
            break;
        }
        const std::vector<hub::HomeRow> &rows = m.home;
        if (dy != 0)
        {
            // The open requests show a few at a time: at the edge of them the window moves first.
            const hub::HomeRow &at = rows[static_cast<std::size_t>(people[static_cast<std::size_t>(friend_at_)])];
            if (at.kind == hub::HomeRow::Kind::request &&
                sections_.scroll_requests(friend_at_ - 1, dy, rows.front().count))
            {
                ++ui_;
                feedback.play(hui::audio::Cue::focus);
                break;
            }
            step(friend_at_, static_cast<int>(people.size()));
        }
        const hub::HomeRow &row = rows[static_cast<std::size_t>(people[static_cast<std::size_t>(friend_at_)])];
        if (row.kind == hub::HomeRow::Kind::section)
        {
            if (input.is_pressed(Action::confirm))
            {
                sections_.toggle(row.section);
                ++ui_;
                feedback.play(hui::audio::Cue::toggle);
            }
            break;
        }
        if (row.kind == hub::HomeRow::Kind::request)
        {
            // Cross: Accept theirs / Cancel ours; Triangle: Ignore theirs (Square is the profile's key).
            const discord::FriendRequestRow &rq = row.request;
            discord::UiAction a;
            a.user_id = rq.user_id;
            discord::FriendAct act = discord::FriendAct::accept;
            bool asked = false;
            if (input.is_pressed(Action::confirm))
            {
                asked = true;
                act = rq.incoming ? discord::FriendAct::accept : discord::FriendAct::cancel;
                a.kind = rq.incoming ? discord::UiAction::Kind::friend_accept : discord::UiAction::Kind::friend_cancel;
            }
            else if (input.is_pressed(Action::north) && rq.incoming)
            {
                asked = true;
                act = discord::FriendAct::ignore;
                a.kind = discord::UiAction::Kind::friend_ignore;
            }
            if (asked)
            {
                discord::Request r;
                if (!discord::to_request(a, r))
                {
                    note_ = discord::kNeedsPatch;
                    note_left_ = 4.0f;
                    feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
                }
                else if (friend_requests_.act(rq.user_id, act, rq.incoming, clock_ms_))
                {
                    requests_.push_back(r);
                    feedback.play(hui::audio::Cue::select);
                }
                else
                    feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f); // already on its way
            }
            break;
        }
        const discord::User &u = *row.user;
        if (row.kind == hub::HomeRow::Kind::active)
        {
            // Active Now: one press joins the voice channel they are in (the same HomeOpen join
            // the channel list uses: app.cpp join_voice -> Request::voice_join), else shows them
            // in the friends list below, where Cross messages them.
            if (input.is_pressed(Action::confirm) || input.is_pressed(Action::north))
            {
                if (row.active.joinable())
                {
                    open_ = HomeOpen{row.active.guild_id, row.active.channel_id, {}, true};
                    feedback.play(hui::audio::Cue::open);
                }
                else if (input.is_pressed(Action::confirm))
                {
                    for (int i = 0; i < static_cast<int>(people.size()); ++i)
                    {
                        const hub::HomeRow &p = rows[static_cast<std::size_t>(people[static_cast<std::size_t>(i)])];
                        if (p.kind == hub::HomeRow::Kind::person && p.user && p.user->id == u.id)
                            friend_at_ = i;
                    }
                    feedback.play(hui::audio::Cue::focus, 1.05f);
                }
                else
                    feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            }
        }
        else if (input.is_pressed(Action::confirm))
        {
            const auto dm = s.dm_by_user.find(u.id);
            open_ = HomeOpen{"", dm == s.dm_by_user.end() ? std::string() : dm->second, u.id};
            feedback.play(hui::audio::Cue::open);
        }
        else if (input.is_pressed(Action::north))
        {
            const auto [guild, channel] = voice_place(s, u.id);
            if (!channel.empty() && !guild.empty())
            {
                open_ = HomeOpen{guild, channel, {}, true};
                feedback.play(hui::audio::Cue::open);
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        }
        break;
    }
    }

    // Scroll each column to its focus, as it is after the presses above.
    const Model &now = model(s);
    keep_visible(rail_scroll_, kRailTop + rail_at_ * kRailStep - kRailR, 2 * kRailR, 24.0f, 1000.0f, dt);
    if (const int at = column_row(now); at >= 0)
    {
        const ColumnRow &r = now.column[static_cast<std::size_t>(at)];
        keep_visible(column_scroll_, r.y, r.h, kListTop, kListBottom, dt);
    }
    if (const int at = content_row(now); at >= 0)
    {
        const ColumnRow &r = now.content[static_cast<std::size_t>(at)];
        // On the first row everything above it (Active Now's header) stays in view with it.
        const float top = friend_at_ == 0 ? now.content.front().y : r.y;
        keep_visible(content_scroll_, top, r.y + r.h - top, kContentTop, kContentBottom, dt);
    }
}

// ---- drawing --------------------------------------------------------------------

void Hub::draw(const discord::Snapshot &s, DrawList &list) const
{
    const double begun = clock_now_ms();
    pictures_.begin_frame();
    const Model &m = model(s);
    frame_.drawn = 0;
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, kGround);
    draw_content(s, list);
    draw_column(s, list);
    draw_rail(s, list);
    mod_.draw(s, ink_, list);
    fetch_ahead(s); // last: what is on screen has had its turn
    frame_.mode = selected_.empty() ? "home" : "server";
    frame_.page = selected_;
    frame_.rows = static_cast<int>(m.column.size() + m.content.size());
    frame_.pictures = pictures_.started();
    frame_.loading = static_cast<int>(unnamed_in_view(s).size());
    frame_.draw_ms = clock_now_ms() - begun;
    if (std::string line = timing_.add(frame_, clock_ms_); !line.empty())
        timing_line_ = std::move(line);
}

// Pictures just out of view, so they are there when the user gets to them: a screen's worth up and
// down the lists shown, with what this frame's few places have left.
void Hub::fetch_ahead(const discord::Snapshot &s) const
{
    if (!ink_.art.remote)
        return;
    const Model &m = model(s);
    auto want = [&](const discord::User *u) {
        if (u && !u->avatar_url.empty() && !pictures_.known(u->avatar_url))
            ink_.art.remote(u->avatar_url);
    };
    const RowRange column = hub::rows_near_view(m.column, column_scroll_.value, kHeaderH, kListBottom);
    for (int i = column.first; i < column.last && !pictures_.full(); ++i)
        if (!selected_.empty())
            want(m.channels[static_cast<std::size_t>(i)].user);
        else if (i >= 2 && i - 2 < static_cast<int>(m.dms.size()))
            want(m.people.find(m.dms[static_cast<std::size_t>(i - 2)].user_id));
    const RowRange content = hub::rows_near_view(m.content, content_scroll_.value, kHeaderH, kContentBottom);
    for (int i = content.first; i < content.last && !pictures_.full(); ++i)
        want(m.home[static_cast<std::size_t>(i)].user);
}

void Hub::draw_rail(const discord::Snapshot &s, DrawList &list) const
{
    list.rounded_rect({0, 0, kRailW, 1080}, 0.0f, kRailGround);
    const Model &m = model(s);
    const std::vector<RailItem> &rail = m.rail;
    const float cx = kRailW * 0.5f;
    list.push_clip({0, 0, kRailW, 1080});
    // An open folder's servers sit on one plate, tinted with the folder's colour.
    for (std::size_t i = 0; i < rail.size(); ++i)
        if (rail[i].kind == RailItem::Kind::folder && rail[i].open)
        {
            std::size_t last = i;
            while (last + 1 < rail.size() && rail[last + 1].in_folder)
                ++last;
            const discord::GuildFolder &f = s.folders[static_cast<std::size_t>(rail[i].folder)];
            const float top = kRailTop + static_cast<float>(i) * kRailStep - rail_scroll_.value - kRailR - 8.0f;
            const float bottom = kRailTop + static_cast<float>(last) * kRailStep - rail_scroll_.value + kRailR + 8.0f;
            list.rounded_rect({cx - kRailR - 8.0f, top, 2 * kRailR + 16.0f, bottom - top}, kRailR + 8.0f,
                              f.has_color ? Color::rgb(f.color, 0.22f) : Color::rgb(0x23262d));
        }
    for (std::size_t i = 0; i < rail.size(); ++i)
    {
        const RailItem &it = rail[i];
        const float cy = kRailTop + static_cast<float>(i) * kRailStep - rail_scroll_.value;
        if (cy < -kRailR || cy > 1080.0f + kRailR)
            continue;
        const bool selected = (it.kind == RailItem::Kind::home && selected_.empty()) ||
                              (it.kind == RailItem::Kind::guild && it.id == selected_);
        const RailMark &mark = m.marks[i];
        switch (it.kind)
        {
        case RailItem::Kind::home:
            list.circle(cx, cy, kRailR, selected ? kCoral : kRaisedHigh);
            home_glyph(list, cx, cy, kRailR * 1.05f, selected ? kOnCoral : kText, selected ? kCoral : kRaisedHigh);
            break;
        case RailItem::Kind::guild: {
            const discord::Guild &g = s.guilds[static_cast<std::size_t>(it.guild)];
            art_circle(list, ink_, g.art, hui::gfx::first_letter(g.name), cx, cy, kRailR, g.icon_url);
            break;
        }
        case RailItem::Kind::folder: {
            const discord::GuildFolder &f = s.folders[static_cast<std::size_t>(it.folder)];
            const Color tint = f.has_color ? Color::rgb(f.color, it.open ? 0.9f : 0.35f) : kRaisedHigh;
            list.rounded_rect({cx - kRailR, cy - kRailR, 2 * kRailR, 2 * kRailR}, 22.0f, tint);
            if (it.open) // an open folder: its own mark, the servers follow
            {
                list.rounded_rect({cx - 18.0f, cy - 10.0f, 36.0f, 24.0f}, 5.0f, kText);
                list.rounded_rect({cx - 18.0f, cy - 16.0f, 16.0f, 10.0f}, 4.0f, kText);
            }
            else // closed: its first four servers in a grid
            {
                int n = 0;
                for (const std::string &id : f.guild_ids)
                    if (const discord::Guild *g = discord::find_guild(s, id); g && n < 4)
                    {
                        const float gx = cx + (n % 2 ? 15.0f : -15.0f), gy = cy + (n / 2 ? 15.0f : -15.0f);
                        art_circle(list, ink_, g->art, hui::gfx::first_letter(g->name), gx, gy, 12.0f, g->icon_url);
                        ++n;
                    }
            }
            break;
        }
        }
        // Selected: a bar on the rail's edge, in the app's accent. Unread: a short one.
        if (selected)
            list.rounded_rect({0.0f, cy - 22.0f, 6.0f, 44.0f}, 3.0f, kCoral);
        else if (mark.dot || mark.unread > 0)
            list.rounded_rect({0.0f, cy - 6.0f, 5.0f, 12.0f}, 2.5f, kText);
        if (mark.unread > 0)
            count_badge(list, ink_, mark.unread, cx + kRailR + 6.0f, cy + kRailR - 8.0f, 30.0f);
        if (mark.voice.active())
            voice_badge(list, cx, cy, mark.voice.mine);
        if (zone_ == Zone::rail && static_cast<int>(i) == rail_at_)
            focus_outline(list, {cx - kRailR - 6.0f, cy - kRailR - 6.0f, 2 * kRailR + 12.0f, 2 * kRailR + 12.0f},
                          it.kind == RailItem::Kind::folder ? 26.0f : kRailR + 6.0f, 1.0f);
        if (i == 0) // under Home, a rule before the servers
            list.rounded_rect({cx - 24.0f, cy + kRailR + 10.0f, 48.0f, 3.0f}, 1.5f, kLine);
    }
    list.pop_clip();
    // The focused server's voice tooltip, beside the rail: who is in voice, and our call's timer.
    if (zone_ == Zone::rail && rail_at_ >= 0 && rail_at_ < static_cast<int>(rail.size()))
    {
        const std::string tip = rail_tooltip(s, discord::steady_now_ms());
        if (!tip.empty())
        {
            const float cy = kRailTop + static_cast<float>(rail_at_) * kRailStep - rail_scroll_.value;
            const float w = ink_.fonts.semibold.measure(tip, 21.0f) + 64.0f;
            const Rect r{kRailW + 6.0f, cy - 22.0f, w, 44.0f};
            list.shadow(r, 22.0f, 18.0f, Color::rgb(0, 0.45f));
            list.rounded_rect(r, 22.0f, Color::rgb(0x0d0e12));
            speaker(list, r.x + 24.0f, r.cy(), 20.0f, kOnline);
            ui::text(list, ink_.fonts.semibold, tip, r.x + 44.0f, r.cy() + 7.0f, 21.0f, kText);
        }
    }
}

std::string Hub::rail_tooltip(const discord::Snapshot &s, std::int64_t now_ms) const
{
    const Model &m = model(s);
    if (zone_ != Zone::rail || rail_at_ < 0 || rail_at_ >= static_cast<int>(m.rail.size()))
        return {};
    const hub::GuildVoice &v = m.marks[static_cast<std::size_t>(rail_at_)].voice;
    std::string tip = hub::voice_tooltip(v);
    if (v.mine)
        if (const std::string timer = discord::call_timer(s.voice, now_ms); !timer.empty())
            tip += " · " + timer;
    return tip;
}

void Hub::draw_column(const discord::Snapshot &s, DrawList &list) const
{
    list.rounded_rect({kColX, 0, kColW, 1080}, 0.0f, kColumnGround);
    if (selected_.empty())
        draw_home_column(s, list);
    else if (const discord::Guild *g = discord::find_guild(s, selected_))
        draw_guild_column(s, *g, list);
    draw_me(s, list);
}

void Hub::draw_home_column(const discord::Snapshot &s, DrawList &list) const
{
    const float x = kColX + 20.0f, w = kColW - 40.0f;
    ui::text(list, ink_.fonts.display, "Home", x, 76.0f, 44.0f, kText);
    list.rounded_rect({kColX, kHeaderH - 2.0f, kColW, 2.0f}, 0.0f, kLine);
    const Model &m = model(s);
    const std::vector<hub::DmRow> &dms = m.dms;
    const int at = column_row(m);
    list.push_clip({kColX, kHeaderH, kColW, kListBottom - kHeaderH});
    const RowRange view = hub::rows_in_view(m.column, column_scroll_.value, kHeaderH, kListBottom);
    frame_.drawn += view.size();
    for (int i = view.first; i < view.last; ++i)
    {
        const ColumnRow &r = m.column[static_cast<std::size_t>(i)];
        const float y = r.y - column_scroll_.value;
        const Rect rect{x - 8.0f, y + 4.0f, w + 16.0f, r.h - 8.0f};
        const bool focused = zone_ == Zone::column && i == at;
        if (i == 0)
        {
            if (zone_ == Zone::content || focused)
                list.rounded_rect(rect, 12.0f, kRaisedHigh);
            people_glyph(list, x + 26.0f, rect.cy(), 40.0f, kText);
            ui::text(list, ink_.fonts.semibold, "Friends", x + 66.0f, rect.cy() + 9.0f, 26.0f, kText);
            if (!s.requests_in.empty()) // requests waiting, as a count
                count_badge(list, ink_, static_cast<int>(s.requests_in.size()), x + w - 4.0f, rect.cy(), 30.0f);
        }
        else if (i == 1)
            ui::text(list, ink_.fonts.semibold, "Direct messages", x + 4.0f, y + 36.0f, 20.0f, kFaint);
        else
        {
            const hub::DmRow &d = dms[static_cast<std::size_t>(i - 2)];
            if (focused)
                list.rounded_rect(rect, 12.0f, kRaisedHigh);
            const float acx = x + 28.0f;
            if (d.group)
            {
                list.circle(acx, rect.cy(), 24.0f, kRaisedHigh);
                people_glyph(list, acx, rect.cy(), 30.0f, kText);
            }
            else
            {
                discord::User face = face_of(m.people, d.user_id, d.title);
                face.voice_room.clear();
                avatar(list, ink_, face, acx, rect.cy(), 24.0f);
            }
            float right = x + w - 4.0f;
            if (d.unread > 0)
                right -= count_badge(list, ink_, d.unread, right, rect.cy(), 30.0f) + 10.0f;
            if (d.in_call)
            {
                speaking_bars(list, right - 12.0f, rect.cy(), 22.0f, kOnline);
                right -= 34.0f;
            }
            const bool bold = d.unread > 0 || focused;
            const float tx = x + 66.0f;
            const std::string title = fit(ink_.fonts.semibold, d.title, 25.0f, right - tx - 8.0f);
            ui::text(list, bold ? ink_.fonts.semibold : ink_.fonts.regular, title, tx, rect.cy() - 2.0f, 25.0f,
                     bold ? kText : kDim);
            std::string sub = d.group ? "Group" : std::string();
            if (!d.group)
                if (const discord::User *u = m.people.find(d.user_id))
                    sub = hub::activity_line(*u);
            if (d.in_call)
                sub = "Call in progress";
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, sub, 19.0f, right - tx - 8.0f), tx,
                     rect.cy() + 24.0f, 19.0f, kFaint);
        }
        if (focused)
            focus_outline(list, rect, 12.0f, 1.0f);
    }
    if (dms.empty())
        ui::text(list, ink_.fonts.regular, "No direct messages yet.", x + 4.0f, kListTop + 160.0f, 22.0f, kFaint);
    list.pop_clip();
}

void Hub::draw_guild_column(const discord::Snapshot &s, const discord::Guild &g, DrawList &list) const
{
    const float x = kColX + 20.0f, w = kColW - 40.0f;
    ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, g.name, 40.0f, w), x, 74.0f, 40.0f, kText);
    ui::text(list, ink_.fonts.regular, compact(g.members) + " members", x, 102.0f, 20.0f, kFaint);
    list.rounded_rect({kColX, kHeaderH - 2.0f, kColW, 2.0f}, 0.0f, kLine);
    const Model &m = model(s);
    const std::vector<ChannelRow> &rows = m.channels;
    const int at = column_row(m);
    list.push_clip({kColX, kHeaderH, kColW, kListBottom - kHeaderH});
    const RowRange view = hub::rows_in_view(m.column, column_scroll_.value, kHeaderH, kListBottom);
    frame_.drawn += view.size();
    for (int i = view.first; i < view.last; ++i)
    {
        const ChannelRow &r = rows[static_cast<std::size_t>(i)];
        const ColumnRow &l = m.column[static_cast<std::size_t>(i)];
        const float y = l.y - column_scroll_.value;
        const bool focused = zone_ == Zone::column && i == at;
        const Rect rect{x - 8.0f, y + 3.0f, w + 16.0f, l.h - 6.0f};
        if (focused || (r.kind != ChannelRow::Kind::member && r.connected))
            list.rounded_rect(rect, 10.0f, kRaisedHigh);
        switch (r.kind)
        {
        case ChannelRow::Kind::category:
            caret(list, x + 8.0f, rect.cy(), 6.0f, !r.collapsed, kFaint);
            ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, r.name, 20.0f, w - 40.0f), x + 26.0f,
                     rect.cy() + 7.0f, 20.0f, focused ? kText : kFaint);
            break;
        case ChannelRow::Kind::text: {
            const bool lit = r.unread || r.mention || focused;
            if (r.unread || r.mention) // the unread mark on the column's edge
                list.rounded_rect({kColX, rect.cy() - 5.0f, 4.0f, 10.0f}, 2.0f, kText);
            ui::text(list, ink_.fonts.semibold, r.announcement ? "!" : "#", x + 16.0f, rect.cy() + 10.0f, 30.0f,
                     lit ? kText : kFaint, gfx::Align::center);
            float right = x + w - 4.0f;
            if (r.mentions > 0)
                right -= count_badge(list, ink_, r.mentions, right, rect.cy(), 28.0f) + 8.0f;
            ui::text(list, lit ? ink_.fonts.semibold : ink_.fonts.regular,
                     fit(ink_.fonts.regular, r.name, 24.0f, right - x - 48.0f), x + 42.0f, rect.cy() + 8.0f, 24.0f,
                     lit ? kText : kDim);
            break;
        }
        case ChannelRow::Kind::voice: {
            speaker(list, x + 16.0f, rect.cy(), 24.0f, r.connected ? kOnline : focused ? kText : kFaint);
            // People in it, out of the limit when there is one (an empty channel says 0).
            const std::string count = r.limit > 0 ? std::to_string(r.count) + "/" + std::to_string(r.limit)
                                                  : std::to_string(r.count);
            const float cw = ink_.fonts.semibold.measure(count, 19.0f) + 22.0f;
            const Rect pill{x + w - cw, rect.cy() - 15.0f, cw, 30.0f};
            // The channel we are in: the call timer before the count, ticking from the local clock.
            float timer_w = 0.0f;
            if (r.connected)
                if (const std::string timer = discord::call_timer(s.voice, discord::steady_now_ms(), r.id);
                    !timer.empty())
                {
                    timer_w = ink_.fonts.semibold.measure(timer, 19.0f) + 14.0f;
                    ui::text(list, ink_.fonts.semibold, timer, pill.x - 10.0f, rect.cy() + 7.0f, 19.0f, kOnline,
                             gfx::Align::right);
                }
            list.rounded_rect(pill, 15.0f, r.count > 0 ? Color::rgb(0x2e3a33) : kRaised);
            ui::text(list, ink_.fonts.semibold, count, pill.cx(), pill.cy() + 7.0f, 19.0f, r.count > 0 ? kOnline : kFaint,
                     gfx::Align::center);
            ui::text(list, focused ? ink_.fonts.semibold : ink_.fonts.regular,
                     fit(ink_.fonts.regular, r.name, 24.0f, w - cw - timer_w - 60.0f), x + 42.0f, rect.cy() + 8.0f,
                     24.0f, focused || r.connected ? kText : kDim);
            break;
        }
        case ChannelRow::Kind::member: {
            discord::User face = face_of(m.people, r.id, r.name);
            face.voice_room.clear();
            if (r.speaking)
                list.ring(x + 58.0f, rect.cy(), 17.0f, 3.0f, kOnline);
            avatar(list, ink_, face, x + 58.0f, rect.cy(), 14.0f, false);
            // Not known yet: "Loading…" in the faint ink, repainted with the name when it lands.
            // After the name, right to left as desktop: muted, then the screen share and the camera.
            float mx = x + w - 14.0f;
            if (r.muted)
            {
                mic_off(list, mx, rect.cy(), 20.0f, kFaint);
                mx -= 30.0f;
            }
            if (r.screen)
            {
                screen_mark(list, mx, rect.cy(), 22.0f, kDnd);
                mx -= 32.0f;
            }
            if (r.camera)
            {
                camera_mark(list, mx, rect.cy(), 22.0f, kDim);
                mx -= 32.0f;
            }
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, face.name, 21.0f, mx - (x + 84.0f) + 6.0f),
                     x + 84.0f, rect.cy() + 7.0f, 21.0f, r.loading ? kFaint : r.connected ? kText : kDim);
            break;
        }
        }
        if (focused)
            focus_outline(list, rect, 10.0f, 1.0f);
    }
    if (rows.empty())
        ui::text(list, ink_.fonts.regular, "No channels you can see.", x, kListTop + 40.0f, 22.0f, kFaint);
    list.pop_clip();
}

// The account at the foot of the column: face, name, and the call when there is one.
void Hub::draw_me(const discord::Snapshot &s, DrawList &list) const
{
    const Rect r{kColX, 1080.0f - kMeH, kColW, kMeH};
    list.rounded_rect(r, 0.0f, Color::rgb(0x15171c));
    discord::User me = s.me;
    me.voice_room.clear();
    avatar(list, ink_, me, r.x + 50.0f, r.cy(), 28.0f);
    ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, me.name, 24.0f, 220.0f), r.x + 92.0f, r.cy() - 2.0f,
             24.0f, kText);
    const discord::Voice &v = s.voice;
    ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, v.active() ? voice_status(v) : std::string("Online"), 19.0f, 230.0f),
             r.x + 92.0f, r.cy() + 24.0f, 19.0f, v.active() ? kOnline : kFaint);
    if (v.active())
    {
        const bool muted = v.muted || v.system_mute;
        if (muted)
            mic_off(list, r.x + r.w - 96.0f, r.cy(), 30.0f, kDnd);
        else
            mic(list, r.x + r.w - 96.0f, r.cy(), 30.0f, kDim);
        headphones(list, r.x + r.w - 46.0f, r.cy(), 30.0f, v.deafened ? kDnd : kDim, v.deafened);
    }
}

void Hub::draw_content(const discord::Snapshot &s, DrawList &list) const
{
    if (selected_.empty())
        draw_friends(s, list);
    else if (const discord::Guild *g = discord::find_guild(s, selected_))
        draw_channel(s, *g, list);

    // Hints for the focused column.
    ui::Hint hints[6];
    int n = 0;
    if (zone_ == Zone::rail)
    {
        hints[n++] = {ui::Button::cross, "Open"};
        hints[n++] = {ui::Button::circle, "Quit"};
    }
    else if (zone_ == Zone::column)
    {
        hints[n++] = {ui::Button::cross, selected_.empty() ? "Open" : "Open / Join"};
        hints[n++] = {ui::Button::circle, "Servers"};
    }
    else
    {
        // What Cross does on the focused row: an Active Now row joins (or shows the person).
        const hub::HomeRow *row = nullptr;
        const Model &m = model(s);
        if (const int at = content_row(m); at >= 0)
            row = &m.home[static_cast<std::size_t>(at)];
        if (row && row->kind == hub::HomeRow::Kind::section)
            hints[n++] = {ui::Button::cross, row->open ? "Close" : "Open"};
        else if (row && row->kind == hub::HomeRow::Kind::active)
            hints[n++] = {ui::Button::cross, row->active.joinable() ? "Join" : "Show"};
        else if (row && row->kind == hub::HomeRow::Kind::request)
        {
            hints[n++] = {ui::Button::cross, row->request.incoming ? "Accept" : "Cancel"};
            if (row->request.incoming)
                hints[n++] = {ui::Button::triangle, "Ignore"};
        }
        else
        {
            hints[n++] = {ui::Button::cross, "Message"};
            hints[n++] = {ui::Button::triangle, "Join voice"};
        }
        hints[n++] = {ui::Button::circle, "Back"};
    }
    hints[n++] = {ui::Button::options, "Settings"};
    if (selected_.empty()) // Home: the profile, and from it the call (screens/self_sheet.hpp)
        hints[n++] = {ui::Button::square, "Profile"};
    else if (s.voice.active())
        hints[n++] = {ui::Button::square, "Call"};
    list.rounded_rect({kContentX, 1000.0f, kContentW, 80.0f}, 0.0f, kGround);
    draw_hints(list, ink_, hints, n);
}

void Hub::draw_friends(const discord::Snapshot &s, DrawList &list) const
{
    const float x = kContentX + 48.0f, w = kContentW - 96.0f;
    people_glyph(list, x + 22.0f, 62.0f, 44.0f, kText);
    ui::text(list, ink_.fonts.display, "Friends", x + 60.0f, 78.0f, 44.0f, kText);
    std::string sub = std::to_string(s.friends_online) + " online";
    if (!s.requests_in.empty())
        sub += " · " + std::to_string(s.requests_in.size()) + " requests waiting";
    ui::text(list, ink_.fonts.regular, sub, x + w, 74.0f, 22.0f, kDim, gfx::Align::right);
    list.rounded_rect({kContentX, kHeaderH - 2.0f, kContentW, 2.0f}, 0.0f, kLine);

    const Model &m = model(s);
    const std::vector<hub::HomeRow> &rows = m.home;
    const int at = content_row(m);
    const bool any_friend = std::any_of(rows.begin(), rows.end(), [](const hub::HomeRow &r) {
        return r.kind == hub::HomeRow::Kind::person ||
               (r.kind == hub::HomeRow::Kind::section && r.section == hub::Section::offline);
    });
    list.push_clip({kContentX, kHeaderH, kContentW, kContentBottom - kHeaderH});
    const RowRange view = hub::rows_in_view(m.content, content_scroll_.value, kHeaderH, kContentBottom);
    frame_.drawn += view.size();
    for (int i = view.first; i < view.last; ++i)
    {
        const hub::HomeRow &r = rows[static_cast<std::size_t>(i)];
        const ColumnRow &l = m.content[static_cast<std::size_t>(i)];
        const float y = l.y - content_scroll_.value;
        if (r.kind == hub::HomeRow::Kind::section) // one row that opens: "Friend requests (3)"
        {
            const bool focused = zone_ == Zone::content && i == at;
            const Rect rect{x - 12.0f, y + 2.0f, w + 24.0f, l.h - 4.0f};
            if (focused)
                list.rounded_rect(rect, 14.0f, kRaisedHigh);
            caret(list, x + 8.0f, rect.cy(), 7.0f, r.open, focused ? kText : kDim);
            ui::text(list, ink_.fonts.semibold, std::string(r.label) + " (" + std::to_string(r.count) + ")", x + 32.0f,
                     rect.cy() + 7.5f, 22.0f, focused ? kText : kDim);
            if (focused)
                focus_outline(list, rect, 14.0f, 1.0f);
            continue;
        }
        if (r.kind == hub::HomeRow::Kind::header)
        {
            ui::text(list, ink_.fonts.semibold, std::string(r.label) + " — " + std::to_string(r.count), x, y + 40.0f,
                     21.0f, i == 0 ? kDim : kFaint);
            continue;
        }
        if (r.kind == hub::HomeRow::Kind::active_empty)
        {
            // Nobody up to anything: one quiet card, not a hole in the page.
            const Rect card{x - 12.0f, y + 4.0f, w + 24.0f, l.h - 8.0f};
            list.rounded_rect(card, 14.0f, kRaised);
            speaker(list, x + 30.0f, card.cy(), 30.0f, kFaint);
            ui::text(list, ink_.fonts.semibold, "It's quiet for now", x + 72.0f, card.cy() - 4.0f, 23.0f, kDim);
            ui::text(list, ink_.fonts.regular,
                     fit(ink_.fonts.regular, "Friends in voice, streaming, playing or listening show up here.", 19.0f,
                         w - 90.0f),
                     x + 72.0f, card.cy() + 22.0f, 19.0f, kFaint);
            continue;
        }
        if (r.kind == hub::HomeRow::Kind::request)
        {
            const bool focused = zone_ == Zone::content && i == at;
            const discord::FriendRequestRow &rq = r.request;
            const Rect rect{x - 12.0f, y + 2.0f, w + 24.0f, l.h - 4.0f};
            list.rounded_rect(rect, 14.0f, focused ? kRaisedHigh : kRaised);
            discord::User face = r.user ? *r.user : discord::loading_user(rq.user_id);
            face.voice_room.clear();
            avatar(list, ink_, face, x + 34.0f, rect.cy(), 30.0f, false);
            const float tx = x + 84.0f;
            float right = x + w - 12.0f;
            const discord::FriendRequests::State st = friend_requests_.state(rq.user_id);
            auto pill = [&](const char *word, bool primary) {
                const float bw = ink_.fonts.semibold.measure(word, 21.0f) + 40.0f;
                const Rect p{right - bw, rect.cy() - 21.0f, bw, 42.0f};
                const bool lit = primary && focused;
                list.rounded_rect(p, 21.0f, lit ? kCoral : kRaisedHigh);
                ui::text(list, ink_.fonts.semibold, word, p.cx(), p.cy() + 7.5f, 21.0f, lit ? kOnCoral : kText,
                         gfx::Align::center);
                right = p.x - 12.0f;
            };
            if (st != discord::FriendRequests::State::pending)
            {
                if (rq.incoming)
                {
                    pill("Ignore", false);
                    pill("Accept", true);
                }
                else
                    pill("Cancel", true);
            }
            std::string line = friend_requests_.status(rq.user_id);
            if (line.empty())
                line = std::string(rq.incoming ? "Incoming friend request" : "Outgoing friend request") +
                       (rq.username.empty() ? std::string() : " · @" + rq.username);
            ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, rq.name, 26.0f, right - tx), tx,
                     rect.cy() - 4.0f, 26.0f, rq.loading ? kFaint : kText);
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 20.0f, right - tx), tx, rect.cy() + 24.0f,
                     20.0f, st == discord::FriendRequests::State::failed ? kDnd : kDim);
            if (focused)
                focus_outline(list, rect, 14.0f, 1.0f);
            continue;
        }
        const discord::User &u = *r.user;
        const bool focused = zone_ == Zone::content && i == at;
        if (r.kind == hub::HomeRow::Kind::active)
        {
            const hub::ActiveRow &a = r.active;
            const Rect rect{x - 12.0f, y + 2.0f, w + 24.0f, l.h - 4.0f};
            list.rounded_rect(rect, 14.0f, focused ? kRaisedHigh : kRaised);
            if (a.in_voice) // in a call: the ring the call view draws around a talker
                list.ring(x + 34.0f, rect.cy(), 35.0f, 3.0f, kOnline);
            discord::User face = u;
            face.voice_room.clear(); // the ring above says it; no second voice mark
            avatar(list, ink_, face, x + 34.0f, rect.cy(), 30.0f);
            const float tx = x + 84.0f;
            float right = x + w - 12.0f;
            if (a.joinable()) // the one-press action, as a pill
            {
                const float bw = 128.0f;
                const Rect pill{right - bw, rect.cy() - 22.0f, bw, 44.0f};
                list.rounded_rect(pill, 22.0f, focused ? kCoral : kRaisedHigh);
                speaker(list, pill.x + 30.0f, pill.cy(), 22.0f, focused ? kOnCoral : kOnline);
                ui::text(list, ink_.fonts.semibold, "Join", pill.x + 52.0f, pill.cy() + 8.0f, 22.0f,
                         focused ? kOnCoral : kText);
                right = pill.x - 16.0f;
            }
            if (a.live)
            {
                const float lw = ink_.fonts.semibold.measure("LIVE", 17.0f) + 20.0f;
                const Rect tag{right - lw, rect.cy() - 14.0f, lw, 28.0f};
                list.rounded_rect(tag, 8.0f, kCoral);
                ui::text(list, ink_.fonts.semibold, "LIVE", tag.cx(), tag.cy() + 6.0f, 17.0f, kOnCoral, gfx::Align::center);
                right = tag.x - 12.0f;
            }
            ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, u.name, 26.0f, right - tx), tx,
                     rect.cy() - 4.0f, 26.0f, kText);
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, a.line, 20.0f, right - tx), tx,
                     rect.cy() + 24.0f, 20.0f, a.in_voice ? kOnline : kDim);
            if (focused)
                focus_outline(list, rect, 14.0f, 1.0f);
            continue;
        }
        const Rect rect{x - 12.0f, y + 2.0f, w + 24.0f, l.h - 4.0f};
        list.rounded_rect({x, y, w, 1.0f}, 0.0f, kLine);
        if (focused)
            list.rounded_rect(rect, 14.0f, kRaisedHigh);
        avatar(list, ink_, u, x + 34.0f, rect.cy(), 30.0f);
        const std::string line = hub::activity_line(u);
        const float tx = x + 84.0f;
        // Actions on the right, as round buttons with our own marks.
        const float bx = x + w - 34.0f;
        list.circle(bx, rect.cy(), 26.0f, focused ? kCoral : kRaised);
        home_glyph(list, bx, rect.cy(), 26.0f, focused ? kOnCoral : kDim, focused ? kCoral : kRaised);
        float right = bx - 40.0f;
        if (!u.voice_room.empty())
        {
            list.circle(bx - 66.0f, rect.cy(), 26.0f, kRaised);
            speaker(list, bx - 66.0f, rect.cy(), 26.0f, kOnline);
            right -= 66.0f;
        }
        ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, u.name, 26.0f, right - tx), tx,
                 line.empty() ? rect.cy() + 9.0f : rect.cy() - 4.0f, 26.0f, kText);
        if (!line.empty())
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 20.0f, right - tx), tx, rect.cy() + 24.0f,
                     20.0f, kDim);
        if (focused)
            focus_outline(list, rect, 14.0f, 1.0f);
    }
    if (!any_friend) // below Active Now's quiet card
        empty_note(list, ink_, {x, m.content.back().y + m.content.back().h + 24.0f - content_scroll_.value, w, 200.0f},
                   "No friends yet", "Friends you add on Discord show up here.");
    list.pop_clip();
    if (note_left_ > 0.0f)
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, note_, 21.0f, w), x, 980.0f, 21.0f, kDnd);
    else if (!s.friend_error.empty())
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, s.friend_error, 21.0f, w), x, 980.0f, 21.0f, kDnd);
}

// The focused channel: the last lines of a text channel, or who is in a voice channel.
void Hub::draw_channel(const discord::Snapshot &s, const discord::Guild &g, DrawList &list) const
{
    const float x = kContentX + 48.0f, w = kContentW - 96.0f;
    const Model &m = model(s);
    const std::vector<ChannelRow> &rows = m.channels;
    const ChannelRow *r = nullptr;
    if (const int at = column_row(m); at >= 0)
        r = &rows[static_cast<std::size_t>(at)];
    if (r && r->kind == ChannelRow::Kind::member) // a moderatable occupant: show their voice channel
        for (const ChannelRow &v : rows)
            if (v.kind == ChannelRow::Kind::voice && v.id == r->channel_id)
                r = &v;
    if (!r || r->kind == ChannelRow::Kind::category)
    {
        // The server itself: its banner and a line.
        scene(list, ink_, g.art, {x, 60.0f, w, 360.0f}, kCardRadius, g.banner_url);
        ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, g.name, 56.0f, w), x, 500.0f, 56.0f, kText);
        ui::text(list, ink_.fonts.regular, compact(g.members) + " members · " + std::to_string(g.rooms.size()) +
                     " voice channels", x, 548.0f, 24.0f, kDim);
        return;
    }
    if (r->kind == ChannelRow::Kind::voice)
    {
        speaker(list, x + 22.0f, 62.0f, 40.0f, r->connected ? kOnline : kText);
        ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, r->name, 44.0f, w - 300.0f), x + 60.0f, 78.0f, 44.0f, kText);
        const std::string count = r->count == 0 ? std::string("Nobody here yet")
                                  : std::to_string(r->count) + (r->limit > 0 ? " of " + std::to_string(r->limit) : "") +
                                        " in voice";
        ui::text(list, ink_.fonts.regular, count, x + w, 74.0f, 22.0f, kDim, gfx::Align::right);
        list.rounded_rect({kContentX, kHeaderH - 2.0f, kContentW, 2.0f}, 0.0f, kLine);
        const auto seats = s.seats.find(r->id);
        int i = 0;
        if (seats != s.seats.end())
            for (const discord::VoiceSeat &seat : seats->second)
            {
                const float cx = x + 90.0f + static_cast<float>(i % 5) * 230.0f;
                const float cy = 260.0f + static_cast<float>(i / 5) * 230.0f;
                if (i == kStageFaces)
                    break;
                discord::User face = face_of(m.people, seat.user_id, {});
                face.voice_room.clear();
                if (seat.speaking || s.voice.speaking.count(seat.user_id))
                    list.ring(cx, cy, 72.0f, 5.0f, kOnline);
                avatar(list, ink_, face, cx, cy, 64.0f, false);
                if (seat.muted || seat.deafened)
                {
                    list.circle(cx + 46.0f, cy + 46.0f, 20.0f, kGround);
                    mic_off(list, cx + 46.0f, cy + 46.0f, 24.0f, kDim);
                }
                ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, face.name, 24.0f, 210.0f), cx, cy + 104.0f,
                         24.0f, kText, gfx::Align::center);
                ++i;
            }
        if (i == 0)
            empty_note(list, ink_, {x, kContentTop + 40.0f, w, 200.0f}, "This voice channel is empty",
                       "Press Cross to join it; others see you here.");
        const char *action = r->connected ? "You are in this call · Cross opens it" : "Cross joins this voice channel";
        ui::text(list, ink_.fonts.semibold, action, x, 960.0f, 24.0f, r->connected ? kOnline : kCoral);
        return;
    }
    // A text channel: its topic and the last few lines when they are loaded.
    const discord::Channel *c = nullptr;
    for (const discord::Channel &ch : g.channels)
        if (ch.id == r->id)
            c = &ch;
    ui::text(list, ink_.fonts.display, (r->announcement ? "! " : "# ") + fit(ink_.fonts.display, r->name, 44.0f, w - 40.0f),
             x, 78.0f, 44.0f, kText);
    list.rounded_rect({kContentX, kHeaderH - 2.0f, kContentW, 2.0f}, 0.0f, kLine);
    float y = kContentTop + 30.0f;
    if (c && !c->topic.empty())
    {
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, c->topic, 22.0f, w), x, y, 22.0f, kDim);
        y += 50.0f;
    }
    const auto it = s.messages.find(r->id);
    if (it == s.messages.end() || !it->second || it->second->empty())
    {
        empty_note(list, ink_, {x, y, w, 200.0f}, "Open the channel to read it", "Cross opens the chat with its history.");
        return;
    }
    const std::vector<discord::Message> &ms = *it->second;
    const std::size_t first = ms.size() > 9 ? ms.size() - 9 : 0;
    for (std::size_t i = first; i < ms.size(); ++i, y += 88.0f)
    {
        const discord::Message &message = ms[i];
        discord::User face = face_of(m.people, message.author_id, message.author_name);
        if (face.avatar_url.empty())
            face.avatar_url = message.author_avatar_url;
        face.voice_room.clear();
        avatar(list, ink_, face, x + 26.0f, y + 6.0f, 24.0f, false);
        const float nw = ui::text(list, ink_.fonts.semibold, face.name, x + 66.0f, y, 22.0f, kText);
        ui::text(list, ink_.fonts.regular, ago(s.now_ms, message.time_ms), x + 66.0f + nw + 14.0f, y, 18.0f, kFaint);
        std::string line = discord::plain_text(message);
        for (char &ch : line)
            if (ch == '\n')
                ch = ' ';
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 22.0f, w - 70.0f), x + 66.0f, y + 32.0f, 22.0f,
                 Color::rgb(0xd5d9e0));
    }
}

} // namespace screens
