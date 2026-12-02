// SPDX-License-Identifier: AGPL-3.0-or-later
// Times the Hub on a synthetic big server: real hub.cpp, real fonts, real DrawList, no GPU.
// Only the Hub's public update()/draw() are used, so the same file builds against any revision
// (tests/hub_perf.mk: `make -f Makefile -f tests/hub_perf.mk hub-bench HUB_SRC=<checkout>` times an
// older one for the before/after). Every person, server and message is invented.
//
//   hub-bench <fonts dir> <avatar.png> [voice members] [people in voice elsewhere]
//
// What is measured, per scenario, as update + draw milliseconds a frame:
//   select   the frame the rail's focus lands on the big server, and the worst of the next 60
//   scroll   600 frames holding Down through the channel list
//   idle     300 frames with no input
//   copy     Client::take's copy of the snapshot into the render thread's
// Avatars come as on the console (main.cpp art.remote): the first ask for a picture reads its file
// and decodes the PNG at once on the render thread; a later ask is a map lookup.
#include "screens/hub.cpp" // of the tree -I names: this one, or another revision

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "third_party/stb/stb_image.h"

#include "gfx/shaper.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <unordered_map>

// The fixture's text is all in the baked faces: the HarfBuzz shaper is never reached.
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
double now_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string slurp(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string snowflake(int kind, int n) // 19 digits, like the real ones (no small-string storage)
{
    char out[32];
    std::snprintf(out, sizeof out, "1%02d4000000%09d", kind, n);
    return out;
}

discord::User person(int n, bool is_friend)
{
    discord::User u;
    u.id = snowflake(1, n);
    u.name = "Synthetic Member " + std::to_string(n);
    u.username = "synthetic" + std::to_string(n);
    u.avatar_url = "https://cdn.discordapp.com/avatars/" + u.id + "/0123456789abcdef0123456789abcdef.png?size=128";
    u.is_friend = is_friend;
    u.presence = is_friend ? static_cast<discord::Presence>(n % 4) : discord::Presence::offline;
    return u;
}

constexpr int kFriends = 150, kServers = 60, kBigRooms = 25, kBigText = 120, kRooms = 10;

// The account: one big server with `members` people over 25 voice channels, 59 others holding
// `elsewhere` more, 150 friends, 100 DMs. Everyone in voice has a user object, as the core's
// resolver leaves it, so Snapshot::friends holds them all.
discord::Snapshot account(int members, int elsewhere, std::uint64_t permissions)
{
    discord::Snapshot s;
    s.connection = discord::Connection::ready;
    s.now_ms = 1792400000000;
    s.me.id = snowflake(1, 999999);
    s.me.name = "me";
    for (int i = 0; i < kFriends; ++i)
        s.friends.push_back(person(i, true));
    for (int i = 0; i < members + elsewhere; ++i)
        s.friends.push_back(person(1000 + i, false));
    int next = 1000;
    for (int gi = 0; gi < kServers; ++gi)
    {
        const bool big = gi == 0;
        discord::Guild g;
        g.id = snowflake(2, gi);
        g.name = big ? "Socialize (synthetic)" : "Server " + std::to_string(gi);
        g.members = big ? 250000 : 900;
        g.permissions = big ? permissions : 0;
        for (int c = 0; c < (big ? 12 : 4); ++c)
            g.categories.push_back({snowflake(3, gi * 100 + c), "Category " + std::to_string(c), static_cast<double>(c)});
        const int text = big ? kBigText : 20, rooms = big ? kBigRooms : kRooms;
        for (int c = 0; c < text; ++c)
        {
            const std::size_t cat = static_cast<std::size_t>(c) % g.categories.size();
            discord::Channel ch;
            ch.id = snowflake(4, gi * 1000 + c);
            ch.name = "text-channel-" + std::to_string(c);
            ch.topic = "What this channel is about, at some length, as busy servers write them.";
            ch.category = g.categories[cat].name;
            ch.category_id = g.categories[cat].id;
            ch.category_pos = static_cast<double>(cat);
            ch.position = c;
            g.channels.push_back(ch);
        }
        const int people = big ? members : elsewhere / (kServers - 1);
        for (int r = 0; r < rooms; ++r)
        {
            const std::size_t cat = static_cast<std::size_t>(r) % g.categories.size();
            discord::Room room;
            room.id = snowflake(5, gi * 1000 + r);
            room.guild_id = g.id;
            room.guild_name = g.name;
            room.name = "Voice " + std::to_string(r);
            room.category_id = g.categories[cat].id;
            room.category = g.categories[cat].name;
            room.category_pos = static_cast<double>(cat);
            room.position = r;
            std::vector<discord::VoiceSeat> &seats = s.seats[room.id];
            for (int p = r; p < people; p += rooms)
            {
                discord::VoiceSeat seat;
                seat.user_id = snowflake(1, next + p);
                seat.muted = p % 3 == 0;
                seat.video = p % 11 == 0;
                seats.push_back(seat);
                room.member_ids.push_back(seat.user_id);
            }
            room.member_count = static_cast<int>(seats.size());
            g.rooms.push_back(room);
        }
        next += people;
        s.guilds.push_back(std::move(g));
    }
    for (int i = 0; i < 100; ++i)
    {
        discord::Conversation c;
        c.channel_id = snowflake(6, i);
        c.user_id = snowflake(1, i);
        c.title = "Synthetic Member " + std::to_string(i);
        c.time_ms = 1000 - i;
        s.dms.push_back(c);
        s.dm_by_user[c.user_id] = c.channel_id;
    }
    return s;
}

struct Stats
{
    std::vector<double> ms;
    void add(double v)
    {
        ms.push_back(v);
    }
    double at(double q) const
    {
        std::vector<double> sorted = ms;
        std::sort(sorted.begin(), sorted.end());
        return sorted.empty() ? 0.0 : sorted[static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1))];
    }
    void print(const char *name) const
    {
        std::printf("  %-28s median %8.3f ms   p99 %8.3f ms   max %8.3f ms   (%zu frames)\n", name, at(0.5), at(0.99),
                    at(1.0), ms.size());
    }
};
} // namespace

int main(int argc, char **argv)
{
    if (argc < 3)
        return std::puts("usage: hub-bench <fonts dir> <avatar.png> [members] [elsewhere]"), 2;
    const std::string fonts_dir = argv[1], avatar_file = argv[2];
    const int members = argc > 3 ? std::atoi(argv[3]) : 250, elsewhere = argc > 4 ? std::atoi(argv[4]) : 1500;

    hui::gfx::Font regular, bold, display;
    const bool loaded = regular.load(slurp(fonts_dir + "/nunito-sans-regular.huifont")) &&
                        bold.load(slurp(fonts_dir + "/nunito-sans-bold.huifont")) &&
                        display.load(slurp(fonts_dir + "/nunito-sans-extrabold.huifont"));
    if (!loaded)
        return std::puts("fonts failed to load"), 1;
    hui::ui::Fonts fonts;
    fonts.regular = {&regular, 1};
    fonts.semibold = {&bold, 2};
    fonts.display = {&display, 3};
    fonts.mono = fonts.pixel = fonts.hand = fonts.regular;

    for (const std::uint64_t permissions : {std::uint64_t{0}, std::uint64_t{1} << 24})
    {
        const discord::Snapshot source = account(members, elsewhere, permissions);
        discord::Snapshot s = source;
        // main.cpp art.remote: a first ask reads and decodes the cached PNG, there and then.
        std::unordered_map<std::string, int> textures;
        int decoded_now = 0, decoded_worst = 0, decoded_total = 0;
        hui::app::ArtSet art;
        art.remote = [&](const std::string &url) -> hui::app::ArtSet::Remote {
            const auto [it, fresh] = textures.emplace(url, 7);
            if (fresh)
            {
                const std::string bytes = slurp(avatar_file);
                int w = 0, h = 0, n = 0;
                stbi_uc *px = stbi_load_from_memory(reinterpret_cast<const stbi_uc *>(bytes.data()),
                                                    static_cast<int>(bytes.size()), &w, &h, &n, 4);
                it->second = px ? 7 : 8;
                stbi_image_free(px);
                ++decoded_now;
                ++decoded_total;
            }
            return {static_cast<std::uint32_t>(it->second), 128, 128};
        };
        screens::Ink ink{fonts, art};
        screens::Hub hub(ink);
        hui::ui::Feedback feedback;
        hui::gfx::DrawList list;
        int frames = 0;
        auto frame = [&](hui::Direction nav) {
            if (++frames % 15 == 0) // in a call the client publishes a snapshot every 250 ms
                ++s.now_ms;
            hui::InputFrame in;
            in.nav = nav;
            decoded_now = 0;
            const double t0 = now_ms();
            hub.update(s, in, 1.0f / 60.0f, feedback);
            list.clear();
            hub.draw(s, list);
            const double ms = now_ms() - t0;
            decoded_worst = std::max(decoded_worst, decoded_now);
            feedback.clear();
            return ms;
        };
        using D = hui::Direction;
        std::printf("members=%d elsewhere=%d users=%zu moderator=%s\n", members, elsewhere, s.friends.size(),
                    permissions ? "yes" : "no");
        Stats home, select, after, scroll, idle, copy;
        for (int i = 0; i < 120; ++i) // Home settles first (its own pictures load)
        {
            const double ms = frame(D::none);
            if (i >= 60)
                home.add(ms);
        }
        home.print("home, idle");
        decoded_worst = 0;
        const int before_select = decoded_total;
        frame(D::left);
        select.add(frame(D::down)); // Home -> the big server: shown at once
        const int in_select = decoded_total - before_select;
        for (int i = 0; i < 60; ++i)
            after.add(frame(D::none));
        std::printf("  %-28s        %8.3f ms   (%d avatars read and decoded by then)\n", "select, first frame",
                    select.ms[0], in_select);
        after.print("select, the next second");
        std::printf("  %-28s %d\n", "avatars decoded in 1 frame", decoded_worst);
        frame(D::right);
        for (int i = 0; i < 600; ++i)
            scroll.add(frame(i % 4 == 0 ? D::down : D::none));
        scroll.print("scroll the channel list");
        for (int i = 0; i < 300; ++i)
            idle.add(frame(D::none));
        idle.print("server shown, no input");
        for (int i = 0; i < 100; ++i)
        {
            const double t0 = now_ms();
            s = source;
            copy.add(now_ms() - t0);
        }
        copy.print("snapshot copy (take)");
    }
    return 0;
}
