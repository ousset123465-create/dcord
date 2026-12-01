// SPDX-License-Identifier: AGPL-3.0-or-later
// The Hub's controller flow, as Discord's tablet layout: rail -> column -> content and back, a
// server picked as focus lands on it, folders open with Cross, a category collapses, a text
// channel opens, an (empty) voice channel joins, a DM opens, a friend is messaged or joined.
#include "../app/src/screens/hub.cpp"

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
const Guild *find_guild(const Snapshot &snapshot, const std::string &id)
{
    for (const Guild &g : snapshot.guilds)
        if (g.id == id)
            return &g;
    return nullptr;
}
} // namespace discord

namespace
{
discord::Guild guild(const std::string &id, const std::string &name)
{
    discord::Guild g;
    g.id = id;
    g.name = name;
    return g;
}
discord::Conversation dm(const std::string &channel, const std::string &title, const std::string &user, std::int64_t t)
{
    discord::Conversation c;
    c.channel_id = channel;
    c.title = title;
    c.user_id = user;
    c.time_ms = t;
    return c;
}
discord::GuildFolder folder(const std::string &id, const std::vector<std::string> &guilds)
{
    discord::GuildFolder f;
    f.id = id;
    f.guild_ids = guilds;
    return f;
}
} // namespace

int main()
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::Hub hub(ink);
    hui::ui::Feedback feedback;

    discord::Snapshot s;
    s.me.id = "1";
    s.me.name = "me";
    discord::User amy;
    amy.id = "3";
    amy.name = "amy";
    amy.presence = discord::Presence::online;
    amy.is_friend = true;
    amy.voice_room = "Lounge";
    discord::User bob = amy;
    bob.id = "4";
    bob.name = "bob";
    bob.voice_room.clear();
    s.friends = {bob, amy};
    s.dms = {dm("502", "Squad", "", 9), dm("501", "bob", "4", 5)};
    s.dm_by_user = {{"4", "501"}};
    discord::Guild lone = guild("300", "Gamma");
    discord::Guild alpha = guild("100", "Alpha");
    discord::Category talk;
    talk.id = "12";
    talk.name = "Talk";
    alpha.categories = {talk};
    discord::Channel general;
    general.id = "21";
    general.name = "general";
    discord::Channel chat;
    chat.id = "24";
    chat.name = "chat";
    chat.category_id = "12";
    chat.category_pos = 0;
    alpha.channels = {general, chat};
    discord::Room empty_vc;
    empty_vc.id = "31";
    empty_vc.name = "Empty";
    empty_vc.category_id = "12";
    empty_vc.category_pos = 0;
    discord::Room lounge = empty_vc;
    lounge.id = "32";
    lounge.name = "Lounge";
    lounge.position = 1;
    alpha.rooms = {empty_vc, lounge};
    discord::Guild beta = guild("200", "Beta");
    s.guilds = {lone, alpha, beta};
    s.folders = {folder("", {"300"}), folder("77", {"100", "200"})};
    discord::VoiceSeat seat;
    seat.user_id = "3";
    s.seats["32"] = {seat};

    auto nav = [&](hui::Direction d) {
        hui::InputFrame in;
        in.nav = d;
        hub.update(s, in, 0.016f, feedback);
    };
    auto press = [&](hui::Action a) {
        hui::InputFrame in;
        in.pressed = hui::action_bit(a);
        hub.update(s, in, 0.016f, feedback);
    };
    using Z = screens::Hub::Zone;
    using D = hui::Direction;
    using A = hui::Action;

    // Home, on Friends in the column. Right goes into the content: Active Now first, where amy
    // (in the Lounge) joins with one press of Cross.
    hub.update(s, {}, 0.016f, feedback);
    assert(hub.zone() == Z::column && hub.selected().empty());
    nav(D::right);
    assert(hub.zone() == Z::content);
    press(A::confirm); // Active Now: amy in the Lounge -> join it
    std::optional<screens::HomeOpen> open = hub.take_open();
    assert(open && open->join && open->guild_id == "100" && open->channel_id == "32");
    nav(D::down); // amy in the friends list (A-Z): Triangle joins her too
    press(A::north);
    open = hub.take_open();
    assert(open && open->join && open->guild_id == "100" && open->channel_id == "32");
    nav(D::down); // bob: Cross messages him in the DM there is
    press(A::confirm);
    open = hub.take_open();
    assert(open && !open->join && open->channel_id == "501" && open->user_id == "4");
    press(A::north); // bob is in no voice channel: nothing
    assert(!hub.take_open());
    press(A::back);
    assert(hub.zone() == Z::column);
    nav(D::down); // the first DM (Squad, latest)
    press(A::confirm);
    open = hub.take_open();
    assert(open && open->channel_id == "502" && open->guild_id.empty());
    puts("hub nav: Home column -> friends list, message, join a friend's voice channel, open a DM passed");

    // The rail: Gamma (a lone server) is selected as soon as it has the focus.
    nav(D::left);
    assert(hub.on_rail());
    nav(D::down);
    assert(hub.selected() == "300");
    nav(D::down); // the Games folder: focus, nothing selected yet
    assert(hub.selected() == "300");
    press(A::confirm); // opens: Alpha and Beta below it
    nav(D::down);
    assert(hub.selected() == "100");
    nav(D::right);
    assert(hub.zone() == Z::column);
    // Alpha's column: general, Talk, chat, Empty, Lounge (amy below it, not focusable).
    press(A::confirm);
    open = hub.take_open();
    assert(open && open->guild_id == "100" && open->channel_id == "21" && !open->join);
    nav(D::down); // Talk
    nav(D::down); // chat
    nav(D::down); // Empty voice channel: Cross joins it
    press(A::confirm);
    open = hub.take_open();
    assert(open && open->join && open->channel_id == "31");
    nav(D::down); // Lounge
    nav(D::down); // nothing below (amy's row is not a stop)
    press(A::confirm);
    open = hub.take_open();
    assert(open && open->join && open->channel_id == "32");
    nav(D::up);
    nav(D::up);
    nav(D::up); // Talk: Cross collapses it, its channels go
    press(A::confirm);
    assert(!hub.take_open());
    nav(D::down); // nothing below a collapsed last category
    press(A::confirm); // still on Talk: opens it again
    assert(!hub.take_open());
    nav(D::down);
    press(A::confirm);
    open = hub.take_open();
    assert(open && open->channel_id == "24");
    // Back to the rail, close the folder: the selection stays on Alpha.
    press(A::back);
    assert(hub.on_rail());
    nav(D::up);
    press(A::confirm);
    assert(hub.selected() == "100");
    puts("hub nav: rail selects on focus, folders open/close, column opens text, joins empty and occupied voice "
         "channels, skips occupants, collapses a category passed");

    // The rail's voice tooltip: on the closed Games folder, the people in its servers' voice
    // channels; in our call, the timer too; elsewhere on the rail or off it, nothing.
    assert(hub.on_rail());
    const std::string tip = hub.rail_tooltip(s, 0);
    assert(tip.size() > 9 && tip.find(" in voice") != std::string::npos && tip.rfind("In call", 0) != 0);
    s.voice.state = discord::VoiceState::connected;
    s.voice.channel_id = "32";
    s.voice.guild_id = "100";
    s.voice.connected_steady_ms = 1000;
    assert(hub.rail_tooltip(s, 1000 + 65000).rfind("In call · ", 0) == 0);
    assert(hub.rail_tooltip(s, 1000 + 65000).find(" · 1:05") != std::string::npos);
    nav(D::up); // Gamma: no voice there
    assert(hub.rail_tooltip(s, 2000).empty());
    nav(D::right); // off the rail
    assert(hub.rail_tooltip(s, 2000).empty());
    puts("hub nav: rail voice tooltip with people count and our call timer, none elsewhere passed");
    return 0;
}
