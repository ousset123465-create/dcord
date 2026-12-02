// SPDX-License-Identifier: AGPL-3.0-or-later
// The UI batch's pure logic: the call grid's layout maths per participant count, the tile state
// and the video plan (at most 4 fetching, tier by tile size, inside the pixel budget), the voice
// channel occupant marks, inline image sizing, the friend-request and moderator-action state
// machines and their permission gating, settings validation, and the Request bridge.
#include "../app/src/discord/call_grid.hpp"
#include "../app/src/discord/friend_requests.hpp"
#include "../app/src/discord/inline_image.hpp"
#include "../app/src/discord/mod_actions.hpp"
#include "../app/src/discord/occupant_badges.hpp"
#include "../app/src/discord/profile_settings.hpp"
#include "../app/src/discord/ui_actions.hpp"

#include <cmath>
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

using namespace discord;
namespace g = discord::grid;

// A wide grid area under a title, above the controls.
static const g::Box kArea{72.0f, 214.0f, 1776.0f, 560.0f};

static int grid_tests()
{
    // The layout itself (every count and area, gaps, full rows, navigation) is tests/call_layout.cpp.
    // Cover fill: a 16:9 frame in a square crops its sides; a portrait one crops top and bottom.
    {
        const g::Box uv = g::cover_uv(640, 360, 300, 300);
        CHECK(std::fabs(uv.w - 0.5625f) < 0.001f && std::fabs(uv.x - 0.21875f) < 0.001f && uv.h == 1.0f);
        const g::Box tall = g::cover_uv(360, 640, 300, 300);
        CHECK(tall.w == 1.0f && std::fabs(tall.h - 0.5625f) < 0.001f);
    }
    std::printf("ok grid: cover uv\n");
    return 0;
}

static int tile_tests()
{
    Snapshot s;
    s.me.id = "1";
    s.voice.state = VoiceState::connected;
    s.voice.channel_id = "32";
    s.voice.cameras = {"2", "3", "4", "5", "6"};
    s.voice.screens = {"6"};
    s.voice.user_audio["3"] = {50, true};
    s.thumbs["2"] = {7, 160, 90, 1};
    VideoBadges badges;
    std::vector<g::Tile> tiles;
    for (const char *id : {"1", "2", "3", "4", "5", "6"})
    {
        VideoBadges::In in;
        in.camera = s.voice.cameras.count(id) != 0;
        in.screen = s.voice.screens.count(id) != 0;
        badges.update(id, in, 0);
        g::Seat seat{id, std::string(id) == "4", std::string(id) == "5", std::string(id) == "5", false};
        tiles.push_back(g::tile_for(s, seat, badges));
    }
    CHECK(!tiles[0].video_on && !tiles[0].shows_video()); // text only: avatar + name
    CHECK(tiles[1].video_on && tiles[1].has_frame && tiles[1].shows_video()); // camera with a frame: video fills
    CHECK(tiles[2].video_on && !tiles[2].shows_video() && tiles[2].muted_for_me && tiles[2].volume == 50);
    CHECK(tiles[3].muted && !tiles[3].deafened);
    CHECK(tiles[4].deafened && tiles[4].speaking);
    CHECK(!tiles[5].video_on && tiles[5].shows_share() && tiles[1].cam_badge()); // a share is never played inline
    CHECK(tiles[5].badge == VideoBadge::screen && tiles[1].badge == VideoBadge::cam);
    g::Seat ring{"9", false, false, true, true};
    CHECK(!g::tile_for(s, ring, badges).speaking); // a ringing tile never shows speaking

    // The plan: 4 cameras and a share of six, at most 4 fetch, focused first, then speakers, then order.
    const g::Layout l = g::layout(6, kArea);
    std::vector<g::Want> plan = g::plan(l, tiles, 3);
    CHECK(plan.size() == 4);
    CHECK(plan[0].user_id == "4" && plan[1].user_id == "5" && plan[2].user_id == "2" && plan[3].user_id == "3");
    unsigned long px = 0;
    for (const g::Want &w : plan)
        px += static_cast<unsigned long>(w.max_w) * w.max_h;
    CHECK(px <= g::kPixelBudget);
    // Tier by tile side: a 272 px tile wants >= 272 px high -> T3 (360); budget steps the tail down.
    CHECK(g::tier_for_side(90) == 0 && g::tier_for_side(91) == 1 && g::tier_for_side(272) == 3 && g::tier_for_side(900) == 3);
    std::printf("  plan n=6 side=%.0f:", l.side);
    for (const g::Want &w : plan)
        std::printf(" %s@%ux%u", w.user_id.c_str(), w.max_w, w.max_h);
    std::printf("\n");
    // Two people, one camera: the big tile gets the top tier.
    const g::Layout l2 = g::layout(2, kArea);
    std::vector<g::Tile> two = {tiles[0], tiles[1]};
    const std::vector<g::Want> p2 = g::plan(l2, two, -1);
    CHECK(p2.size() == 1 && p2[0].user_id == "2" && p2[0].max_w == 640 && p2[0].max_h == 360);
    // Sixteen cameras: four fetch, small tiles, small tier.
    std::vector<g::Tile> sixteen(16, tiles[1]);
    for (int i = 0; i < 16; ++i)
        sixteen[static_cast<std::size_t>(i)].user_id = std::to_string(100 + i);
    const std::vector<g::Want> p16 = g::plan(g::layout(16, kArea), sixteen, -1);
    CHECK(p16.size() == 4 && p16[0].max_h == 180);
    // Behind "+N": not drawn, never fetched.
    std::vector<g::Tile> forty(40, tiles[1]);
    for (int i = 0; i < 40; ++i)
        forty[static_cast<std::size_t>(i)].user_id = std::to_string(200 + i);
    const g::Layout l40 = g::layout(40, kArea);
    for (const g::Want &w : g::plan(l40, forty, 39))
        CHECK(std::stoi(w.user_id) - 200 < l40.shown);
    // The wire form round-trips and refuses junk.
    const std::vector<g::Want> back = g::decode_plan(g::encode_plan(plan));
    CHECK(back.size() == plan.size() && back[0].user_id == "4" && back[0].max_w == plan[0].max_w);
    CHECK(g::decode_plan("x:1:1;12:9999:9999;;:3:4").size() == 1 && g::decode_plan("12:9999:9999")[0].max_w == 640);
    std::printf("ok tiles: video vs avatar, muted/deafened/speaking/for-me, badges; plan <=4, focus>speaking>order, tier by side, budget, +N never fetched, wire form\n");
    return 0;
}

static int occupant_tests()
{
    Snapshot s;
    s.me.id = "1";
    User f;
    f.id = "2";
    f.is_friend = true;
    f.streaming = true;
    f.voice_channel_id = "50";
    s.friends = {f};
    s.voice.state = VoiceState::connected;
    s.voice.channel_id = "40";
    s.voice.cameras = {"3", "4"};
    s.voice.screens = {"4"};
    VoiceSeat a{"3"}, b{"4"}, c{"2"}, d{"5"};
    CHECK(occupant_marks(s, "40", a).camera && !occupant_marks(s, "40", a).screen); // camera only
    CHECK(!occupant_marks(s, "40", b).camera && occupant_marks(s, "40", b).screen); // screen share only
    CHECK(occupant_marks(s, "50", c).screen && !occupant_marks(s, "50", c).camera); // a friend's Go Live elsewhere
    CHECK(!occupant_marks(s, "50", d).any());
    CHECK(!occupant_marks(s, "50", a).any()); // our call's list is not applied to another channel
    std::printf("ok occupant marks: camera, screen share, Go Live from the voice state, nothing for others\n");
    return 0;
}

static int inline_tests()
{
    Attachment a;
    a.image = true;
    a.url = "https://media.discordapp.net/attachments/1/2/p.png?format=png&width=440&height=248";
    a.full_url = "https://media.discordapp.net/attachments/1/2/p.png?ex=ab&format=jpeg&width=1760&height=990";
    const inline_image::Size src = inline_image::source_size(a);
    CHECK(src.known && src.w == 1760 && src.h == 990);
    const inline_image::Size drawn = inline_image::fit(src);
    CHECK(std::fabs(drawn.w / drawn.h - 1760.0f / 990.0f) < 0.01f && drawn.w <= 640.0f && drawn.h <= 400.0f);
    CHECK(drawn.w == 640.0f); // wide: the width limits
    const std::string u = inline_image::url_for(a, drawn);
    CHECK(u == "https://media.discordapp.net/attachments/1/2/p.png?ex=ab&format=jpeg&width=640&height=360");
    // Portrait: the height limits. Small: kept at its own size.
    Attachment p = a;
    p.full_url = "https://x/y.png?format=jpeg&width=600&height=860";
    CHECK(inline_image::fit(inline_image::source_size(p)).h == 400.0f);
    Attachment small = a;
    small.full_url = "https://x/y.png?format=jpeg&width=120&height=80";
    const inline_image::Size sm = inline_image::fit(inline_image::source_size(small));
    CHECK(sm.w == 120.0f && sm.h == 80.0f);
    // Unknown until the texture: 16:9 stand-in, then the texture's aspect.
    Attachment none = a;
    none.full_url.clear();
    CHECK(!inline_image::source_size(none).known && inline_image::source_size(none, 300, 600).h == 600.0f);
    CHECK(inline_image::url_for(none, drawn) == none.url);
    Message m;
    m.attachments = {a, p, none};
    m.attachments[2].image = false;
    CHECK(inline_image::image_count(m) == 2);
    std::printf("ok inline images: aspect kept within 640x400, small kept, sized proxy URL, 16:9 until known\n");
    return 0;
}

static int friend_tests()
{
    Snapshot s;
    s.me.id = "1";
    User zed, amy, bob;
    zed.id = "20", zed.name = "zed";
    amy.id = "21", amy.name = "Amy";
    bob.id = "22", bob.name = "bob";
    s.friends = {zed, amy, bob};
    s.requests_in = {"20", "21"};
    s.requests_out = {"22", "23"};
    const std::vector<FriendRequestRow> rows = friend_request_rows(s);
    CHECK(rows.size() == 4);
    CHECK(rows[0].name == "Amy" && rows[0].incoming && rows[1].name == "zed" && rows[1].incoming);
    CHECK(!rows[2].incoming && rows[2].name == "bob" && rows[3].loading && rows[3].name == "Loading…");

    FriendRequests fr;
    CHECK(!fr.act("21", FriendAct::cancel, true, 0)); // cancel is not for an incoming one
    CHECK(fr.act("21", FriendAct::accept, true, 0));
    CHECK(fr.state("21") == FriendRequests::State::pending && fr.status("21") == "Accepting…");
    CHECK(!fr.act("21", FriendAct::accept, true, 10)); // no double send while pending
    CHECK(fr.act("20", FriendAct::ignore, true, 0) && fr.act("22", FriendAct::cancel, false, 0));
    CHECK(!fr.act("23", FriendAct::accept, false, 0)); // accept is not for ours
    // RELATIONSHIP_ADD type 1 for amy (now a friend) and REMOVE for zed: both rows go.
    s.requests_in = {};
    fr.sync(s, 500);
    CHECK(fr.state("21") == FriendRequests::State::idle && fr.state("20") == FriendRequests::State::idle);
    // bob's cancel gets no answer: failed after the timeout, then retry is allowed.
    fr.sync(s, FriendRequests::kTimeoutMs - 1);
    CHECK(fr.state("22") == FriendRequests::State::pending);
    fr.sync(s, FriendRequests::kTimeoutMs);
    CHECK(fr.state("22") == FriendRequests::State::failed && !fr.status("22").empty());
    CHECK(fr.act("22", FriendAct::cancel, false, FriendRequests::kTimeoutMs + 1));
    // Discord refuses (friend_error): failed at once with its words.
    s.friend_error = "You need to verify your account.";
    fr.sync(s, FriendRequests::kTimeoutMs + 2);
    CHECK(fr.state("22") == FriendRequests::State::failed && fr.status("22") == s.friend_error);
    // An older failure still on screen does not fail a new press; the same words again do, once the
    // client cleared them for the new request.
    CHECK(fr.act("22", FriendAct::cancel, false, 20000));
    fr.sync(s, 20016);
    CHECK(fr.state("22") == FriendRequests::State::pending);
    s.friend_error.clear();
    fr.sync(s, 20032);
    s.friend_error = "You need to verify your account.";
    fr.sync(s, 20048);
    CHECK(fr.state("22") == FriendRequests::State::failed);
    std::printf("ok friend requests: in then out by name, accept/ignore for theirs, cancel for ours, pending blocks repeats, "
                "done when the tree drops them, timeout and Discord's error fail, retry\n");
    return 0;
}

// A guild that carries permission bits, as the patched client's Guild will.
struct PermGuild : Guild
{
    std::uint64_t permissions = 0;
};

static int mod_tests()
{
    Snapshot s;
    s.me.id = "1";
    Room a, b;
    a.id = "70", a.name = "Lounge";
    b.id = "71", b.name = "AFK";
    VoiceSeat target{"9"}, me{"1"};
    s.seats["70"] = {me, target};
    // Today's Guild has no bits: nothing is ever offered (never assumed).
    Guild plain;
    plain.id = "5";
    plain.rooms = {a, b};
    CHECK(mod::permissions_of(plain) == 0 && mod::items(s, plain, "9").empty());
    PermGuild pg;
    pg.id = "5";
    pg.rooms = {a, b};
    pg.permissions = mod::kMute | mod::kMove; // mute and move only
    std::vector<mod::Item> it = mod::items(s, pg, "9");
    CHECK(it.size() == 2 && it[0].act == mod::Act::mute && it[0].on && it[1].act == mod::Act::move); // no kick bit
    CHECK(mod::items(s, pg, "8").empty()); // not in voice and no kick: nothing
    pg.permissions = mod::kKick;
    CHECK(mod::items(s, pg, "8").size() == 1 && mod::items(s, pg, "8")[0].act == mod::Act::kick); // kick needs no voice
    CHECK(mod::items(s, pg, "1").empty()); // never kick ourselves
    pg.permissions = mod::kAdministrator; // Administrator: all four
    CHECK(mod::items(s, pg, "9").size() == 4);
    CHECK(mod::move_targets(s, pg, "9").size() == 1 && mod::move_targets(s, pg, "9")[0]->id == "71");
    CHECK(mod::has(mod::kAdministrator, mod::kKick) && !mod::has(mod::kMute, mod::kKick));

    // The flow: mute sends at once; move asks for a channel; kick asks first; Circle steps back.
    mod::Flow f;
    f.open("5", "9");
    mod::Command cmd;
    CHECK(f.pick({mod::Act::mute, "Server mute", true}, cmd, 0) && cmd.act == mod::Act::mute && cmd.on &&
          std::string(cmd.verb()) == "mute" && cmd.guild_id == "5" && cmd.user_id == "9");
    CHECK(f.stage() == mod::Flow::Stage::pending);
    f.finish(true, "");
    CHECK(f.stage() == mod::Flow::Stage::done && f.message() == "Done.");
    f.back();
    CHECK(f.stage() == mod::Flow::Stage::menu);
    CHECK(!f.pick({mod::Act::move, "Move to…", false}, cmd, 0) && f.stage() == mod::Flow::Stage::channels);
    CHECK(!f.pick_channel("", cmd, 0));
    CHECK(f.pick_channel("71", cmd, 0) && cmd.act == mod::Act::move && cmd.channel_id == "71");
    f.finish(false, "Missing Permissions");
    CHECK(f.stage() == mod::Flow::Stage::failed && f.message() == "Missing Permissions");
    f.back();
    CHECK(!f.pick({mod::Act::kick, "Kick from server", false}, cmd, 0) && f.stage() == mod::Flow::Stage::confirm);
    f.back();
    CHECK(f.stage() == mod::Flow::Stage::menu); // Circle on the question: nothing sent
    f.pick({mod::Act::kick, "Kick from server", false}, cmd, 0);
    CHECK(f.confirm(cmd, 100) && cmd.act == mod::Act::kick);
    f.tick(100 + mod::Flow::kTimeoutMs);
    CHECK(f.stage() == mod::Flow::Stage::failed);
    f.back();
    f.back();
    CHECK(!f.open_now());
    std::printf("ok mod flow: mute/deafen send at once, move picks a channel, kick confirms, results, timeout, back steps\n");
    return 0;
}

static int settings_tests()
{
    CHECK(profile::check_display_name("Ousset").empty());
    CHECK(profile::check_display_name(std::string(32, 'a')).empty() && !profile::check_display_name(std::string(33, 'a')).empty());
    {
        std::string e32, e33;
        for (int i = 0; i < 32; ++i)
            e32 += "\xC3\xA9"; // e-acute: two bytes, one character
        e33 = e32 + "\xC3\xA9";
        CHECK(profile::check_display_name(e32).empty() && !profile::check_display_name(e33).empty());
    }
    CHECK(profile::check_display_name("  ok  ").empty() && profile::trimmed("  ok  ") == "ok");
    CHECK(!profile::check_display_name("a\nb").empty());
    CHECK(profile::check_custom_status(std::string(128, 'x')).empty() && !profile::check_custom_status(std::string(129, 'x')).empty());
    CHECK(std::string(profile::kStatuses[0].key) == "online" && std::string(profile::kStatuses[3].key) == "invisible");
    struct Patched
    {
        std::string profile_error = "Too fast";
    };
    CHECK(profile::error_of(Patched{}) == "Too fast");
    std::printf("ok settings: display name 1-32, custom status <= 128, status choices\n");
    return 0;
}

static int bridge_tests()
{
    Request r;
    UiAction accept;
    accept.kind = UiAction::Kind::friend_accept;
    accept.user_id = "21";
    CHECK(to_request(accept, r) && r.kind == Request::Kind::add_friend && r.user_id == "21");
    UiAction ignore;
    ignore.kind = UiAction::Kind::friend_ignore;
    ignore.user_id = "20";
    const bool patched = ui_patch_applied();
    CHECK(to_request(ignore, r) == patched);
    std::printf("ok bridge: accept -> add_friend; patched kinds %s in this build\n", patched ? "present" : "absent (ui-patches not applied)");
    return 0;
}

int main()
{
    if (grid_tests() || tile_tests() || occupant_tests() || inline_tests() || friend_tests() || mod_tests() ||
        settings_tests() || bridge_tests())
        return 1;
    std::printf("ui_batch: %d checks passed\n", checks);
    return 0;
}
