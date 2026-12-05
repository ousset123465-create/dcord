// ps5-discord - The app's side of the core (see client.hpp).
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "discord/client.hpp"
#include "discord/custom_build.hpp"
#include "discord/emoji.hpp"
#include "discord/stickers.hpp"
#include "discord/order.hpp"
#include "third_party/stb/stb_image.h"
#include "../../../src/video_frame.h"
#include "discord/vdec_hw.hpp"
#include "discord/hwdec_live.hpp"
#include "gfx/yuv_video.hpp"
#include "../../../src/audio_route.h"

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "platform/ps5/sce_module.hpp"
#include "platform/ps5/system.hpp"

// A failed internal check is logged instead of aborting the app. The one seen
// (json.hpp:8661, decimals read short) came from the libc's empty decimal
// point, fixed by localeconv() in runtime_shims.c; this stays as a safety net.
static void json_assert_failed(const char *what, int line)
{
    hui::sys::log("[CLIENT] json assert at json.hpp:%d: %s", line, what);
}
#define JSON_ASSERT(x) ((x) ? (void)0 : json_assert_failed(#x, __LINE__))
#include "nlohmann/json.hpp"
#include "discord/embeds.hpp"
#include "discord/read_state.hpp"

namespace discord
{

namespace
{

using json = nlohmann::json;

constexpr std::int64_t kDiscordEpochMs = 1420070400000;
constexpr int kAvatarArt = 12;
constexpr int kSceneArt = 8;

std::int64_t now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::uint64_t snowflake(const std::string &id)
{
    std::uint64_t v = 0;
    for (char c : id)
    {
        if (c < '0' || c > '9')
            return 0;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return v;
}

std::int64_t snowflake_ms(const std::string &id)
{
    const std::uint64_t v = snowflake(id);
    return v ? static_cast<std::int64_t>(v >> 22) + kDiscordEpochMs : 0;
}

// ---- the on-disk avatar cache (Client::set_cache_dir) ----
// The file a CDN picture is kept in, by what makes it unique: a user's avatar by user id and
// avatar hash (a new avatar is a new hash, so a stale one is never shown), Discord's default
// picture by its number, a server icon by server id and icon hash. "" for anything else
// (attachments, emoji, stickers stay in memory only).
std::string image_cache_key(const std::string &url)
{
    static const struct
    {
        const char *prefix, *tag;
    } kinds[] = {{"https://cdn.discordapp.com/avatars/", "a_"},
                 {"https://cdn.discordapp.com/embed/avatars/", "e_"},
                 {"https://cdn.discordapp.com/icons/", "i_"}};
    for (const auto &k : kinds)
    {
        const std::size_t n = std::strlen(k.prefix);
        if (url.compare(0, n, k.prefix) != 0)
            continue;
        const std::size_t end = url.find(".png", n);
        if (end == std::string::npos || end - n > 96)
            return {};
        std::string key = k.tag;
        for (std::size_t i = n; i < end; ++i)
        {
            const char c = url[i];
            if (c == '/')
                key += '_';
            else if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
                key += c;
            else
                return {}; // nothing that could leave the folder
        }
        return key;
    }
    return {};
}

bool read_whole(const std::string &path, std::string &out, std::size_t max_bytes)
{
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    out.clear();
    char buf[16384];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && out.size() <= max_bytes)
        out.append(buf, n);
    std::fclose(f);
    return !out.empty() && out.size() <= max_bytes;
}

// Through path.tmp and a rename, so a crash mid-write never leaves half a file under path.
bool write_whole(const std::string &path, const std::string &data)
{
    static std::atomic<unsigned> serial{0}; // the image threads may write the same picture at once
    const std::string tmp = path + ".tmp" + std::to_string(serial++);
    std::FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f)
        return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    if (std::fclose(f) != 0 || !ok || (std::rename(tmp.c_str(), path.c_str()) != 0 &&
                                       (std::remove(path.c_str()), std::rename(tmp.c_str(), path.c_str()) != 0)))
    {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

// The people cache's file: one "id <tab> avatar_url <tab> name" per line.
constexpr const char *kPeopleFile = "/people.txt";
constexpr std::size_t kPeopleMax = 4000; // a busy account's friends, DMs and voice neighbours

// A stable placeholder scene per id.
int art_for(const std::string &id, int count)
{
    std::uint32_t h = 2166136261u;
    for (char c : id)
        h = (h ^ static_cast<std::uint8_t>(c)) * 16777619u;
    return static_cast<int>(h % static_cast<std::uint32_t>(count));
}

std::string text(const json &j, const char *key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// Snowflakes as decimal strings: the longer one, or the larger at equal length, is newer.
bool newer_id(const std::string &a, const std::string &b)
{
    return a.size() != b.size() ? a.size() > b.size() : a > b;
}

// value() throws on null or a wrong type, and the core writes null for absent keys.
double num(const json &j, const char *key, double fallback)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}

// Clamps a double into [lo, hi] (defaulting to T's full range) before casting to T,
// so out-of-range JSON numbers, infinities and NaN never trigger float-cast-overflow UB.
template <typename T>
T clamp_num(double v, T fallback, T lo = std::numeric_limits<T>::min(),
            T hi = std::numeric_limits<T>::max())
{
    static_assert(std::is_integral_v<T>);
    if (std::isnan(v))
        return std::clamp(fallback, lo, hi);
    // Guard the cast against T's full range (min is exact; max rounds up to 2^N for 64-bit T),
    // then clamp to the caller's bounds as integers, so inexact custom bounds can't saturate early.
    if (v <= static_cast<double>(std::numeric_limits<T>::min()))
        return lo;
    if (v >= static_cast<double>(std::numeric_limits<T>::max()))
        return hi;
    return std::clamp(static_cast<T>(v), lo, hi);
}

bool flag(const json &j, const char *key, bool fallback)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

// An exception leaving a thread calls std::terminate: log it and carry on instead.
template <class F> void guarded(const char *where, F &&f)
{
    try
    {
        f();
    }
    catch (const std::exception &e)
    {
        hui::sys::log("[CLIENT] %s: %s", where, e.what());
    }
}

// ---- loopback HTTP -----------------------------------------------------------

struct Reply
{
    int status = -1;
    std::string body;
    bool refused = false;
};

// Logs a failed exchange once per distinct cause, so a dead core does not flood klog.
Reply failed(Reply reply, const char *stage, int fd = -1)
{
    static std::string last; // only the client thread calls this
    const std::string cause = std::string(stage) + " " + std::strerror(errno);
    if (cause != last)
        hui::sys::log("[CLIENT] core %s", cause.c_str());
    last = cause;
    if (fd >= 0)
        close(fd);
    return reply;
}

std::atomic<bool> g_fallback{false}; // the previous version's core was sent

// The core ships inside the app: when nothing answers on its port, hand the
// bundled payload to elfldr on this console. A core that finds the port taken
// exits, so a retry while one is starting does no harm. The fourth send in a row with
// no answer between is the previous version's core (if the update left one): the new
// one does not run. A sign-out or a core replacement that starts one is no such row.
static int sends = 0; // since a core last answered
void start_core()
{
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (last != decltype(last){} && now - last < std::chrono::seconds(20))
        return;
    last = now;
    FILE *f = nullptr;
    // A custom build sends only its own bundled core: a *.prev.elf is whatever an updater
    // kept from before, an upstream core that would drop this build's features
    // (docs/CUSTOM-BUILD.md).
    if (++sends >= 4 && !custom_build().custom) {
        f = std::fopen("/app0/assets/dcord.prev.elf", "rb");
        // ponytail: a pre-Dcord fallback core runs without overlay or Go Live (it asks for the old
        // asset names); it only has to get the user back in to update or roll back.
        if (!f) // Updaters through v0.6.0-alpha.2 keep the old core under this name.
            f = std::fopen("/app0/assets/ps5-discord.prev.elf", "rb");
    }
    g_fallback = f != nullptr;
    if (!f)
        f = std::fopen("/app0/assets/dcord.elf", "rb");
    if (!f) // An older package or a partially swapped assets directory.
        f = std::fopen("/app0/assets/ps5-discord.elf", "rb");
    if (!f)
        return; // a host build, or an app packaged without the core
    std::string elf;
    char buf[65536];
    for (std::size_t r; (r = std::fread(buf, 1, sizeof buf, f)) > 0;)
        elf.append(buf, r);
    std::fclose(f);
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    sockaddr_in to{};
#ifndef __linux__
    to.sin_len = sizeof to;
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons(9021); // elfldr
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::size_t sent = 0;
    if (connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0)
        for (ssize_t w; sent < elf.size() && (w = send(fd, elf.data() + sent, elf.size() - sent, 0)) > 0;)
            sent += static_cast<std::size_t>(w);
    close(fd);
    hui::sys::log("[CLIENT] core not answering: sent the %s core to elfldr (%zu of %zu bytes)",
                  g_fallback ? "previous (fallback)" : "bundled", sent, elf.size());
}

// The version the app and its bundled core were built as (tools/build.sh); "" on the host.
const std::string &bundled_version()
{
    static const std::string version = [] {
        std::string v;
        if (FILE *f = std::fopen("/app0/version.txt", "rb"))
        {
            char buf[64];
            v.assign(buf, std::fread(buf, 1, sizeof buf, f));
            std::fclose(f);
        }
        while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' '))
            v.pop_back();
        return v;
    }();
    return version;
}

std::atomic<bool> g_front{true}; // Client::set_front; every request tells the core

// Replies are capped (16 MiB: pictures from strangers pass through the core); the chat tree,
// which grows with the account, gets more room (kChatMax).
constexpr std::size_t kReplyMax = 16u << 20, kChatMax = 256u << 20;

Reply http(int port, const char *method, const std::string &path, const std::string &body = {},
           std::size_t max = kReplyMax, int timeout_ms = 8000)
{
    Reply reply;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return failed(reply, "socket");
    timeval timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    sockaddr_in to{};
#ifndef __linux__ // the console's BSD sockets have sin_len; the host build has not
    to.sin_len = sizeof to; // as spot5 does for its loopback helper
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<std::uint16_t>(port));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) != 0)
    {
        reply.refused = errno == ECONNREFUSED;
        return failed(reply, "connect", fd);
    }
    std::string request = std::string(method) + " " + path +
                          " HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                          "X-Discord-Native: 1\r\nX-Core-Key: " + hui::ps5::core_key() +
                          "\r\nX-App-Front: " + (g_front ? "1" : "0") +
                          "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    for (std::size_t sent = 0; sent < request.size();)
    {
        const ssize_t w = send(fd, request.data() + sent, request.size() - sent, 0);
        if (w <= 0)
            return failed(reply, "send", fd);
        sent += static_cast<std::size_t>(w);
    }
    std::string raw;
    char buf[16384];
    for (ssize_t r; (r = recv(fd, buf, sizeof buf, 0)) > 0;)
    {
        raw.append(buf, static_cast<std::size_t>(r));
        if (raw.size() > max)
            return failed(reply, max == kReplyMax ? "recv (over 16 MiB)" : "recv (over 256 MiB)", fd);
    }
    close(fd);
    const std::size_t split = raw.find("\r\n\r\n");
    if (split == std::string::npos || std::sscanf(raw.c_str(), "HTTP/%*s %d", &reply.status) != 1)
        return failed(reply, raw.empty() ? "recv (empty)" : "recv (no HTTP head)");
    reply.body = raw.substr(split + 4);
    return reply;
}

CoreConnection::Reply core_reply(const Reply &reply, const json &state)
{
    using CoreReply = CoreConnection::Reply;
    if (state.is_object() && flag(state, "quitting", false))
        return CoreReply::quitting;
    if (reply.refused)
        return CoreReply::refused;
    if (reply.status < 0)
        return CoreReply::failed;
    if (reply.status == 200 && state.is_object() && !text(state, "state").empty())
        return CoreReply::state;
    return CoreReply::responding;
}

// ---- JSON to the model ---------------------------------------------------------

Presence presence_of(const std::string &status)
{
    if (status == "online")
        return Presence::online;
    if (status == "idle")
        return Presence::idle;
    if (status == "dnd")
        return Presence::dnd;
    return Presence::offline;
}

User user_from(const json &u)
{
    User user;
    user.id = text(u, "id");
    user.username = text(u, "username");
    user.name = text(u, "global_name");
    if (user.name.empty())
        user.name = user.username;
    const std::string avatar = text(u, "avatar");
    if (!avatar.empty())
        user.avatar_url = "https://cdn.discordapp.com/avatars/" + user.id + "/" + avatar + ".png?size=128";
    else if (!user.id.empty())
    {
        // No picture of their own: Discord's default for the account, as the official client shows.
        const unsigned long long id = std::strtoull(user.id.c_str(), nullptr, 10);
        user.avatar_url = "https://cdn.discordapp.com/embed/avatars/" + std::to_string((id >> 22) % 6) + ".png";
    }
    user.art = art_for(user.id, kAvatarArt);
    return user;
}

// Role and channel names by id for readable(), refreshed with each /api/chat.
// ponytail: one global map behind a mutex; readable() runs on two threads.
std::mutex g_names_mutex;
std::unordered_map<std::string, std::string> g_names;

std::string name_of(const std::string &id, const std::string &fallback)
{
    std::lock_guard<std::mutex> lock(g_names_mutex);
    const auto it = g_names.find(id);
    return it == g_names.end() ? fallback : it->second;
}

// Discord markup as people read it: <:name:id> and <a:name:id> become :name:,
// <@id> becomes @name (from the message's mentions), <@&id> @role, <#id> #channel.
// emojis: when given, server emoji become kEmojiMark (drawn as pictures) and
// are listed there in order; else they read as :name:.
std::string readable(const std::string &content, const json &m, std::vector<Emoji> *emojis = nullptr)
{
    std::string out;
    out.reserve(content.size());
    for (std::size_t i = 0; i < content.size();)
    {
        // A Unicode emoji: a mark too, drawn in colour from the baked set or Twemoji.
        if (const std::size_t n = emojis ? emoji_length(content, i) : 0)
        {
            emojis->push_back({std::string(), content.substr(i, n)});
            out += kEmojiMark;
            i += n;
            continue;
        }
        const std::size_t close = content[i] == '<' ? content.find('>', i) : std::string::npos;
        if (close == std::string::npos || close - i > 96)
        {
            out += content[i++];
            continue;
        }
        const std::string tag = content.substr(i + 1, close - i - 1);
        std::string shown;
        if (tag.rfind(":", 0) == 0 || tag.rfind("a:", 0) == 0)
        {
            const std::size_t start = tag.find(':') + 1;
            const std::size_t end = tag.find(':', start);
            if (end != std::string::npos)
            {
                shown = ":" + tag.substr(start, end - start) + ":";
                if (emojis && end + 1 < tag.size())
                {
                    emojis->push_back({tag.substr(end + 1), tag.substr(start, end - start)});
                    shown = kEmojiMark;
                }
            }
        }
        else if (tag.rfind("@&", 0) == 0)
            shown = "@" + name_of(tag.substr(2), "role");
        else if (tag.rfind("@", 0) == 0)
        {
            const std::string id = tag.substr(tag.rfind("@!", 0) == 0 ? 2 : 1);
            shown = "@user";
            if (m.contains("mentions") && m["mentions"].is_array())
                for (const json &u : m["mentions"])
                    if (text(u, "id") == id)
                        shown = "@" + user_from(u).name;
        }
        else if (tag.rfind("#", 0) == 0)
            shown = "#" + name_of(tag.substr(1), "channel");
        if (shown.empty())
        {
            out += content[i++];
            continue;
        }
        out += shown;
        i = close + 1;
    }
    // [text](https://...) reads as its text; "# ", "## ", "### " and "-# " open headings and small print.
    for (std::size_t open = out.find('['); open != std::string::npos; open = out.find('[', open + 1))
    {
        const std::size_t mid = out.find("](", open);
        const std::size_t end = mid == std::string::npos ? mid : out.find(')', mid);
        if (end == std::string::npos || out.find('\n', open) < mid || out.compare(mid + 2, 4, "http") != 0)
            continue;
        out.erase(mid, end + 1 - mid);
        out.erase(open, 1);
    }
    for (std::size_t line = 0; line < out.size();)
    {
        for (const char *marker : {"### ", "## ", "# ", "-# "})
            if (out.compare(line, std::strlen(marker), marker) == 0)
            {
                out.erase(line, std::strlen(marker));
                break;
            }
        const std::size_t next = out.find('\n', line);
        line = next == std::string::npos ? out.size() : next + 1;
    }
    // \* \` \# ...: escaped, shown as typed. Mark them so the passes below keep them.
    for (std::size_t i = 0; i + 1 < out.size(); ++i)
        if (out[i] == '\\' && std::ispunct(static_cast<unsigned char>(out[i + 1])))
        {
            out[i++] = '\x01';
            out[i] = static_cast<char>(out[i] | 0x80); // hidden from the marker passes until restored
        }
    // Markdown markers read as noise without styling: drop the paired ones.
    // ponytail: no bold/italic/code styling yet; draw runs with the semibold and mono faces later.
    for (const char *marker : {"**", "__", "~~", "||", "```", "`"})
    {
        const std::string mk = marker;
        std::size_t first = out.find(mk);
        while (first != std::string::npos)
        {
            const std::size_t second = out.find(mk, first + mk.size());
            if (second == std::string::npos)
                break;
            out.erase(second, mk.size());
            out.erase(first, mk.size());
            first = out.find(mk, second - mk.size());
        }
    }
    // *italic* and _italic_: only hugging a word, so 2*3*4 and snake_case stay.
    for (const char mk : {'*', '_'})
        for (std::size_t first = out.find(mk); first != std::string::npos; first = out.find(mk, first + 1))
        {
            const std::size_t second = out.find(mk, first + 1);
            if (second == std::string::npos)
                break;
            const bool hugs = second > first + 1 && out[first + 1] != ' ' && out[second - 1] != ' ' &&
                              (first == 0 || !std::isalnum(static_cast<unsigned char>(out[first - 1]))) &&
                              (second + 1 >= out.size() || !std::isalnum(static_cast<unsigned char>(out[second + 1])));
            if (!hugs)
                continue;
            out.erase(second, 1);
            out.erase(first, 1);
        }
    for (std::size_t i = 0; i + 1 < out.size(); ++i)
        if (out[i] == '\x01')
            out[i + 1] = static_cast<char>(out[i + 1] & 0x7f);
    out.erase(std::remove(out.begin(), out.end(), '\x01'), out.end());
    return out;
}

// Standard base64 (Discord's voice message waveform), at most max bytes; "" or junk gives what decoded.
std::vector<std::uint8_t> base64_bytes(const std::string &in, std::size_t max)
{
    std::vector<std::uint8_t> out;
    unsigned value = 0;
    int bits = 0;
    for (const char c : in)
    {
        int v = c >= 'A' && c <= 'Z' ? c - 'A'
                : c >= 'a' && c <= 'z' ? c - 'a' + 26
                : c >= '0' && c <= '9' ? c - '0' + 52
                : c == '+' || c == '-' ? 62
                : c == '/' || c == '_' ? 63
                                       : -1;
        if (v < 0)
        {
            if (c == '=')
                break;
            continue;
        }
        value = (value << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((value >> bits) & 0xff));
            if (out.size() >= max)
                break;
        }
    }
    return out;
}

Message message_from(const json &m, const std::string &me_id)
{
    Message out;
    out.id = text(m, "id");
    out.channel_id = text(m, "channel_id");
    out.content = readable(text(m, "content"), m, &out.emojis);
    out.time_ms = snowflake_ms(out.id);
    // Messages without text of their own: say what they are.
    const int type = clamp_num(num(m, "type", 0.0), 0);
    if (type == 7)
        out.content = "joined the server. \xF0\x9F\x91\x8B";
    else if (type == 6)
        out.content = "pinned a message.";
    else if (type >= 8 && type <= 11)
        out.content = "boosted the server.";
    else if (type == 3)
        out.content = "started a call. \xF0\x9F\x93\x9E";
    else if (type == 1 || type == 2)
        out.content = type == 1 ? "added someone to the group." : "left the group.";
    else if (type == 4 || type == 5)
        out.content = "changed the name or icon.";
    else if (type == 18)
        out.content = "started a thread.";
    if (m.contains("sticker_items") && m["sticker_items"].is_array())
        for (const json &st : m["sticker_items"])
            if (st.is_object() && !text(st, "id").empty())
                out.stickers.push_back({text(st, "id"), text(st, "name"),
                                        clamp_num(num(st, "format_type", 1.0), 1)});
    // Embeds with a picture become inline cards (discord/embeds.hpp), added after the posted
    // attachments below; a text-only embed on a message without text still says what it is.
    embeds::Result cards = embeds::cards_for(m);
    if (cards.hide_content && (type == 0 || type == 19))
        out.content.clear(), out.emojis.clear();
    if (const std::string why = embeds::skipped_text(cards); !why.empty())
        hui::sys::log("[CLIENT] message %s: embeds not drawn: %s", out.id.c_str(), why.c_str());
    if (out.content.empty() && cards.cards.empty() && m.contains("embeds") && m["embeds"].is_array() &&
        !m["embeds"].empty() && !cards.hide_content)
    {
        const std::string title = text(m["embeds"][0], "title");
        out.content = title.empty() ? std::string("[Embed]") : "[Embed: " + title + "]";
    }
    // A forwarded message carries its text in a snapshot of the original.
    if (out.content.empty() && m.contains("message_snapshots") && m["message_snapshots"].is_array() &&
        !m["message_snapshots"].empty() && m["message_snapshots"][0].contains("message"))
    {
        const json &original = m["message_snapshots"][0]["message"];
        const std::string text_of = readable(text(original, "content"), original);
        out.content = "\xE2\x86\xAA Forwarded" + (text_of.empty() ? std::string() : ": " + text_of);
    }
    if (out.content.empty() && out.attachments.empty() && out.stickers.empty() && cards.cards.empty() &&
        !(m.contains("attachments") && !m["attachments"].empty()))
        out.content = type != 0 ? "[Discord notice]" : "[A message this app cannot show yet]";
    if (m.contains("author") && m["author"].is_object())
    {
        out.author_id = text(m["author"], "id");
        const User author = user_from(m["author"]);
        out.author_name = author.name;
        out.author_avatar_url = author.avatar_url;
    }
    out.edited = m.contains("edited_timestamp") && m["edited_timestamp"].is_string();
    if (m.contains("mentions") && m["mentions"].is_array())
        for (const json &u : m["mentions"])
            out.mentions_me |= text(u, "id") == me_id && out.author_id != me_id;
    if (m.contains("referenced_message") && m["referenced_message"].is_object())
    {
        const json &r = m["referenced_message"];
        out.reply_text = readable(text(r, "content"), r);
        if (r.contains("author") && r["author"].is_object())
            out.reply_author = user_from(r["author"]).name;
    }
    if (m.contains("attachments") && m["attachments"].is_array())
        for (const json &a : m["attachments"])
        {
            Attachment att;
            att.name = text(a, "filename");
            att.url = text(a, "proxy_url");
            if (att.url.empty())
                att.url = text(a, "url");
            att.image = text(a, "content_type").rfind("image/", 0) == 0;
            if (att.image) // a PNG preview (sharp text in screenshots), a JPEG full-size copy (a tenth the bytes)
                inline_image::set_proxy_urls(att, att.url, num(a, "width", 0.0), num(a, "height", 0.0));
            const double size = num(a, "size", 0.0);
            char sz[32];
            std::snprintf(sz, sizeof sz, size >= 1048576 ? "%.1f MB" : "%.0f KB",
                          size >= 1048576 ? size / 1048576 : size / 1024);
            att.size_text = sz;
            att.art = art_for(att.name, kSceneArt);
            // A voice message: flag 8192 on the message, or an Ogg audio file with a length.
            const double duration = num(a, "duration_secs", 0.0);
            const bool voice_flag = (clamp_num<long long>(num(m, "flags", 0.0), 0) & 8192) != 0;
            if (voice_flag || (text(a, "content_type").rfind("audio/ogg", 0) == 0 && duration > 0.0))
            {
                att.voice = true;
                att.duration_s = std::isfinite(duration) ? std::clamp(duration, 0.0, 3600.0) : 0.0;
                att.waveform = base64_bytes(text(a, "waveform"), 256);
                att.url = text(a, "url"); // the Ogg itself (cdn.discordapp.com), not a proxy preview
            }
            out.attachments.push_back(att);
        }
    for (Attachment &card : cards.cards)
    {
        card.art = art_for(card.name, kSceneArt); // its stand-in while the picture loads
        out.attachments.push_back(std::move(card));
    }
    if (m.contains("reactions") && m["reactions"].is_array())
        for (const json &r : m["reactions"])
        {
            Reaction reaction;
            if (r.contains("emoji") && r["emoji"].is_object())
            {
                reaction.emoji_id = text(r["emoji"], "id");
                reaction.emoji = reaction.emoji_id.empty() ? text(r["emoji"], "name") : ":" + text(r["emoji"], "name") + ":";
            }
            reaction.count = clamp_num(num(r, "count", 0.0), 0);
            reaction.me = flag(r, "me", false);
            if (reaction.count > 0 && !reaction.emoji.empty())
                out.reactions.push_back(reaction);
        }
    return out;
}

// A MESSAGE_UPDATE on a message in the list: an edit, or Discord adding the link previews it
// fetched a moment after the message was sent (no edited_timestamp then: not "(edited)").
// Text only when the event has text (a null would blank the message); the embed cards are
// replaced when the event carries embeds.
void apply_message_update(Message &m, const json &ev)
{
    if (ev.contains("content") && ev["content"].is_string())
    {
        m.emojis.clear();
        m.content = readable(text(ev, "content"), ev, &m.emojis);
    }
    if (ev.contains("edited_timestamp") && ev["edited_timestamp"].is_string())
        m.edited = true;
    if (!ev.contains("embeds") || !ev["embeds"].is_array())
        return;
    embeds::drop_cards(m.attachments);
    embeds::Result cards = embeds::cards_for(ev);
    const int type = clamp_num(num(ev, "type", 0.0), 0);
    if (cards.hide_content && (type == 0 || type == 19))
        m.content.clear(), m.emojis.clear();
    if (const std::string why = embeds::skipped_text(cards); !why.empty())
        hui::sys::log("[CLIENT] message %s: embeds not drawn: %s", m.id.c_str(), why.c_str());
    for (Attachment &card : cards.cards)
    {
        card.art = art_for(card.name, kSceneArt);
        m.attachments.push_back(std::move(card));
    }
    if (m.content.empty() && m.attachments.empty() && m.stickers.empty() && !ev["embeds"].empty() &&
        !cards.hide_content)
    {
        const std::string title = text(ev["embeds"][0], "title");
        m.content = title.empty() ? std::string("[Embed]") : "[Embed: " + title + "]";
    }
}

VoiceState voice_state_of(const std::string &state)
{
    if (state == "joining")
        return VoiceState::joining;
    if (state == "connecting")
        return VoiceState::connecting;
    if (state == "securing")
        return VoiceState::securing;
    if (state == "connected")
        return VoiceState::connected;
    if (state == "error")
        return VoiceState::error;
    return VoiceState::idle;
}

// The room's name, server and member count for the voice screens: a guild room
// by its channel id, a DM call by the other person's name.
void resolve_voice(Snapshot &s)
{
    Voice &v = s.voice;
    // Speaking rings: on the seats in our room, and on the account and friends (Home rows).
    if (const auto room = s.seats.find(v.channel_id); room != s.seats.end())
        for (VoiceSeat &seat : room->second)
            seat.speaking = v.speaking.count(seat.user_id) > 0;
    s.me.speaking = v.speaking.count(s.me.id) > 0;
    for (User &u : s.friends)
        u.speaking = v.speaking.count(u.id) > 0;
    v.room_name.clear();
    v.guild_name.clear();
    v.member_count = 0;
    if (!v.active())
        return;
    const auto seats = s.seats.find(v.channel_id);
    v.member_count = seats == s.seats.end() ? 0 : static_cast<int>(seats->second.size());
    for (const Guild &g : s.guilds)
        for (const Room &r : g.rooms)
            if (r.id == v.channel_id)
            {
                v.room_name = r.name;
                v.guild_name = g.name;
            }
    if (v.room_name.empty())
        for (const auto &[user_id, channel] : s.dm_by_user)
            if (channel == v.channel_id)
                if (const User *u = find_user(s, user_id))
                    v.room_name = u->name;
}

// Rebuilds the account part of s from /api/chat, keeping loaded messages and mentions.
void apply_tree(Snapshot &s, const json &t)
{
    std::map<std::string, User> users;
    if (t.contains("users") && t["users"].is_object())
        for (const auto &[id, u] : t["users"].items())
            users[id] = user_from(u);
    const json &me = t.contains("me") ? t["me"] : json::object();
    s.me = user_from(me);
    s.me.presence = s.self_status == "idle"        ? Presence::idle
                    : s.self_status == "dnd"       ? Presence::dnd
                    : s.self_status == "invisible" ? Presence::offline
                                                   : Presence::online;
    s.me.custom_status = s.self_custom;
    s.nitro = me.contains("premium_type") && me["premium_type"].is_number() && me["premium_type"].get<double>() > 0;
    const json &presence = t.contains("presence") ? t["presence"] : json::object();
    const json &voice = t.contains("voice") ? t["voice"] : json::object();
    const json &reads = t.contains("reads") ? t["reads"] : json::object();

    // Rooms by channel id, to name a friend's room and to list live rooms.
    struct RoomRef
    {
        std::string guild_id, guild_name, name;
    };
    std::map<std::string, RoomRef> rooms;
    s.guilds.clear();
    s.live_rooms.clear();
    std::vector<Conversation> unread;
    s.unread_total = 0;
    auto read_of = [&reads](const std::string &channel, const std::string &last_message) {
        std::pair<bool, int> out{false, 0};
        const auto r = reads.find(channel);
        if (r == reads.end())
            return out;
        out.second = mention_count(*r);
        const std::string last_read = text(*r, "last_read");
        out.first = !last_message.empty() && snowflake(last_message) > snowflake(last_read);
        return out;
    };

    std::map<std::string, std::pair<double, std::string>> category_of; // the guild's categories, for its rooms
    if (t.contains("guilds") && t["guilds"].is_array())
        for (const json &g : t["guilds"])
        {
            category_of.clear();
            Guild guild;
            guild.id = text(g, "id");
            guild.name = text(g, "name");
            const std::string icon = text(g, "icon");
            if (!icon.empty())
                guild.icon_url = "https://cdn.discordapp.com/icons/" + guild.id + "/" + icon + ".png?size=128";
            if (const std::string banner = text(g, "banner"); !banner.empty())
                guild.banner_url = "https://cdn.discordapp.com/banners/" + guild.id + "/" + banner + ".png?size=600";
            else if (const std::string splash = text(g, "splash"); !splash.empty())
                guild.banner_url = "https://cdn.discordapp.com/splashes/" + guild.id + "/" + splash + ".png?size=640";
            guild.art = art_for(guild.id, kSceneArt);
            guild.members = clamp_num(num(g, "member_count", 0.0), 0);
            // The account's guild-wide permission bits (core chat.c guild_permissions), a decimal string.
            guild.permissions = std::strtoull(text(g, "_base").c_str(), nullptr, 10);
            if (g.contains("emojis") && g["emojis"].is_array())
                for (const json &e : g["emojis"])
                    if (e.is_object() && !text(e, "id").empty())
                        guild.emojis.push_back({text(e, "id"), text(e, "name"),
                                                e.contains("animated") && e["animated"].is_boolean() && e["animated"].get<bool>(),
                                                !(e.contains("available") && e["available"].is_boolean()) ||
                                                    e["available"].get<bool>()}); // null: the core had none
            if (g.contains("stickers") && g["stickers"].is_array())
                for (const json &st : g["stickers"])
                    if (st.is_object() && !text(st, "id").empty())
                        guild.stickers.push_back(
                            {text(st, "id"), text(st, "name"),
                             clamp_num(num(st, "format_type", 1.0), 1),
                             !(st.contains("available") && st["available"].is_boolean()) ||
                                 st["available"].get<bool>()});
            {
                std::lock_guard<std::mutex> lock(g_names_mutex);
                if (g.contains("roles") && g["roles"].is_object())
                    for (const auto &[id, name] : g["roles"].items())
                        if (name.is_string())
                            g_names[id] = name.get<std::string>();
                if (g.contains("channels") && g["channels"].is_array())
                    for (const json &c : g["channels"])
                        g_names[text(c, "id")] = text(c, "name");
            }
            if (g.contains("channels"))
            {
                // Discord's order: channels without a category first, then each
                // category by its position, channels by theirs within it.
                std::map<std::string, std::pair<double, std::string>> categories;
                for (const json &c : g["channels"])
                    if (clamp_num(num(c, "type", 0.0), 0) == 4)
                    {
                        categories[text(c, "id")] = {num(c, "position", 0.0), text(c, "name")};
                        guild.categories.push_back({text(c, "id"), text(c, "name"), num(c, "position", 0.0)});
                    }
                category_of = categories;
                std::vector<std::pair<std::pair<double, double>, Channel>> ordered;
                for (const json &c : g["channels"])
                {
                    const int type = clamp_num(num(c, "type", 0.0), 0);
                    if (type == 4) // categories only group channels
                        continue;
                    Channel ch;
                    ch.id = text(c, "id");
                    ch.name = text(c, "name");
                    ch.topic = text(c, "topic");
                    ch.can_send = flag(c, "can_send", true);
                    ch.kind = type == 5 ? ChannelKind::announcement : ChannelKind::text;
                    const std::string last = text(c, "last_message_id");
                    ch.last_ms = snowflake_ms(last);
                    const auto parent = categories.find(text(c, "parent_id"));
                    const double category_pos = parent == categories.end() ? -1.0 : parent->second.first;
                    if (parent != categories.end())
                    {
                        ch.category = parent->second.second;
                        ch.category_id = parent->first;
                        ch.category_pos = category_pos;
                    }
                    ch.position = num(c, "position", 0.0);
                    const auto [has_unread, mentions] = read_of(ch.id, last);
                    ch.has_unread = has_unread;
                    ch.unread = mentions;
                    ch.mentioned = mentions > 0;
                    guild.unread += mentions;
                    if (has_unread || mentions > 0)
                    {
                        ++s.unread_total;
                        Conversation conv;
                        conv.channel_id = ch.id;
                        conv.guild_id = guild.id;
                        conv.title = mentions > 0 ? "@you in #" + ch.name : "#" + ch.name;
                        conv.preview = guild.name;
                        conv.time_ms = snowflake_ms(last);
                        conv.unread = mentions;
                        conv.mention = mentions > 0;
                        unread.push_back(conv);
                    }
                    ordered.emplace_back(std::make_pair(category_pos, num(c, "position", 0.0)), ch);
                }
                for (auto &[pos, ch] : ordered)
                    guild.channels.push_back(std::move(ch)); // ordered below (order_channels)
            }
            if (g.contains("rooms"))
                for (const json &r : g["rooms"])
                {
                    Room room;
                    room.id = text(r, "id");
                    room.name = text(r, "name");
                    room.guild_id = guild.id;
                    room.guild_name = guild.name;
                    room.art = art_for(room.id, kSceneArt);
                    room.position = num(r, "position", 0.0);
                    room.user_limit = clamp_num(num(r, "user_limit", 0.0), 0);
                    if (const auto parent = category_of.find(text(r, "parent_id")); parent != category_of.end())
                    {
                        room.category_id = parent->first;
                        room.category = parent->second.second;
                        room.category_pos = parent->second.first;
                    }
                    rooms[room.id] = {guild.id, guild.name, room.name};
                    const auto states = voice.find(room.id);
                    if (states != voice.end() && states->is_array() && !states->empty())
                    {
                        for (const json &st : *states)
                            room.member_ids.push_back(text(st, "user_id"));
                        room.member_count = static_cast<int>(room.member_ids.size());
                        s.live_rooms.push_back(room);
                    }
                    guild.rooms.push_back(room); // every room, empty ones too (the channel list shows them)
                }
            order_channels(guild);
            s.guilds.push_back(std::move(guild));
        }
    // The server list as the account arranged it (core: settings guild_folders).
    s.folders.clear();
    if (t.contains("folders") && t["folders"].is_array())
        for (const json &f : t["folders"])
        {
            GuildFolder folder;
            folder.id = text(f, "id");
            folder.name = text(f, "name");
            if (f.contains("color") && f["color"].is_number())
            {
                folder.has_color = true;
                folder.color = static_cast<std::uint32_t>(clamp_num(num(f, "color", 0.0), 0)) & 0xffffffu;
            }
            if (f.contains("guilds") && f["guilds"].is_array())
                for (const json &id : f["guilds"])
                    if (id.is_string())
                        folder.guild_ids.push_back(id.get<std::string>());
            s.folders.push_back(folder);
        }
    std::vector<std::string> guild_positions;
    if (t.contains("guild_positions") && t["guild_positions"].is_array())
        for (const json &id : t["guild_positions"])
            if (id.is_string())
                guild_positions.push_back(id.get<std::string>());
    order_guilds(s.guilds, s.folders, guild_positions);
    std::sort(s.live_rooms.begin(), s.live_rooms.end(),
              [](const Room &a, const Room &b) { return a.member_count > b.member_count; });

    // Friends with presence and the room they are in.
    std::map<std::string, std::string> in_room;
    std::set<std::string> live; // sharing their screen (Go Live) where they are
    for (const auto &[channel, states] : voice.items())
        if (states.is_array())
            for (const json &st : states)
            {
                in_room[text(st, "user_id")] = channel;
                if (flag(st, "self_stream", false))
                    live.insert(text(st, "user_id"));
            }
    s.friends.clear();
    s.friends_online = 0;
    if (t.contains("friends") && t["friends"].is_array())
        for (const json &id_json : t["friends"])
        {
            const std::string id = id_json.is_string() ? id_json.get<std::string>() : std::string();
            User u = users.count(id) ? users[id] : User{};
            u.id = id;
            u.is_friend = true;
            u.art = art_for(id, kAvatarArt);
            const auto p = presence.find(id);
            if (p != presence.end())
            {
                u.presence = presence_of(text(*p, "status"));
                // An older core sends no activity_type: its activity is a game.
                u.activity = activity_text(clamp_num(num(*p, "activity_type", 0.0), 0), text(*p, "activity"));
                u.custom_status = text(*p, "custom");
                // The same activity unworded, for Home's Active Now (core set_presence).
                u.activity_name = text(*p, "activity");
                u.activity_type = u.activity_name.empty() ? -1 : clamp_num(num(*p, "activity_type", 0.0), 0);
                u.activity_details = text(*p, "activity_details");
            }
            const auto room = in_room.find(id);
            if (room != in_room.end())
            {
                u.voice_channel_id = room->second; // a server room, or a DM call
                u.streaming = live.count(id) > 0;
                if (rooms.count(room->second))
                {
                    u.voice_room = rooms[room->second].name;
                    u.voice_guild_id = rooms[room->second].guild_id;
                    u.voice_guild_name = rooms[room->second].guild_name;
                }
            }
            if (u.presence != Presence::offline)
                ++s.friends_online;
            s.friends.push_back(u);
        }
    s.requests_in.clear();
    s.requests_out.clear();
    for (const auto &[key, into] : {std::pair<const char *, std::set<std::string> *>{"requests_in", &s.requests_in},
                                    {"requests_out", &s.requests_out}})
        if (t.contains(key) && t[key].is_array())
            for (const json &id : t[key])
                if (id.is_string())
                    into->insert(id.get<std::string>());
    // Other people seen in rooms or DMs, so avatars and names resolve.
    for (const auto &[id, u] : users)
    {
        const bool known = id == s.me.id || std::any_of(s.friends.begin(), s.friends.end(),
                                                         [&](const User &f) { return f.id == id; });
        if (!known)
        {
            User other = u;
            other.presence = Presence::offline;
            s.friends.push_back(other); // offline: Home rows skip them, lookups find them
        }
    }

    // Direct messages: by recency, unread ones counted.
    std::vector<Conversation> dms;
    if (t.contains("dms") && t["dms"].is_array())
        for (const json &d : t["dms"])
        {
            Conversation conv;
            conv.channel_id = text(d, "id");
            const std::string last = text(d, "last_message_id");
            conv.time_ms = snowflake_ms(last);
            std::string name = text(d, "name");
            if (d.contains("recipient_ids") && d["recipient_ids"].is_array() && !d["recipient_ids"].empty())
            {
                conv.user_id = d["recipient_ids"][0].is_string() ? d["recipient_ids"][0].get<std::string>() : "";
                if (name.empty())
                    for (const json &rid : d["recipient_ids"])
                        if (rid.is_string() && users.count(rid.get<std::string>()))
                            name += (name.empty() ? "" : ", ") + users[rid.get<std::string>()].name;
            }
            conv.title = name.empty() ? std::string("Direct message") : name;
            if (clamp_num(num(d, "type", 1.0), 1) == 1 && !conv.user_id.empty())
                s.dm_by_user[conv.user_id] = conv.channel_id;
            const auto [has_unread, mentions] = read_of(conv.channel_id, last);
            conv.unread = has_unread ? std::max(1, mentions) : 0;
            conv.preview = has_unread ? "New messages" : "Direct message";
            if (has_unread)
                ++s.unread_total;
            dms.push_back(conv);
        }

    // Recent: unread channels and DMs first by time, then the latest DMs.
    std::vector<Conversation> recent = unread;
    for (const Conversation &d : dms)
        if (d.unread > 0)
            recent.push_back(d);
    std::sort(recent.begin(), recent.end(), [](const auto &a, const auto &b) { return a.time_ms > b.time_ms; });
    // Latest activity first, as the clients list DMs; ties by id so a refresh never swaps them.
    std::sort(dms.begin(), dms.end(), [](const auto &a, const auto &b) {
        return a.time_ms != b.time_ms ? a.time_ms > b.time_ms : id_before(b.channel_id, a.channel_id);
    });
    s.dms = dms;
    for (const Conversation &d : dms)
        if (d.unread == 0 && recent.size() < 8)
            recent.push_back(d);
    if (recent.size() > 8)
        recent.resize(8);
    s.recent = recent;

    // Who is in each voice channel and DM call, for the voice screens.
    s.seats.clear();
    for (const auto &[channel, states] : voice.items())
    {
        std::vector<VoiceSeat> &seats = s.seats[channel];
        if (states.is_array())
            for (const json &st : states)
            {
                VoiceSeat seat{text(st, "user_id"), flag(st, "self_mute", false), flag(st, "self_deaf", false)};
                seat.video = flag(st, "self_video", false);
                seat.stream = flag(st, "self_stream", false);
                seat.server_mute = flag(st, "mute", false);
                seat.server_deaf = flag(st, "deaf", false);
                seat.muted = seat.muted || seat.server_mute; // desktop marks a server mute the same way
                seat.deafened = seat.deafened || seat.server_deaf;
                seats.push_back(seat);
            }
    }
    // DM calls going on or ringing; a ring lists the people it still rings.
    s.calls.clear();
    if (t.contains("calls") && t["calls"].is_object())
        for (const auto &[channel, c] : t["calls"].items())
        {
            Call call;
            call.channel_id = channel;
            for (const auto &[user_id, dm] : s.dm_by_user)
                if (dm == channel)
                    call.peer_id = user_id;
            if (c.contains("ringing") && c["ringing"].is_array())
                for (const json &id : c["ringing"])
                    if (id.is_string())
                        call.ringing.push_back(id.get<std::string>());
            s.calls.push_back(call);
        }
    // The voice state itself comes from /api/voice (poll_voice); here only its names.
    resolve_voice(s);
}

} // namespace

// ---- client thread -------------------------------------------------------------

Client::Client(int port) : port_(port), hw_hang_(std::make_unique<hui::vdec::HwHangWatch>()) {}

Client::~Client()
{
    stop_ = true;
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        video_cv_.notify_all();
    }
    if (video_started_)
        pthread_join(video_thread_, nullptr);
    if (hw_started_) // started by the video thread only: joined after it
    {
        if (hw_hang_->busy_ms(steady_ms()) > 1000) // inside a decoder call that may never return
        {
            hui::sys::log("[HWDEC] exit: decode thread inside a call for %lld ms, not waited for",
                          static_cast<long long>(hw_hang_->busy_ms(steady_ms())));
            pthread_detach(hw_thread_);
        }
        else
            pthread_join(hw_thread_, nullptr);
    }
    if (started_)
        pthread_join(thread_, nullptr);
    for (int i = 0; i < images_started_; ++i)
        pthread_join(image_threads_[i], nullptr);
    if (events_started_)
        pthread_join(events_thread_, nullptr);
}

// pthread rather than std::thread, as spot5 does on the console.
void Client::start()
{
    // The core may close a connection mid-request; that is an error to retry, not SIGPIPE.
    std::signal(SIGPIPE, SIG_IGN);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1u << 20); // JSON parsing of a large account
    started_ = pthread_create(
                   &thread_, &attr,
                   [](void *self) -> void * {
                       static_cast<Client *>(self)->run();
                       return nullptr;
                   },
                   this) == 0;
    events_started_ = pthread_create(
                          &events_thread_, &attr,
                          [](void *self) -> void * {
                              static_cast<Client *>(self)->run_events();
                              return nullptr;
                          },
                          this) == 0;
    for (pthread_t &t : image_threads_)
        images_started_ += pthread_create(
                               &t, &attr,
                               [](void *self) -> void * {
                                   static_cast<Client *>(self)->run_images();
                                   return nullptr;
                               },
                               this) == 0;
    video_started_ = pthread_create(
                         &video_thread_, &attr,
                         [](void *self) -> void * {
                             static_cast<Client *>(self)->run_video();
                             return nullptr;
                         },
                         this) == 0;
    pthread_attr_destroy(&attr);
    if (!started_ || !images_started_ || !events_started_ || !video_started_)
        hui::sys::log("[CLIENT] could not start its threads");
}

void Client::submit(const Request &incoming)
{
    if (incoming.kind == Request::Kind::video_watch) // every frame while watched: no queue
    {
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            viewer_.set_quality(incoming.value); // Auto / 720p / 1080p (src/video_watch.h)
        }
        watch_video(incoming.user_id);
        return;
    }
    if (incoming.kind == Request::Kind::audio_scan && audio_scan_queued_.exchange(true))
        return; // one is on its way
    if (incoming.kind == Request::Kind::audio_watch)
    {
        audio_watch_ms_ = steady_ms() + 1500;
        return;
    }
    if (incoming.kind == Request::Kind::video_tiles) // the call grid's plan, each second: no queue
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        tile_plan_ = grid::decode_plan(incoming.content);
        tile_plan_ms_ = steady_ms();
        video_cv_.notify_all();
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Request request = incoming;
    // Show a sent message at once; the gateway's echo (same nonce) replaces it.
    if (request.kind == Request::Kind::send)
    {
        static std::uint64_t sequence = 0;
        // A snowflake-shaped nonce, as the official client sends.
        request.nonce = std::to_string(((static_cast<std::uint64_t>(now_ms()) - 1420070400000ull) << 22) +
                                       (++sequence & 0x3fffff));
        Message m;
        m.id = "pending-" + request.nonce;
        m.nonce = request.nonce;
        m.channel_id = request.channel_id;
        m.author_id = snapshot_.me.id;
        m.content = readable(request.content, json::object(), &m.emojis); // drawn as the echo will be
        if (!request.sticker_id.empty())
            m.stickers.push_back({request.sticker_id, request.sticker_name, request.sticker_format});
        m.time_ms = now_ms();
        m.pending = true;
        std::vector<Message> &ms = edit_messages(snapshot_, request.channel_id);
        for (const Message &original : ms)
            if (!request.reply_to.empty() && original.id == request.reply_to)
            {
                m.reply_author = original.author_name;
                m.reply_text = original.content;
                if (const User *u = find_user(snapshot_, original.author_id))
                    m.reply_author = u->name;
            }
        ms.push_back(m);
        publish();
    }
    queue_.push_back(request);
}

bool Client::take(Snapshot &out)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (taken_ == version_)
        return false;
    out = snapshot_;
    taken_ = version_;
    return true;
}

void Client::publish()
{
    snapshot_.now_ms = now_ms();
    ++version_;
}

void Client::set_front(bool front)
{
    g_front = front;
}

bool Client::front() const
{
    return g_front;
}

int Client::leave_voice_now(int timeout_ms)
{
    // Straight from the calling thread (the fatal teardown's): the client thread may be the one
    // that stopped. One loopback request; the core answers at once and leaves on its own threads.
    return http(port_, "POST", "/api/voice/leave", "{}", kReplyMax, timeout_ms).status;
}

void Client::test_notice(const std::string &text)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Notice n;
    n.seq = ++notice_seq_;
    n.channel_id = "test";
    n.author = snapshot_.me;
    n.title = snapshot_.me.name + " (test)";
    n.text = text;
    n.kind = 3;
    n.for_me = true;
    snapshot_.notices.push_back(std::move(n));
    if (snapshot_.notices.size() > 8)
        snapshot_.notices.erase(snapshot_.notices.begin());
    publish();
}

void Client::set_cache_dir(const std::string &dir)
{
    cache_dir_ = dir;
}

bool Client::cached_image(const std::string &url, Image &out) const
{
    const std::string key = cache_dir_.empty() ? std::string() : image_cache_key(url);
    std::string bytes;
    if (key.empty() || !read_whole(cache_dir_ + "/" + key + ".png", bytes, 1u << 20))
        return false;
    int w = 0, h = 0, n = 0;
    std::uint8_t *px = stbi_load_from_memory(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                             static_cast<int>(bytes.size()), &w, &h, &n, 4);
    if (!px)
    {
        std::remove((cache_dir_ + "/" + key + ".png").c_str()); // damaged: fetched again
        return false;
    }
    out.url = url;
    out.w = w, out.h = h;
    out.rgba.assign(px, px + static_cast<std::size_t>(w) * h * 4);
    stbi_image_free(px);
    return true;
}

void Client::remember_people(Snapshot &s)
{
    if (cache_dir_.empty())
        return;
    const std::string path = cache_dir_ + kPeopleFile;
    if (!people_loaded_)
    {
        people_loaded_ = true;
        std::string data;
        if (read_whole(path, data, 2u << 20))
        {
            std::size_t at = 0;
            while (at < data.size() && people_.size() < kPeopleMax)
            {
                std::size_t end = data.find('\n', at);
                if (end == std::string::npos)
                    end = data.size();
                const std::string line = data.substr(at, end - at);
                at = end + 1;
                const std::size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
                if (t2 == std::string::npos || t1 == 0)
                    continue;
                people_[line.substr(0, t1)] = {line.substr(t2 + 1), line.substr(t1 + 1, t2 - t1 - 1)};
            }
            hui::sys::log("[CLIENT] people cache: %zu", people_.size());
        }
    }
    auto known = [&](const std::string &id) {
        return id == s.me.id ||
               std::any_of(s.friends.begin(), s.friends.end(), [&](const User &u) { return u.id == id; });
    };
    // People in a call the core has no user object for (yet): last launch's name and face.
    for (const auto &[channel, seats] : s.seats)
        for (const VoiceSeat &seat : seats)
            if (!seat.user_id.empty() && !known(seat.user_id))
                if (const auto p = people_.find(seat.user_id); p != people_.end())
                {
                    User u;
                    u.id = seat.user_id;
                    u.name = p->second.name;
                    u.avatar_url = p->second.avatar_url;
                    u.art = art_for(u.id, kAvatarArt);
                    s.friends.push_back(u); // offline, not a friend: lookups only (as apply_tree's others)
                }
    // Gaps in what the tree has (a friend whose user object has not come), and what to keep.
    auto take = [&](User &u) {
        if (u.id.empty())
            return;
        const auto p = people_.find(u.id);
        if (p != people_.end())
        {
            if (u.name.empty())
                u.name = p->second.name;
            if (u.avatar_url.empty())
                u.avatar_url = p->second.avatar_url;
        }
        if (u.name.empty() || u.avatar_url.empty())
            return;
        if (p == people_.end() && people_.size() >= kPeopleMax)
            return;
        Person &kept = people_[u.id];
        if (kept.name != u.name || kept.avatar_url != u.avatar_url)
        {
            kept = {u.name, u.avatar_url};
            people_dirty_ = true;
        }
    };
    take(s.me);
    for (User &u : s.friends)
        take(u);
    if (!people_dirty_ || now_ms() - people_saved_ms_ < 5000)
        return; // at most every few seconds: presence churn must not rewrite the file each poll
    std::string data;
    for (const auto &[id, p] : people_)
    {
        std::string name = p.name;
        for (char &c : name)
            if (c == '\t' || c == '\n' || c == '\r')
                c = ' ';
        data += id + "\t" + p.avatar_url + "\t" + name + "\n";
    }
    if (write_whole(path, data))
        people_dirty_ = false;
    people_saved_ms_ = now_ms();
}

void Client::want_image(const std::string &url)
{
    std::lock_guard<std::mutex> lock(mutex_);
    image_queue_.push_back(url);
}


std::vector<Client::Audio> Client::take_audio()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Audio> out;
    out.swap(audio_);
    return out;
}

std::vector<Image> Client::take_images()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Image> out;
    out.swap(images_);
    return out;
}

// Everything queued, newest asks first (what is on screen now).
void Client::fetch_images()
{
    for (;;)
    {
        Image image;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (image_queue_.empty())
                return;
            image.url = image_queue_.back();
            image_queue_.pop_back();
        }
        std::string query;
        for (const unsigned char c : image.url)
        {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
                query += static_cast<char>(c);
            else
            {
                char hex[4];
                std::snprintf(hex, sizeof hex, "%%%02X", c);
                query += hex;
            }
        }
        const Reply reply = http(port_, "GET", "/api/image?url=" + query);
        const std::string log_url = image.url.substr(0, image.url.find_first_of("?#"));
        const bool lottie = image.url.find("/stickers/") != std::string::npos && image.url.find(".json") != std::string::npos;
        const bool gif = image.url.find("/stickers/") != std::string::npos && image.url.find(".gif") != std::string::npos;
        if (reply.status == 200 && (lottie || gif))
        {
            // A sticker: its frames, as one sheet.
            FrameSheet frames;
            const bool still = image.url.find("?still") != std::string::npos; // a picker preview: one small frame
            const std::int64_t started = now_ms();
            if (lottie ? render_lottie(reply.body, still ? 96 : kStickerPixels, frames, still ? 1 : 48)
                       : decode_gif(reply.body, frames))
            {
                hui::sys::log("[CLIENT] sticker %s: %d frames in %lld ms", log_url.c_str(), frames.frames,
                              static_cast<long long>(now_ms() - started));
                image.w = frames.w, image.h = frames.h;
                image.frames = frames.frames, image.columns = frames.columns, image.fps = frames.fps;
                image.rgba = std::move(frames.rgba);
            }
        }
        else if (reply.status == 200)
        {
            int n = 0;
            if (std::uint8_t *px = stbi_load_from_memory(reinterpret_cast<const std::uint8_t *>(reply.body.data()),
                                                         static_cast<int>(reply.body.size()), &image.w, &image.h, &n, 4))
            {
                image.rgba.assign(px, px + static_cast<std::size_t>(image.w) * image.h * 4);
                stbi_image_free(px);
                // Kept on disk for the next launch (cached_image): the bytes as Discord sent them.
                if (const std::string key = cache_dir_.empty() ? std::string() : image_cache_key(image.url);
                    !key.empty() && reply.body.size() <= (1u << 20))
                    write_whole(cache_dir_ + "/" + key + ".png", reply.body);
            }
            else
                image.w = image.h = 0;
        }
        if (image.rgba.empty()) // its stand-in shows until the app asks again (10 s on): say why
            hui::sys::log("[CLIENT] image failed (%d, %zu bytes): %s", reply.status, reply.body.size(),
                          log_url.c_str());
        std::lock_guard<std::mutex> lock(mutex_);
        images_.push_back(std::move(image));
    }
}

// ---- the watched camera (video_viewer.hpp, src/video_frame.h) ----

void Client::watch_video(const std::string &user_id)
{
    std::lock_guard<std::mutex> lock(video_mutex_);
    if (!g_front && !user_id.empty()) // no watching in the background: remembered for the return
    {
        vfocus_app_leave(&focus_app_, user_id.c_str());
        return;
    }
    const VideoViewer::State before = viewer_.state();
    const std::string was = viewer_.user();
    viewer_.watch(user_id, steady_ms());
    if (viewer_.state() == VideoViewer::State::idle || viewer_.user() != was)
        video_fresh_ = false, video_frame_ = VideoFrame{}; // another stream: the old frame goes
    if (before != viewer_.state() || was != viewer_.user())
        video_cv_.notify_all();
}

VideoViewer::State Client::video_state(std::string &user_id)
{
    std::lock_guard<std::mutex> lock(video_mutex_);
    user_id = viewer_.user();
    return viewer_.state();
}

bool Client::take_video_frame(VideoFrame &out)
{
    std::lock_guard<std::mutex> lock(video_mutex_);
    if (!video_fresh_)
        return false;
    std::swap(out, video_frame_); // out's old buffer comes back for the next frame
    video_fresh_ = false;
    ++shown_[out.user_id].consumed;
    return true;
}

std::vector<Client::VideoFrame> Client::take_thumb_frames()
{
    std::vector<VideoFrame> out;
    std::lock_guard<std::mutex> lock(video_mutex_);
    for (auto &kv : thumb_frames_)
    {
        ++shown_[kv.first].consumed;
        out.push_back(std::move(kv.second));
    }
    thumb_frames_.clear();
    return out;
}

std::vector<std::string> Client::thumb_users()
{
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(video_mutex_);
    for (const vthumb &t : thumbs_.t)
        if (t.active)
            out.emplace_back(t.user);
    return out;
}

// Idle: asleep on the condition (no request at all). Watching: one GET at a time, paced by the
// viewer; the body is checked (vframe_header_decode) and converted to RGBA here, off the UI
// thread. A late answer for another watch, or an older seq, is dropped by the viewer.
// Live tiles (src/video_policy.h vthumbs) share this thread: after the watched stream's request,
// the earliest due tile is fetched (5 fps each, at most VTHUMB_MAX), so joining a call never waits
// on them and each tile repaints as its own frame arrives. The call's cameras and video_mode are
// read from the snapshot each pass; Off drops every tile at once and asks the core for nothing.
void Client::run_video()
{
    std::vector<std::uint8_t> rgba, nv12;
    vthumbs_init(&thumbs_);
    while (!stop_)
    {
        std::vector<std::string> cams;
        int mode = VMODE_DEFAULT;
        int hwdec = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            mode = snapshot_.prefs.video_mode;
            hwdec = snapshot_.prefs.video_hwdec;
            if (snapshot_.voice.state == VoiceState::connected)
                cams.assign(snapshot_.voice.cameras.begin(), snapshot_.voice.cameras.end());
        }
        // prefs video_hwdec: a decoder call stuck 10 s cannot be cancelled. This thread (never the UI
        // thread) abandons it: the viewer goes back to the core's software frames now, and the decode
        // thread destroys that decoder if the call ever returns (discord/hwdec_live.hpp HwHangWatch).
        if (hw_started_ && hw_hang_->check(steady_ms()))
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            if (!hw_user_.empty() && viewer_.user() == hw_user_)
                viewer_.rebase(steady_ms());
            hw_failed_ = true;
            hw_user_.clear();
            hui::sys::log("[HWDEC] watchdog: a decoder call has run %lld ms; decoder abandoned, software decode for "
                          "this launch",
                          static_cast<long long>(hw_hang_->busy_ms(steady_ms())));
        }
        // prefs video_hwdec (default 1 since feature/hwdecode-live): the hardware decode thread, the
        // first time it is on. Its startup probe decides whether hardware decode is used at all. At 0,
        // or without a hardware backend (the host), nothing of it exists and the software path runs as before.
        if (hwdec > 0 && hw_factory_ && !hw_started_)
        {
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 1u << 20); // the library calls run on this stack (the probe's size)
            hw_started_ = pthread_create(
                              &hw_thread_, &attr,
                              [](void *self) -> void * {
                                  static_cast<Client *>(self)->run_hw();
                                  return nullptr;
                              },
                              this) == 0;
            pthread_attr_destroy(&attr);
            hui::sys::log("[HWDEC] video_hwdec=%d: hardware decode thread %s", hwdec,
                          hw_started_ ? "started" : "could not start");
        }
        // App focus (src/video_policy.h vfocus): main.cpp's sceSystemServiceGetStatus check
        // (g_front, every 30 frames) is the signal; nothing new is polled. Off screen: the viewer
        // closes (its user remembered), every tile goes, no frame is asked for, and the core is
        // told so it closes its decoders; a beat every 2 s keeps its 5 s timeout fed.
        const bool front = g_front;
        bool post = false;
        std::vector<std::string> live; // the cameras the core decodes from now on (src/video_live.h)
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            int changed = 0;
            post = vfocus_app_update(&focus_app_, front, steady_ms(), &changed) != 0;
            if (changed && !front)
            {
                vfocus_app_leave(&focus_app_, viewer_.user().c_str());
                viewer_.stop();
                video_fresh_ = false, video_frame_ = VideoFrame{};
                hui::sys::log("[CLIENT] video focus: app left the screen, viewer closed (resume %s)",
                              focus_app_.resume_user[0] ? focus_app_.resume_user : "-");
            }
            else if (changed && front)
            {
                std::vector<const char *> ids;
                for (const std::string &c : cams)
                    ids.push_back(c.c_str());
                const char *again = vfocus_app_resume(&focus_app_, ids.data(), static_cast<int>(ids.size()));
                if (again)
                    viewer_.watch(again, steady_ms());
                hui::sys::log("[CLIENT] video focus: app back on screen, viewer %s", again ? again : "not restored");
            }
            // The call grid's plan, while fresh: only its cameras, in its order; no plan (an older
            // screen, the call not on screen): every camera, the first ones, as before.
            const bool planned = !tile_plan_.empty() && steady_ms() - tile_plan_ms_ <= kTilePlanMs;
            std::vector<std::string> wanted = cams;
            if (planned)
            {
                wanted.clear();
                for (const grid::Want &w : tile_plan_)
                    wanted.push_back(w.user_id);
            }
            live = pages::live_list(viewer_.user(), wanted, cams, live_sent_, !planned);
        }
        // The beat carries the list, so it also goes at once when the list changes.
        if (post || (front && live != live_sent_))
        {
            std::string ids;
            for (const std::string &u : live)
                ids += (ids.empty() ? "" : ",") + u;
            http(port_, "POST", "/api/video_focus",
                 front ? "{\"focused\":true,\"live\":\"" + ids + "\"}" : "{\"focused\":false}", 4096, 1000);
            live_sent_ = front ? live : std::vector<std::string>{};
        }
        if (!front)
            mode = VMODE_OFF; // tiles drop, nothing fetched
        bool thumb = false;
        unsigned thumb_w = vq_tier_table[0].w, thumb_h = vq_tier_table[0].h; // T0 unless the grid's plan says
        vthumb_ticket tt{};
        VideoViewer::Ticket ticket;
        std::string user, size_query;
        Shown shown;
        {
            std::unique_lock<std::mutex> lock(video_mutex_);
            if (stop_) // checked under the lock the destructor notifies under: no lost wake-up
                break;
            const std::int64_t now = steady_ms();
            viewer_.tick(now);
            if (!front && viewer_.state() != VideoViewer::State::idle)
                viewer_.stop();
            const bool planned = !tile_plan_.empty() && now - tile_plan_ms_ <= kTilePlanMs;
            std::vector<const char *> ids; // exactly what the core was told; the watched one is the viewer's
            for (const std::string &c : live)
                ids.push_back(c.c_str());
            vthumbs_sync(&thumbs_, mode, ids.data(), static_cast<int>(ids.size()), viewer_.user().c_str(), now);
            for (auto it = thumb_frames_.begin(); it != thumb_frames_.end();) // tiles that went: frames go
            {
                bool active = false;
                for (const vthumb &t : thumbs_.t)
                    active |= t.active && it->first == t.user;
                it = active ? std::next(it) : thumb_frames_.erase(it);
            }
            std::int64_t thumb_wait = -1;
            const int slot = vthumbs_next(&thumbs_, now, &thumb_wait);
            // The hardware decoder feeds the viewer itself (run_hw): no GET /api/video_frame for it.
            const bool hw_owns = !hw_user_.empty() && hw_user_ == viewer_.user();
            if (!hw_owns && viewer_.state() != VideoViewer::State::idle && viewer_.due(now))
            {
                ticket = viewer_.begin(now);
                user = viewer_.user();
                size_query = viewer_.size_query();
            }
            else if (slot >= 0)
            {
                tt = vthumbs_begin(&thumbs_, slot);
                user = thumbs_.t[slot].user;
                thumb = true;
                for (const grid::Want &w : tile_plan_) // a large tile asks for more (the core's ladder caps it)
                    if (planned && w.user_id == user)
                        thumb_w = w.max_w, thumb_h = w.max_h;
            }
            else
            {
                std::int64_t wait = 500; // no tile, nobody watched: look at the call again soon
                if (!hw_owns && viewer_.state() != VideoViewer::State::idle)
                    wait = std::clamp<std::int64_t>(viewer_.next_at() - now, 1, 100);
                if (thumb_wait >= 0)
                    wait = std::min<std::int64_t>(wait, std::max<std::int64_t>(thumb_wait, 1));
                video_cv_.wait_for(lock, std::chrono::milliseconds(wait));
                continue;
            }
            shown = shown_[user];
        }
        const std::string counters =
            "&consumed=" + std::to_string(shown.consumed) + "&stale=" + std::to_string(shown.stale);
        if (thumb)
        {
            const Reply reply = http(port_, "GET",
                                     std::string("/api/video_frame?view=") +
                                         (thumb_h >= vq_tier_table[2].h ? "full" : "thumb") + // a big tile is a full view
                                         "&user=" + user + "&after=" + std::to_string(tt.after) +
                                         "&max_w=" + std::to_string(thumb_w) + "&max_h=" + std::to_string(thumb_h) +
                                         counters,
                                     {}, VFRAME_HEADER + VFRAME_MAX_PAYLOAD + 4096, 2000);
            int result = VTHUMB_FAILED;
            vframe_header h{};
            if (reply.status == 200)
            {
                const auto *body = reinterpret_cast<const std::uint8_t *>(reply.body.data());
                if (vframe_header_decode(body, reply.body.size(), VFRAME_MAX_PAYLOAD, &h) == VFRAME_OK)
                {
                    rgba.resize(static_cast<std::size_t>(h.width) * h.height * 4);
                    const std::uint8_t *y = body + VFRAME_HEADER;
                    vframe_nv12_to_rgba(y, h.y_stride, y + static_cast<std::size_t>(h.y_stride) * h.height,
                                        h.uv_stride, h.width, h.height, rgba.data());
                    result = VTHUMB_FRAME;
                }
            }
            else if (reply.status == 204)
                result = VTHUMB_NONE;
            else if (reply.status == 404)
                result = VTHUMB_GONE;
            else if (reply.status == 409)
                result = VTHUMB_DISABLED;
            std::lock_guard<std::mutex> lock(video_mutex_);
            if (vthumbs_finish(&thumbs_, tt, result, h.seq, steady_ms()))
            {
                auto it = thumb_frames_.find(user);
                if (it != thumb_frames_.end()) // the UI never took the last one: it went stale
                    ++shown_[user].stale;
                VideoFrame &f = thumb_frames_[user];
                f.user_id = user;
                f.width = static_cast<int>(h.width);
                f.height = static_cast<int>(h.height);
                f.src_width = h.src_width;
                f.src_height = h.src_height;
                f.seq = h.seq;
                std::swap(f.rgba, rgba);
            }
            continue;
        }
        const Reply reply =
            http(port_, "GET",
                 "/api/video_frame?view=full&user=" + user + "&after=" + std::to_string(ticket.after) + size_query +
                     counters,
                 {}, VFRAME_HEADER + VFRAME_MAX_PAYLOAD + 4096, 2000);
        VideoViewer::Result result = VideoViewer::Result::failed;
        vframe_header h{};
        bool yuv = false;          // prefs video_yuv_shader: this frame is packed NV12
        std::uint64_t prep_us = 0; // the conversion (or the pack)
        if (reply.status == 200)
        {
            const auto *body = reinterpret_cast<const std::uint8_t *>(reply.body.data());
            const int rc = vframe_header_decode(body, reply.body.size(), VFRAME_MAX_PAYLOAD, &h);
            if (rc == VFRAME_OK)
            {
                // video_yuv_shader 0: rgba, exactly as before (gfx/yuv_video.hpp fill_frame); 1: packed NV12.
                yuv = yuv_frames();
                const std::uint8_t *y = body + VFRAME_HEADER;
                const std::uint64_t p0 = hui::vdec::hw_now_us();
                hui::gfx::yuv::fill_frame(yuv, y, h.y_stride, y + static_cast<std::size_t>(h.y_stride) * h.height,
                                          h.uv_stride, h.width, h.height, rgba, nv12);
                prep_us = hui::vdec::hw_now_us() - p0;
                result = VideoViewer::Result::frame;
            }
            else
            {
                static int logged = 0;
                if (logged++ < 5)
                    hui::sys::log("[CLIENT] video frame refused rc=%d (%zu bytes)", rc, reply.body.size());
            }
        }
        else if (reply.status == 204)
            result = VideoViewer::Result::none;
        else if (reply.status == 404)
            result = VideoViewer::Result::gone;
        else if (reply.status == 409)
            result = VideoViewer::Result::disabled;
        std::lock_guard<std::mutex> lock(video_mutex_);
        if (viewer_.finish(ticket, result, h.seq, steady_ms()))
        {
            if (video_fresh_ && video_frame_.user_id == user) // replaced before the UI showed it
                ++shown_[user].stale;
            video_frame_.user_id = user;
            video_frame_.width = static_cast<int>(h.width);
            video_frame_.height = static_cast<int>(h.height);
            video_frame_.src_width = h.src_width;
            video_frame_.src_height = h.src_height;
            video_frame_.seq = h.seq;
            video_frame_.yuv = yuv;
            video_frame_.prep_us = prep_us;
            if (yuv)
                std::swap(video_frame_.nv12, nv12);
            else
                std::swap(video_frame_.rgba, rgba);
            video_fresh_ = true;
        }
    }
}

// ---- prefs video_hwdec: the hardware decoder (discord/vdec_hw.hpp, src/video_au.h) ----

bool Client::take_hw_test_frame(VideoFrame &out)
{
    std::lock_guard<std::mutex> lock(video_mutex_);
    if (!hw_test_fresh_)
        return false;
    std::swap(out, hw_test_frame_);
    hw_test_fresh_ = false;
    return true;
}

namespace
{
std::uint64_t pct(std::vector<std::uint64_t> v, unsigned p) // the p-th percentile (0 min, 50 median, 100 max)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min<std::size_t>(v.size() - 1, v.size() * p / 100)];
}
} // namespace

// One subscriber at a time (the core forwards one user's units): the user the viewer watches, else
// (prefs video_hwdec_synth) the core's synthetic stream. A long poll (GET /api/video_au, at most
// 100 ms) brings the units forwarded since the last one, and each goes to that stream's
// HwStreamSession (discord/hwdec_live.hpp). The session creates its decoder at the first eligible
// keyframe and destroys it on unsubscribe, page-out or end of stream. On any failure it falls back.
// The viewer is handed to hardware only at the first good hardware picture, and handed back the
// moment the session stops serving. The core keeps decoding in software meanwhile (video_hwdec 1),
// so the hand-back loses no frame. A stream that fails twice, a dead library, or a call stuck 10 s
// (seen by run_video) ends hardware decode for this launch. Each picture is converted as before
// (fill_frame: RGBA, or NV12 with video_yuv_shader).
void Client::run_hw()
{
    using namespace hui::vdec;
    std::unique_ptr<HwBackend> backend = hw_factory_();
    if (!backend)
        return;
    HwLog log = [](const char *line) { hui::sys::log("%s", line); };
    HwDecodePolicy policy(log);
    HwHangWatch &hang = *hw_hang_;
    auto give_up = [&](const char *why) {
        std::lock_guard<std::mutex> lock(video_mutex_);
        if (!hw_user_.empty() && viewer_.user() == hw_user_)
            viewer_.rebase(steady_ms());
        hw_failed_ = true;
        hw_user_.clear();
        video_cv_.notify_all();
        hui::sys::log("[HWDEC] hardware decode off for this launch (%s): the viewer stays on the core's software "
                      "decode",
                      why);
    };
    // The startup probe, once, here on the decode thread (never the UI thread): cheap, cached.
    hang.enter(steady_ms());
    const bool sound = policy.probe_once([&](std::string *why) { return backend->probe(why); });
    hang.leave();
    if (!sound)
    {
        give_up("startup probe unsound");
        return;
    }
    HwBudget budget;
    std::map<std::string, std::unique_ptr<HwStreamSession>> sessions; // failures counted per stream
    HwStreamSession *cur = nullptr;
    std::vector<std::uint8_t> au(VFWD_MAX_AU);
    vfwd_reader reader;
    vfwd_reader_init(&reader, au.data(), au.size());
    std::vector<std::uint8_t> rgba, nv12;
    std::string user;              // subscribed now
    std::uint64_t after = 0;
    std::uint64_t pic_seq = 0;     // the viewer's seq for hardware frames (from 1 at each hand-over)
    std::int64_t last_key_ask = 0;
    // the 2 s statistics window
    std::int64_t window_ms = steady_ms();
    unsigned polls = 0, empty_polls = 0, batches = 0, records = 0, pictures = 0, refused = 0;
    std::uint64_t bytes = 0;
    std::vector<std::uint64_t> convert_us, latency_us, decode_us;
    hui::sys::log("[HWDEC] thread up");
    auto log_window = [&](bool force) {
        const std::int64_t now = steady_ms();
        if (!force && now - window_ms < 2000)
            return;
        const double secs = static_cast<double>(std::max<std::int64_t>(now - window_ms, 1)) / 1000.0;
        HwFeeder *feeder = cur ? cur->feeder() : nullptr;
        if (feeder)
        {
            for (unsigned us : feeder->stats().decode_us)
                decode_us.push_back(us);
            feeder->stats().decode_us.clear();
        }
        if (polls || pictures)
        {
            const HwFeedStats none{};
            const HwFeedStats &fs = feeder ? feeder->stats() : none;
            hui::sys::log("[HWDEC] stats user=%s state=%s serving=%d secs=%.1f pictures=%u fps=%.1f records=%u "
                          "batches=%u polls=%u empty=%u bytes=%llu decode_us min=%llu med=%llu p95=%llu max=%llu "
                          "convert_us med=%llu max=%llu latency_ms(core forward->rgba) min=%.1f med=%.1f p95=%.1f "
                          "max=%.1f totals decodes=%u pictures=%u flush_pics=%u errors=%u opens=%u reopens=%u "
                          "failures=%u slots=%u/%u mem direct=%llu flexible=%llu",
                          user.empty() ? "-" : user.c_str(), cur ? hw_state_name(cur->state()) : "-",
                          cur && cur->serving() ? 1 : 0, secs, pictures, pictures / secs, records, batches, polls,
                          empty_polls, static_cast<unsigned long long>(bytes),
                          static_cast<unsigned long long>(pct(decode_us, 0)),
                          static_cast<unsigned long long>(pct(decode_us, 50)),
                          static_cast<unsigned long long>(pct(decode_us, 95)),
                          static_cast<unsigned long long>(pct(decode_us, 100)),
                          static_cast<unsigned long long>(pct(convert_us, 50)),
                          static_cast<unsigned long long>(pct(convert_us, 100)),
                          static_cast<double>(pct(latency_us, 0)) / 1000.0,
                          static_cast<double>(pct(latency_us, 50)) / 1000.0,
                          static_cast<double>(pct(latency_us, 95)) / 1000.0,
                          static_cast<double>(pct(latency_us, 100)) / 1000.0, fs.decodes, fs.pictures, fs.from_flush,
                          fs.decode_errors, fs.opens, fs.reopens, cur ? cur->failures() : 0u, budget.in_use(),
                          budget.capacity(), static_cast<unsigned long long>(backend->direct_bytes()),
                          static_cast<unsigned long long>(backend->flexible_bytes()));
        }
        window_ms = now;
        polls = empty_polls = batches = records = pictures = 0;
        bytes = 0;
        convert_us.clear();
        latency_us.clear();
        decode_us.clear();
    };
    // The viewer back on the core's software frames for user (no-op when hardware did not have it).
    auto hand_back = [&](const char *why) {
        std::lock_guard<std::mutex> lock(video_mutex_);
        if (hw_user_.empty())
            return;
        if (viewer_.user() == hw_user_)
            viewer_.rebase(steady_ms());
        hui::sys::log("[HWDEC] stream %s: viewer back on software frames (%s)", hw_user_.c_str(), why);
        hw_user_.clear();
        video_cv_.notify_all();
    };
    auto sink = [&](const HwPicture &pic, const HwFrameMeta &m) {
        const unsigned w = m.width && m.width <= pic.width ? m.width : pic.width;
        const unsigned h = m.height && m.height <= pic.height ? m.height : pic.height;
        const std::uint64_t t0 = hw_now_us();
        // video_yuv_shader 0: rgba, exactly as before (gfx/yuv_video.hpp fill_frame); 1: the visible w x h
        // packed as NV12 (the decoder's pitch and padded rows dropped), converted on the GPU by main.cpp.
        const bool yuv = yuv_frames();
        hui::gfx::yuv::fill_frame(yuv, pic.y, pic.pitch, pic.uv, pic.pitch, w, h, rgba, nv12);
        const std::uint64_t t1 = hw_now_us();
        convert_us.push_back(t1 - t0);
        if (m.at_us && t1 > m.at_us)
            latency_us.push_back(t1 - m.at_us);
        ++pictures;
        VideoFrame f;
        f.user_id = user;
        f.width = static_cast<int>(w);
        f.height = static_cast<int>(h);
        f.src_width = w;
        f.src_height = h;
        f.hw = true;
        f.core_at_us = m.at_us;
        f.ready_us = t1;
        f.yuv = yuv;
        f.prep_us = t1 - t0;
        std::lock_guard<std::mutex> lock(video_mutex_);
        if (user == VFWD_SYNTH_USER)
        {
            f.seq = ++pic_seq;
            std::swap(yuv ? f.nv12 : f.rgba, yuv ? nv12 : rgba);
            hw_test_frame_ = std::move(f);
            hw_test_fresh_ = true;
            return;
        }
        if (viewer_.user() != user || hw_failed_)
            return;
        if (hw_user_ != user) // the first good hardware picture: the viewer is handed over now
        {
            viewer_.rebase(steady_ms());
            hw_user_ = user;
            pic_seq = 0;
            hui::sys::log("[HWDEC] stream %s: hardware pictures flowing (%ux%u), viewer handed over", user.c_str(), w, h);
        }
        f.seq = ++pic_seq;
        if (viewer_.push_frame(f.seq, steady_ms()))
        {
            if (video_fresh_ && video_frame_.user_id == user)
                ++shown_[user].stale;
            std::swap(yuv ? f.nv12 : f.rgba, yuv ? nv12 : rgba);
            video_frame_ = std::move(f);
            video_fresh_ = true;
        }
    };
    // Every call into a session (and so into the decoder) is stamped for the 10 s hang watch.
    auto guarded_stop = [&](const char *why) {
        if (!cur)
            return;
        hang.enter(steady_ms());
        cur->stop(why);
        hang.leave();
    };
    const char *end_why = nullptr;
    while (!stop_ && !end_why)
    {
        int hwdec = 0, synth = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            hwdec = snapshot_.prefs.video_hwdec;
            synth = snapshot_.prefs.video_hwdec_synth;
        }
        std::string target;
        bool failed = false;
        const bool front = g_front;
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            failed = hw_failed_;
            if (policy.allowed(hwdec) && front && !failed)
                target = viewer_.state() != VideoViewer::State::idle ? viewer_.user()
                                                                      : (synth ? VFWD_SYNTH_USER : "");
        }
        if (failed || hang.abandoned())
        {
            end_why = "abandoned";
            break;
        }
        if (target != user)
        {
            log_window(true);
            hand_back(target.empty() ? (front ? "unwatched" : "page-out") : "another stream");
            guarded_stop(!front ? "page-out" : target.empty() ? "unwatched" : "unsubscribed");
            hui::sys::log("[HWDEC] subscribe %s -> %s", user.empty() ? "-" : user.c_str(),
                          target.empty() ? "-" : target.c_str());
            user = target;
            after = 0;
            cur = nullptr;
            if (!user.empty())
            {
                std::unique_ptr<HwStreamSession> &slot = sessions[user];
                if (!slot)
                    slot = std::make_unique<HwStreamSession>(user, *backend, budget, log);
                cur = slot.get();
            }
        }
        if (user.empty())
        {
            usleep(100000);
            continue;
        }
        if (cur->downgraded()) // this stream failed twice earlier: software for it, nothing asked
        {
            usleep(100000);
            continue;
        }
        std::string path = "/api/video_au?user=" + user + "&after=" + std::to_string(after) + "&wait=100";
        if (cur->take_want_key() && steady_ms() - last_key_ask > 500)
        {
            path += "&need_key=1";
            last_key_ask = steady_ms();
        }
        const Reply reply = http(port_, "GET", path, {}, VFWD_HEADER + VFWD_MAX_AU + 4096, 2000);
        ++polls;
        if (reply.status == 204)
        {
            ++empty_polls;
            cur->tick(steady_ms());
        }
        else if (reply.status != 200)
        {
            if (refused++ < 5)
                hui::sys::log("[HWDEC] GET /api/video_au: status %d (%zu bytes)", reply.status, reply.body.size());
            hand_back("core refused the units");
            usleep(reply.status == 409 ? 500000 : 200000);
            continue;
        }
        else
        {
            ++batches;
            bytes += reply.body.size();
            vfwd_reader_reset(&reader);
            const auto *p = reinterpret_cast<const std::uint8_t *>(reply.body.data());
            std::size_t left = reply.body.size();
            while (left && !cur->downgraded())
            {
                std::size_t used = 0;
                vfwd_hdr h{};
                const int rc = vfwd_reader_feed(&reader, p, left, &used, &h);
                if (rc < 0)
                {
                    hui::sys::log("[HWDEC] batch refused: record error %d after seq %llu", rc,
                                  static_cast<unsigned long long>(after));
                    break;
                }
                p += used;
                left -= used;
                if (rc != 1)
                    continue;
                ++records;
                after = h.seq;
                hang.enter(steady_ms());
                cur->feed(h, au.data(), steady_ms(), sink);
                hang.leave();
                if (hang.abandoned()) // the call came back after run_video gave up on it
                    break;
            }
        }
        if (!cur->serving())
            hand_back(cur->last_reason().empty() ? "no hardware picture" : cur->last_reason().c_str());
        policy.note(*cur);
        if (cur->library_dead())
            policy.downgrade("decoder library dead");
        if (policy.downgraded())
            end_why = "downgraded";
        else if (hang.abandoned())
            end_why = "abandoned";
        log_window(false);
    }
    log_window(true);
    if (end_why && !std::strcmp(end_why, "downgraded"))
        give_up(policy.reason().c_str());
    else if (end_why)
        give_up("a decoder call ran 10 s");
    // Every decoder destroyed (a dead library is left alone: nothing more is called in it).
    guarded_stop(stop_ ? "app closing" : "hardware decode ended");
    sessions.clear();
    hui::sys::log("[HWDEC] thread ends");
}

void Client::run_images()
{
    while (!stop_)
    {
        if (ready_)
            guarded("images", [&] { fetch_images(); });
        usleep(50000);
    }
}

void Client::run()
{
    hui::sys::log("[CLIENT] start, core on 127.0.0.1:%d", port_);
    std::int64_t last_state = 0;
    while (!stop_)
    {
        guarded("client", [&] {
            const std::int64_t now = now_ms();
            if (now - last_state >= (core_connection_.fast(steady_ms()) ? 200 : 1000))
            {
                poll_state();
                last_state = now;
            }
            if (ready_)
            {
                // ponytail: 3 s cadence, 1 s after an event; a 304 makes either cheap.
                if (now - last_chat_ms_ >= 3000 || (chat_dirty_ && now - last_chat_ms_ >= 1000))
                    poll_chat();
                if (now - last_mentions_ms_ >= 30000)
                    poll_mentions();
                if (now - last_profile_ms_ >= 600000) // a change made on another client shows within ten minutes
                    poll_profile();
            }
            // Quick while connected (the core's speaking window is ~300 ms, so rings follow it),
            // quick while joining, slower otherwise.
            const std::string &bt = snapshot_.bt.state; // a search or a connect shows soon
            const std::string &ov = snapshot_.overlay_state;
            const std::int64_t voice_every = snapshot_.voice.state == VoiceState::connected ? 250
                                             : snapshot_.voice.active() || bt == "scanning" ||
                                                       bt == "connecting" || snapshot_.overlay_pick.result == "pending" ||
                                                       ov == "starting" || steady_ms() < audio_watch_ms_ ||
                                                       ov == "reloading"                    ? 1000
                                                                                            : 4000;
            if (core_connection_.has_state() && now - last_voice_ms_ >= voice_every)
                poll_voice();
            for (;;)
            {
                Request request;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (queue_.empty())
                        break;
                    request = queue_.front();
                    queue_.pop_front();
                }
                handle(request);
            }
        });
        usleep(core_connection_.fast(steady_ms()) ? 50000 : 250000);
    }
}

void Client::poll_state()
{
    // Client::start runs after main has finished its audio setup. The earlier
    // ensure_core probe must not release the core's deferred TV unmute.
    const Reply reply = http(port_, "GET", "/api/state?audio_ready=1");
    const json state = json::parse(reply.body, nullptr, false);
    const bool quitting = state.is_object() && flag(state, "quitting", false);
    using CoreReply = CoreConnection::Reply;
    const CoreReply kind = core_reply(reply, state);
    // Launch timing: how long the first state took, and why (client thread only).
    static const std::int64_t polling_since = steady_ms();
    static bool handshake_logged = false;
    const auto decision = core_connection_.observe(kind, steady_ms());
    if (decision.accept_state && !handshake_logged)
    {
        handshake_logged = true;
        hui::sys::log("[CLIENT] startup: core handshake %lld ms after the first poll (%s)",
                      static_cast<long long>(steady_ms() - polling_since), sends > 0 ? "core had to be started" : "core already running");
    }
    if (reply.status > 0)
        sends = 0;
    if (kind == CoreReply::responding && !core_connection_.quitting())
    {
        hui::sys::log("[CLIENT] /api/state answered %d", reply.status);
        return;
    }
    // A first connection needs no failure backoff. An established core keeps the
    // three-poll grace period. Neither path launches until connect is refused.
    if (decision.launch)
        start_core();
    std::unique_lock<std::mutex> lock(mutex_);
    if (!decision.accept_state)
    {
        if (!quitting && decision.reconnecting && core_connection_.failures() < 3 &&
            snapshot_.connection != Connection::starting)
            return;
        // No usable state yet means startup. A core this app replaced, or the
        // sign-out, going away is also no drop.
        const bool updating = replaced_core_ && now_ms() - replaced_ms_ < 60000;
        snapshot_.connection = decision.reconnecting && !signing_out_ ? Connection::reconnecting : Connection::starting;
        snapshot_.waiting_title = signing_out_ ? "Signing out…" : updating ? "Updating…" : "";
        snapshot_.status_message = signing_out_ ? "Back to the QR code in a moment."
                                   : updating    ? "Starting the new Dcord core."
                                   : been_ready_ ? "Restarting the Dcord core."
                                                 : "Starting the Dcord core...";
        ready_ = false;
        publish();
        return;
    }
    snapshot_.reinstall_needed = flag(state, "reinstall_needed", false);
    // A missing object is an older core (no update UI). Dev builds never look for an update
    // themselves; the launch check shows only an offer, never a failure.
    Update update;
    if (state.contains("update") && state["update"].is_object())
    {
        const json &u = state["update"];
        update.state = text(u, "state");
        update.version = text(u, "version");
        update.installed = text(u, "installed");
        update.notes = text(u, "notes");
        update.error = text(u, "error");
        update.check_error = text(u, "check_error");
        update.previous = text(u, "previous");
        update.custom = flag(u, "custom", false);
        update.build_id = text(u, "build_id");
        update.done = clamp_num<std::int64_t>(num(u, "done", 0.0), 0);
        update.total = clamp_num<std::int64_t>(num(u, "total", 0.0), 0);
    }
    if (update.state != "available")
        start_error_.clear();
    else if (update.error.empty())
        update.error = start_error_; // the last Update press was refused
    if (!(update == snapshot_.update))
    {
        snapshot_.update = update;
        publish();
    }
    if (!update.state.empty() && !update_checked_)
    {
        update_checked_ = true;
        const std::string &mine = bundled_version();
        // A custom build never asks upstream (docs/CUSTOM-BUILD.md).
        if (!mine.empty() && mine.find("-dev") == std::string::npos && !custom_build().custom)
        {
            Request check;
            check.kind = Request::Kind::update_check;
            queue_.push_back(check); // under the lock; the client thread sends it this round
        }
    }
    const int api = clamp_num(num(state, "api_version", 0.0), 0);
    const bool api_ok = api >= kApiVersionMin && api <= kApiVersionMax;
    // The core outlives the app, so after an update the old one is still running: stop it,
    // and the bundled one starts once it is gone. Not in the middle of a call unless the old
    // core cannot serve this app at all; once per launch, so a mismatched build cannot loop.
    const std::string theirs = text(state, "version");
    // The old one on its way out (Go Live gives the controller back first: up to 30 s).
    if (replaced_core_ && theirs == replaced_version_ && now_ms() - replaced_ms_ < 60000)
    {
        core_connection_.restart();
        snapshot_.connection = Connection::starting;
        snapshot_.waiting_title = "Updating…";
        snapshot_.status_message = "Starting the new Dcord core.";
        ready_ = false;
        publish();
        return;
    }
    const bool other_core = !replaced_core_ && !bundled_version().empty() && theirs != bundled_version();
    if (other_core && api_ok && !voice_known_)
    {
        // Whether a call keeps the old core is not known yet: wait for /api/voice rather than
        // show Home on the old core and pull it away a second later.
        snapshot_.connection = Connection::starting;
        snapshot_.waiting_title = "Updating…";
        snapshot_.status_message = "Starting the new Dcord core.";
        publish();
        return;
    }
    if (other_core && (!api_ok || !snapshot_.voice.active()))
    {
        replaced_core_ = true;
        replaced_version_ = theirs;
        replaced_ms_ = now_ms();
        core_connection_.restart(); // refusal is the cue to start ours at once
        snapshot_.connection = Connection::starting;
        snapshot_.waiting_title = "Updating…";
        snapshot_.status_message = "Starting the new Dcord core.";
        ready_ = false;
        publish();
        lock.unlock();
        hui::sys::log("[CLIENT] the running core is %s, this app bundles %s: replacing it",
                      theirs.empty() ? "an older one" : theirs.c_str(), bundled_version().c_str());
        http(port_, "POST", "/api/quit");
        return;
    }
    if (!api_ok)
    {
        snapshot_.connection = Connection::starting;
        snapshot_.status_message = "This app needs core API " + std::to_string(kApiVersionMin) + "-" +
                                   std::to_string(kApiVersionMax) + ", the running core has " +
                                   std::to_string(api) + ". Update both to the same release.";
        ready_ = false;
        publish();
        return;
    }
    const std::string s = text(state, "state");
    if (s == "stopped") // Discord ended the session for good: say why, not a spinner
    {
        snapshot_.connection = Connection::starting;
        snapshot_.status_message = text(state, "note").empty() ? "Discord closed the session. Quit and start the app again."
                                                                : text(state, "note");
        ready_ = false;
        publish();
        return;
    }
    const Connection before = snapshot_.connection;
    if (signing_out_ && s != "login" && s != "scanned" && s != "browser")
    {
        // The old core still ending its calls; the new one not at the QR yet.
        snapshot_.connection = Connection::starting;
        snapshot_.waiting_title = "Signing out…";
        snapshot_.status_message = "Back to the QR code in a moment.";
        publish();
        return;
    }
    signing_out_ = false;
    snapshot_.waiting_title.clear();
    // Signed in before, signing in now: another console user's turn, or signed out. The
    // last account's servers, chats and DMs go.
    const bool signing_in = s == "login" || s == "scanned" || s == "browser";
    if ((before == Connection::ready && (signing_in || s == "starting")) ||
        (before == Connection::reconnecting && signing_in))
    {
        snapshot_ = Snapshot{};
        events_next_ = -1;
        chat_version_ = -1;
        prefetched_ = false;
        last_voice_ms_ = 0;
        been_ready_ = false;
        open_ = Request{};
        ++account_;
    }
    if (s == "ready")
        snapshot_.connection = Connection::ready;
    else if (s == "login" || s == "scanned" || s == "browser")
        snapshot_.connection = Connection::signing_in;
    else if (been_ready_ && (s == "connecting" || s == "starting"))
        snapshot_.connection = Connection::reconnecting; // after the launch: every drop looks the same
    else if (s == "connecting" && before == Connection::ready)
        snapshot_.connection = Connection::reconnecting;
    else
        snapshot_.connection = Connection::connecting;
    // Account transitions above can replace the entire snapshot.
    snapshot_.reinstall_needed = flag(state, "reinstall_needed", false);
    snapshot_.login_scanned = s == "scanned";
    snapshot_.login_browser = s == "browser";
    if (s == "browser" || s == "ready") browser_error_.clear();
    snapshot_.login_qr = text(state, "qr");
    snapshot_.login_note = browser_error_.empty() ? text(state, "note") : browser_error_;
    snapshot_.login_qr_size = clamp_num(num(state, "qr_size", 0.0), 0);
    snapshot_.status_message.clear();
    snapshot_.reconnect_attempt = clamp_num(num(state, "attempt", 0.0), 0);
    if (snapshot_.connection == Connection::ready)
        been_ready_ = true;
    const bool was_ready = ready_;
    ready_ = snapshot_.connection == Connection::ready;
    if (ready_ && !was_ready)
    {
        last_chat_ms_ = last_mentions_ms_ = 0; // fetch everything now
        chat_version_ = -1;
    }
    publish();
}

void refresh_mentions(Snapshot &s);

void Client::poll_chat()
{
    chat_dirty_ = false; // before asking: an event during the request asks again
    const long long held = chat_version_;
    // The server on screen rides along once: the core asks for its unknown voice members first.
    std::string focus;
    if (focus_pending_ && !focus_guild_.empty())
        focus = "focus=" + focus_guild_ + (focus_want_.empty() ? "" : "&want=" + focus_want_);
    focus_pending_ = false;
    const std::string query = held >= 0 ? "?v=" + std::to_string(held) + (focus.empty() ? "" : "&" + focus)
                                        : (focus.empty() ? std::string() : "?" + focus);
    const Reply reply = http(port_, "GET", "/api/chat" + query, {}, kChatMax);
    last_chat_ms_ = now_ms();
    if (reply.status != 200) // 304: what the snapshot holds is current
        return;
    const json tree = json::parse(reply.body, nullptr, false);
    if (tree.is_discarded() || !tree.is_object())
        return;
    // Built outside the lock (the UI thread takes snapshots under it), from a
    // copy that is cheap because message lists are shared. Only this thread
    // changes the account part; submit() may add pending messages meanwhile.
    Snapshot next;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Another account than the one on screen (a console user switch the state polls
        // missed while the core was away): nothing of the last one may stay.
        const std::string me = tree.contains("me") ? text(tree["me"], "id") : std::string();
        if (!snapshot_.me.id.empty() && me != snapshot_.me.id)
        {
            Snapshot fresh;
            fresh.connection = snapshot_.connection;
            fresh.reinstall_needed = snapshot_.reinstall_needed;
            snapshot_ = std::move(fresh);
            prefetched_ = false;
            events_next_ = -1;
            last_voice_ms_ = 0;
            last_profile_ms_ = 0;
            open_ = Request{};
            ++account_;
        }
        next = snapshot_;
        chat_version_ = clamp_num<long long>(num(tree, "version", -1.0), -1);
    }
    apply_tree(next, tree);
    remember_people(next);
    refresh_mentions(next);
    if (const std::string line = members_.update(next, steady_ms()); !line.empty())
        hui::sys::log("[CLIENT] %s", line.c_str());
    std::lock_guard<std::mutex> lock(mutex_);
    // What the events thread changed meanwhile is newer than the copy: carry it over.
    next.messages = std::move(snapshot_.messages);
    next.notices = std::move(snapshot_.notices);
    next.history_start = std::move(snapshot_.history_start);
    next.load_failed = std::move(snapshot_.load_failed);
    snapshot_ = std::move(next);
    for (auto &[channel, list] : snapshot_.messages) // sends that never heard back
        if (std::any_of(list->begin(), list->end(),
                        [](const Message &m) { return m.pending && now_ms() - m.time_ms > 60000; }))
            for (Message &m : edit_messages(snapshot_, channel))
                if (m.pending && now_ms() - m.time_ms > 60000)
                    m.pending = false, m.failed = true;
    if (!prefetched_)
    {
        // Warm the conversations people open first, so they show at once.
        prefetched_ = true;
        int queued = 0;
        for (const Conversation &c : snapshot_.recent)
            if (queued < 6 && !snapshot_.messages.count(c.channel_id))
            {
                Request r;
                r.kind = Request::Kind::prefetch;
                r.channel_id = c.channel_id;
                queue_.push_back(r);
                ++queued;
            }
    }
    publish();
}

// GET /api/profile: the account's own status, for the self-profile sheet. A core without it: not known.
void Client::poll_profile()
{
    last_profile_ms_ = now_ms();
    const Reply reply = http(port_, "GET", "/api/profile");
    const json r = reply.status == 200 ? json::parse(reply.body, nullptr, false) : json();
    if (!r.is_object() || clamp_num(num(r, "status", 0.0), 0) != 200 || !r.contains("body") || !r["body"].is_object())
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.self_status = text(r["body"], "status");
    snapshot_.self_custom = text(r["body"], "custom_status");
    publish();
}

// GET /api/voice. A core without the route (or not answering) is idle.
void Client::poll_voice()
{
    const Reply reply = http(port_, "GET", "/api/voice");
    last_voice_ms_ = now_ms();
    const json v = reply.status == 200 ? json::parse(reply.body, nullptr, false) : json::object();
    std::lock_guard<std::mutex> lock(mutex_);
    voice_known_ |= reply.status == 200;
    Voice &voice = snapshot_.voice;
    voice = Voice{};
    if (v.is_object())
    {
        voice.state = voice_state_of(text(v, "state"));
        voice.channel_id = text(v, "channel");
        voice.guild_id = text(v, "guild");
        voice.muted = flag(v, "mute", false);
        voice.system_mute = flag(v, "system_mute", false);
        voice.deafened = flag(v, "deaf", false);
        voice.ping_ms = clamp_num(num(v, "ping_ms", 0.0), 0);
        voice.secure = flag(v, "secure", false);
        voice.since_ms = clamp_num<std::int64_t>(num(v, "since_ms", 0.0), 0);
        voice.error = text(v, "error");
        voice.controller = text(v, "controller");
        voice.controller_available = flag(v, "controller_available", false);
        voice.output_tv = text(v, "output") != "controller";
        voice.effective_owner = text(v, "effective_owner");
        AudioRoute *routes[] = {&voice.speaker, &voice.microphone};
        const char *route_names[] = {"speaker", "microphone"};
        for (int i = 0; i < 2; ++i)
            if (v.contains(route_names[i]) && v[route_names[i]].is_object())
            {
                const json &route = v[route_names[i]];
                routes[i]->choice = clamp_num(num(route, "choice", 0.0), 0, 0, 4);
                routes[i]->effective = text(route, "effective");
                routes[i]->fallback = flag(route, "fallback", false);
            }
        voice.usb_scanning = flag(v, "usb_scanning", false);
        if (v.contains("usb_devices") && v["usb_devices"].is_array())
            for (const json &d : v["usb_devices"])
                if (d.is_object())
                    voice.usb_devices.push_back({clamp_num(num(d, "vid", 0.0), 0, 0, 65535),
                                                 clamp_num(num(d, "pid", 0.0), 0, 0, 65535),
                                                 text(d, "name"), flag(d, "play", false), flag(d, "record", false),
                                                 flag(d, "ps5", false), flag(d, "active", false), text(d, "reason"),
                                                 flag(d, "active_out", false), flag(d, "active_in", false)});
        if (v.contains("broadcast") && v["broadcast"].is_object())
        {
            voice.broadcast = text(v["broadcast"], "state");
            voice.broadcast_error = text(v["broadcast"], "error");
            voice.replug = text(v["broadcast"], "controller");
            voice.backend = text(v["broadcast"], "backend");
            voice.paired = flag(v["broadcast"], "paired", false);
            voice.pair_state = text(v["broadcast"], "pair_state");
            voice.pair_error = text(v["broadcast"], "pair_error");
            voice.pair_console = text(v["broadcast"], "pair_console");
            voice.pair_user = text(v["broadcast"], "pair_user");
            voice.pair_since = clamp_num<std::int64_t>(num(v["broadcast"], "pair_since", 0.0), 0);
            voice.rp_use = text(v["broadcast"], "use");
            if (v["broadcast"].contains("users") && v["broadcast"]["users"].is_array())
                for (const json &u : v["broadcast"]["users"])
                    if (u.is_object())
                        voice.rp_users.push_back({text(u, "id"), text(u, "name"), flag(u, "account", false),
                                                  flag(u, "paired", false), flag(u, "on_screen", false),
                                                  text(u, "console"),
                                                  clamp_num<std::int64_t>(num(u, "since", 0.0), 0)});
        }
        // Per-participant playback on this console (core: user_audio.h); absent on older cores.
        voice.user_audio.clear();
        if (v.contains("user_audio") && v["user_audio"].is_object())
            for (const auto &[id, a] : v["user_audio"].items())
                if (a.is_object())
                    voice.user_audio[id] = {clamp_num(num(a, "volume", 100.0), 100, 0, 200), flag(a, "muted", false)};
        if (v.contains("prefs") && v["prefs"].is_object())
        {
            const json &p = v["prefs"];
            Prefs &prefs = snapshot_.prefs;
            prefs.golive_quality = clamp_num(num(p, "golive_quality", 0.0), 0, 0, 3);
            prefs.golive_method = clamp_num(num(p, "golive_method", 0.0), 0, 0, 1);
            prefs.golive_bitrate = clamp_num(num(p, "golive_bitrate", 0.0), 0, 0, 19);
            prefs.mic_gain = clamp_num(num(p, "mic_gain", 5.0), 5, 0, 10);
            prefs.mic_sensitivity = clamp_num(num(p, "mic_sensitivity", 5.0), 5, 0, 10);
            prefs.call_volume = clamp_num(num(p, "call_volume", 5.0), 5, 0, 10);
            prefs.headset_volume = clamp_num(num(p, "headset_volume", 10.0), 10, 0, 10);
            prefs.call_game_audio = clamp_num(num(p, "call_game_audio", 1.0), 1, 0, 2);
            prefs.discord_audio_target = clamp_num(num(p, "discord_audio_target", 0.0), 0, 0, 1);
            prefs.controller_audio = num(p, "controller_audio", 0.0) != 0.0;
            prefs.mute_tv = num(p, "mute_tv", 1.0) != 0.0;
            prefs.speaker = clamp_num(num(p, "speaker", 0.0), 0, 0, 4);
            prefs.microphone = clamp_num(num(p, "microphone", 0.0), 0, 0, 4);
            prefs.usb_headset = clamp_num(num(p, "usb_headset", 0.0), 0, 0, 3);
            prefs.usb_headset_vid = clamp_num(num(p, "usb_headset_vid", 0.0), 0, 0, 65535);
            prefs.usb_headset_pid = clamp_num(num(p, "usb_headset_pid", 0.0), 0, 0, 65535);
            prefs.usb_out_vid = clamp_num(num(p, "usb_out_vid", 0.0), 0, 0, 65535);
            prefs.usb_out_pid = clamp_num(num(p, "usb_out_pid", 0.0), 0, 0, 65535);
            prefs.usb_in_vid = clamp_num(num(p, "usb_in_vid", 0.0), 0, 0, 65535);
            prefs.usb_in_pid = clamp_num(num(p, "usb_in_pid", 0.0), 0, 0, 65535);
            // Call output / Call input devices (src/audio_route.h). Absent (an older core): -1, and
            // discord/call_devices.hpp derives them from speaker/microphone/discord_audio_target.
            // An id this app does not know (a newer core) reads as Automatic, logged once per value.
            const auto device_pref = [&](const char *key, int count, int &last_bad) {
                if (!p.contains(key)) return -1;
                const int v = clamp_num(num(p, key, -1.0), -1, -1, 1 << 20);
                if (v < count) return v;
                if (v != last_bad) hui::sys::log("[CLIENT] unknown %s %d, using Automatic", key, v);
                last_bad = v;
                return 0;
            };
            static int bad_out = -1, bad_in = -1;
            prefs.audio_out_device = device_pref("audio_out_device", AUDIO_OUT_COUNT, bad_out);
            prefs.audio_in_device = device_pref("audio_in_device", AUDIO_IN_COUNT, bad_in);
            prefs.notify_dm = num(p, "notify_dm", 1.0) != 0.0;
            prefs.notify_server = clamp_num(num(p, "notify_server", 1.0), 1, 0, 2);
            prefs.notify_system = num(p, "notify_system", 1.0) != 0.0;
            prefs.notify_live = num(p, "notify_live", 0.0) != 0.0;
            prefs.quiet_hours = clamp_num(num(p, "quiet_hours", 0.0), 0, 0, 4);
            prefs.share_game = num(p, "share_game", 1.0) != 0.0;
            prefs.bt_handsfree = num(p, "bt_handsfree", 0.0) != 0.0;
            prefs.overlay = num(p, "overlay", 1.0) != 0.0;
            prefs.overlay_autoload = num(p, "overlay_autoload", 0.0) != 0.0;
            prefs.video_receive = clamp_num(num(p, "video_receive", 0.0), 0, 0, 1);
            prefs.video_decode = clamp_num(num(p, "video_decode", 0.0), 0, 0, 4);
            prefs.video_mode = clamp_num(num(p, "video_mode", 1.0), 1, 0, 2);
            prefs.video_hwdec = clamp_num(num(p, "video_hwdec", 1.0), 1, 0, 2); // an older core without it: the default
            prefs.video_hwdec_synth = clamp_num(num(p, "video_hwdec_synth", 0.0), 0, 0, 1);
            prefs.video_yuv_shader = clamp_num(num(p, "video_yuv_shader", 0.0), 0, 0, 1);
            yuv_pref_ = prefs.video_yuv_shader;
            prefs.overlay_glance = clamp_num(num(p, "overlay_glance", 1.0), 1, 0, 2);
            prefs.overlay_pill_corner = clamp_num(num(p, "overlay_pill_corner", 1.0), 1, 0, 3);
            prefs.overlay_card_corner = clamp_num(num(p, "overlay_card_corner", 1.0), 1, 0, 3);
            prefs.overlay_pos = clamp_num(num(p, "overlay_pos", 0.0), 0, 0, 5);
            prefs.overlay_open = clamp_num(num(p, "overlay_open", 0.0), 0, 0, 1);
            prefs.overlay_combo = clamp_num(num(p, "overlay_combo", 0.0), 0, 0, 1048575); // 20 bits: Touchpad is 0x40000
            prefs.overlay_hold = clamp_num(num(p, "overlay_hold", 3.0), 3, 0, 12);
        }
        snapshot_.overlay_state =
            v.contains("overlay") && v["overlay"].is_object() ? text(v["overlay"], "state") : std::string();
        snapshot_.overlay_relay = false;
        snapshot_.overlay_pick = {};
        if (v.contains("overlay") && v["overlay"].is_object())
        {
            const json &overlay = v["overlay"];
            snapshot_.overlay_relay = flag(overlay, "relay", false);
            if (overlay.contains("pick") && overlay["pick"].is_object())
            {
                const json &pick = overlay["pick"];
                snapshot_.overlay_pick.seq = clamp_num<std::uint64_t>(num(pick, "seq", 0.0), 0);
                snapshot_.overlay_pick.dir = text(pick, "dir");
                snapshot_.overlay_pick.result = text(pick, "result");
            }
        }
        Bluetooth &bt = snapshot_.bt;
        bt = Bluetooth{};
        if (v.contains("bt") && v["bt"].is_object())
        {
            const json &b = v["bt"];
            bt.enabled = flag(b, "enabled", false);
            bt.on = flag(b, "on", false);
            bt.state = text(b, "state");
            bt.message = text(b, "message");
            bt.adapter = text(b, "adapter");
            if (b.contains("headset") && b["headset"].is_object())
            {
                const json &h = b["headset"];
                bt.name = text(h, "name");
                bt.addr = text(h, "addr");
                bt.route = text(h, "route");
                bt.mic = text(h, "mic");
                bt.airpods = flag(h, "airpods", false);
                bt.delay_ms = clamp_num(num(h, "headset_delay_ms", -1.0), -1);
            }
            if (b.contains("devices") && b["devices"].is_array())
                for (const json &d : b["devices"])
                    if (d.is_object())
                        bt.devices.push_back({text(d, "addr"), text(d, "name"), flag(d, "paired", false)});
        }
        if (v.contains("speaking") && v["speaking"].is_array())
            for (const json &id : v["speaking"])
                if (id.is_string())
                    voice.speaking.insert(id.get<std::string>());
        // Video (src/voice.c voice_state_json "video"): cameras on, and who is being decoded.
        if (v.contains("video") && v["video"].is_array())
            for (const json &p : v["video"])
                if (p.is_object() && !text(p, "user_id").empty())
                {
                    if (flag(p, "camera", false))
                        voice.cameras.insert(text(p, "user_id"));
                    if (flag(p, "decoding", false))
                        voice.decoding.insert(text(p, "user_id"));
                    if (flag(p, "screen", false))
                        voice.screens.insert(text(p, "user_id"));
                    if (p.contains("quality_tier") && p["quality_tier"].is_number())
                        voice.quality_tier[text(p, "user_id")] = clamp_num(num(p, "quality_tier", 0.0), 0, 0, 3);
                }
    }
    // The call timer: from when this app first saw the connection up (not the core's clock).
    // A failed poll is no news: the clock keeps what it had.
    if (reply.status == 200)
        voice_since_ = call_clock_.observe(voice, steady_ms());
    voice.connected_steady_ms = voice.state == VoiceState::connected ? voice_since_ : 0;
    resolve_voice(snapshot_);
    publish();
}

void Client::run_events()
{
    while (!stop_)
    {
        bool ok = false;
        guarded("events", [&] { ok = ready_ && poll_events(); });
        if (!ok)
            usleep(250000); // not signed in, or the core is away: try again shortly
    }
}

// One long poll: the core answers when an event lands, or after a few seconds.
bool Client::poll_events()
{
    const std::string wait = events_next_ < 0 ? "0" : "6"; // under the 8 s socket timeout
    const unsigned account = account_; // a batch asked for by the last account is not this one's
    const Reply reply =
        http(port_, "GET", "/api/events?since=" + std::to_string(std::max(0L, events_next_.load())) + "&wait=" + wait);
    if (reply.status != 200)
        return false;
    const json e = json::parse(reply.body, nullptr, false);
    if (e.is_discarded())
        return true;
    if (account != account_) // the account was reset while this poll waited
        return true;
    const long next = clamp_num<long>(num(e, "next", 0.0), 0);
    if (events_next_ < 0) // first contact: start from now, history comes from /api/messages
    {
        events_next_ = next;
        return true;
    }
    // Events were missed (the app sat suspended in a game past the core's ring), or a new
    // core counts from 0 again: every loaded history may lack messages. Load them afresh.
    if (flag(e, "gap", false) || next < events_next_)
    {
        events_next_ = next;
        std::lock_guard<std::mutex> lock(mutex_);
        hui::sys::log("[CLIENT] events missed: reloading the chats");
        snapshot_.messages.clear();
        snapshot_.history_start.clear();
        snapshot_.load_failed.clear();
        last_chat_ms_ = 0;
        if (!open_.channel_id.empty())
        {
            Request reload = open_; // no read receipt: the chat may no longer be on screen
            reload.kind = Request::Kind::prefetch;
            queue_.push_back(reload);
        }
        publish();
        return true;
    }
    events_next_ = next;
    if (!e.contains("events") || e["events"].empty())
        return true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (account != account_)
        return true;
    for (const json &ev : e["events"])
    {
        const std::string type = text(ev, "t");
        const std::string channel = text(ev, "channel_id");
        if (type == "CALL") // a DM call changed: its calls come with the tree
        {
            chat_dirty_ = true;
            continue;
        }
        if (type == "MEMBERS") // names and faces for people in voice: refresh the tree now
        {
            chat_dirty_ = true;
            last_chat_ms_ = 0;
            continue;
        }
        if (type == "MESSAGE_CREATE")
        {
            // The core says what a message is worth (Discord's mutes and levels, then the
            // settings): a notice, open channel or not. Not while the app is out of sight
            // (the PS5's alert shows it), nor one older than a few seconds (a backlog).
            const Message m = message_from(ev, snapshot_.me.id);
            const std::string guild = text(ev, "guild_id");
            const int kind = clamp_num(num(ev, "notify", 0.0), 0);
            // Fresh = within 15 s of the newest message seen, measured past the console's clock
            // offset: a raw age check dropped every banner on a console 27 s ahead (2026-11-29).
            bool fresh = true;
            if (m.time_ms)
            {
                const std::int64_t age = now_ms() - m.time_ms;
                clock_skew_ms_ = std::min(clock_skew_ms_, age);
                fresh = age - clock_skew_ms_ < 15000;
            }
            if (kind > 0 && g_front && fresh) // else the PS5 alert
            {
                Notice n;
                n.seq = ++notice_seq_;
                n.guild_id = guild;
                n.channel_id = channel;
                n.kind = kind;
                n.for_me = kind >= 2;
                n.quiet = flag(ev, "quiet", false);
                n.author = ev.contains("author") && ev["author"].is_object() ? user_from(ev["author"]) : User{};
                n.title = n.author.name;
                for (const Guild &g : snapshot_.guilds)
                    if (g.id == guild)
                    {
                        n.place = g.name;
                        for (const Channel &c : g.channels)
                            if (c.id == channel)
                                n.place += " · #" + c.name;
                    }
                n.text = !m.content.empty()       ? plain_text(m)
                         : !m.stickers.empty()    ? "sent a sticker: " + m.stickers.front().name
                         : !m.attachments.empty() ? "sent an attachment"
                                                  : plain_text(m);
                snapshot_.notices.push_back(std::move(n));
                if (snapshot_.notices.size() > 8)
                    snapshot_.notices.erase(snapshot_.notices.begin());
            }
        }
        if (snapshot_.messages.find(channel) == snapshot_.messages.end())
        {
            chat_dirty_ = true; // not open: its history loads when it is; refresh unread counts soon
            continue;
        }
        std::vector<Message> &ms = edit_messages(snapshot_, channel);
        if (type == "MESSAGE_CREATE")
        {
            Message m = message_from(ev, snapshot_.me.id);
            // Our own echo replaces its pending copy: by nonce, else by text. By nonce also one
            // marked failed after a minute without an answer: it went out late.
            const std::string nonce = text(ev, "nonce");
            auto pending = std::find_if(ms.begin(), ms.end(), [&](const Message &p) {
                return ((p.pending || p.failed) && !nonce.empty() && p.nonce == nonce) ||
                       (p.pending && p.author_id == m.author_id && p.content == m.content);
            });
            if (pending != ms.end())
                *pending = m;
            else if (std::none_of(ms.begin(), ms.end(), [&](const Message &x) { return x.id == m.id; }))
                ms.push_back(m);
        }
        else if (type == "MESSAGE_UPDATE")
        {
            for (Message &m : ms)
                if (m.id == text(ev, "id"))
                    apply_message_update(m, ev);
        }
        else if (type == "MESSAGE_DELETE")
        {
            ms.erase(std::remove_if(ms.begin(), ms.end(), [&](const Message &m) { return m.id == text(ev, "id"); }),
                     ms.end());
        }
        else if (type == "MESSAGE_REACTION_ADD" || type == "MESSAGE_REACTION_REMOVE")
        {
            const bool add = type == "MESSAGE_REACTION_ADD";
            const json emoji = ev.contains("emoji") && ev["emoji"].is_object() ? ev["emoji"] : json::object();
            const std::string emoji_id = text(emoji, "id");
            const std::string name = emoji_id.empty() ? text(emoji, "name") : ":" + text(emoji, "name") + ":";
            const bool mine = text(ev, "user_id") == snapshot_.me.id;
            for (Message &m : ms)
            {
                if (m.id != text(ev, "message_id"))
                    continue;
                auto r = std::find_if(m.reactions.begin(), m.reactions.end(),
                                      [&](const Reaction &x) { return x.emoji == name; });
                if (add && r == m.reactions.end())
                    r = m.reactions.insert(m.reactions.end(), Reaction{name, emoji_id, 0, false});
                if (r == m.reactions.end())
                    continue;
                r->count += add ? 1 : -1;
                if (mine)
                    r->me = add;
                if (r->count <= 0)
                    m.reactions.erase(r);
            }
        }
    }
    publish();
    return true;
}

// Inbox entries are unread while their channel still counts mentions of us;
// the Mentions badge counts those, so it matches the page.
void refresh_mentions(Snapshot &s)
{
    s.mention_count = 0;
    for (Mention &mention : s.mentions)
    {
        mention.unread = false;
        for (const Guild &g : s.guilds)
            for (const Channel &c : g.channels)
                if (c.id == mention.channel_id)
                    mention.unread = c.unread > 0;
        s.mention_count += mention.unread ? 1 : 0;
    }
}

void Client::poll_mentions()
{
    const Reply reply = http(port_, "GET", "/api/mentions");
    last_mentions_ms_ = now_ms();
    if (reply.status != 200)
        return;
    const json r = json::parse(reply.body, nullptr, false);
    if (r.is_discarded() || !r.contains("body") || !r["body"].is_array())
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.mentions.clear();
    for (const json &m : r["body"])
    {
        Mention mention;
        mention.message_id = text(m, "id");
        mention.channel_id = text(m, "channel_id");
        mention.content = readable(text(m, "content"), m);
        mention.time_ms = snowflake_ms(mention.message_id);
        if (m.contains("author") && m["author"].is_object())
        {
            mention.author_id = text(m["author"], "id");
            mention.author = user_from(m["author"]);
        }
        std::string where;
        for (const Guild &g : snapshot_.guilds)
            for (const Channel &c : g.channels)
                if (c.id == mention.channel_id)
                {
                    where = "@you in #" + c.name + " · " + g.name;
                    mention.unread = c.unread > 0;
                }
        mention.context = where.empty() ? std::string("@you") : where;
        snapshot_.mentions.push_back(mention);
    }
    refresh_mentions(snapshot_);
    publish();
}

void Client::handle(const Request &request)
{
    // A custom build: nothing upstream is asked for, staged or swapped in, whatever the
    // core or a stale screen asks (docs/CUSTOM-BUILD.md).
    if (custom_build().custom &&
        (request.kind == Request::Kind::update_check || request.kind == Request::Kind::update_start ||
         request.kind == Request::Kind::update_apply || request.kind == Request::Kind::update_restore))
    {
        hui::sys::log("[CLIENT] custom build %s: update request not sent (upstream updates disabled)",
                      custom_build().id.c_str());
        return;
    }
    switch (request.kind)
    {
    case Request::Kind::browser_login:
    case Request::Kind::browser_cancel: {
        browser_error_.clear();
        const bool cancel = request.kind == Request::Kind::browser_cancel;
        const Reply reply = http(port_, "POST", cancel ? "/api/browser-cancel" : "/api/browser-login", "{}");
        if (reply.status == 409)
            browser_error_ = "Browser login is not available right now. Try again in a moment.";
        else if (reply.status != 200 && reply.status != 202)
            browser_error_ = cancel ? "Could not cancel browser login. Try again."
                                    : "Could not start browser login. Check elfldr, then try again.";
        poll_state();
        break;
    }
    case Request::Kind::load_sticker_packs: {
        const Reply reply = http(port_, "GET", "/api/sticker-packs");
        const json r = json::parse(reply.body, nullptr, false);
        std::vector<StickerPack> packs;
        if (reply.status == 200 && !r.is_discarded() && r.contains("packs") && r["packs"].is_array())
            for (const json &p : r["packs"])
            {
                StickerPack pack{text(p, "id"), text(p, "name"), {}};
                if (p.contains("stickers") && p["stickers"].is_array())
                    for (const json &st : p["stickers"])
                        pack.stickers.push_back({text(st, "id"), text(st, "name"),
                                                 clamp_num(num(st, "format_type", 1.0), 1)});
                if (!pack.stickers.empty())
                    packs.push_back(std::move(pack));
            }
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.sticker_packs = std::move(packs);
        publish();
        break;
    }
    case Request::Kind::open_channel:
    case Request::Kind::prefetch:
    case Request::Kind::load_older: {
        std::string path = "/api/messages?channel=" + request.channel_id;
        if (!request.guild_id.empty())
            path += "&guild=" + request.guild_id;
        std::string oldest;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = snapshot_.messages.find(request.channel_id);
            if (request.kind == Request::Kind::load_older && it != snapshot_.messages.end() && !it->second->empty())
                oldest = it->second->front().id;
        }
        if (request.kind == Request::Kind::load_older)
        {
            if (oldest.empty())
                return;
            path += "&before=" + oldest;
        }
        if (request.kind == Request::Kind::open_channel)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = request; // the chat on screen, reloaded when events were missed
        }
        const Reply reply = http(port_, "GET", path);
        const json r = json::parse(reply.body, nullptr, false);
        if (reply.status != 200 || r.is_discarded() || !r.contains("body") || !r["body"].is_array())
        {
            const int discord_status = r.is_discarded() ? 0 : clamp_num(num(r, "status", 0.0), 0);
            hui::sys::log("[CLIENT] history for %s failed (%d/%d)", request.channel_id.c_str(), reply.status,
                          discord_status);
            std::lock_guard<std::mutex> lock(mutex_);
            if (discord_status == 403)
                snapshot_.no_access.insert(request.channel_id);
            else if (request.kind == Request::Kind::open_channel)
                snapshot_.load_failed.insert(request.channel_id);
            publish();
            return;
        }
        std::vector<Message> page;
        std::string me;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            me = snapshot_.me.id;
        }
        for (const json &m : r["body"]) // newest first from Discord
            page.push_back(message_from(m, me));
        std::reverse(page.begin(), page.end());
        std::string newest = page.empty() ? std::string() : page.back().id;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.load_failed.erase(request.channel_id);
            if (page.size() < 50) // Discord's page size: a short page reached the start
                snapshot_.history_start.insert(request.channel_id);
            std::vector<Message> &ms = edit_messages(snapshot_, request.channel_id);
            if (request.kind == Request::Kind::load_older)
                ms.insert(ms.begin(), page.begin(), page.end());
            else
            {
                // What arrived while the page was on its way (newer than its newest), and our
                // own sends still pending, stay after it.
                std::vector<Message> later;
                for (const Message &m : ms)
                    if (m.pending || newer_id(m.id, newest))
                        later.push_back(m);
                ms = std::move(page);
                ms.insert(ms.end(), later.begin(), later.end());
            }
            publish();
        }
        // Opening a channel reads it.
        if (request.kind == Request::Kind::open_channel && !newest.empty())
            http(port_, "POST", "/api/ack", json{{"channel", request.channel_id}, {"message", newest}}.dump());
        break;
    }
    case Request::Kind::send: {
        json body{{"channel", request.channel_id}, {"content", request.content}, {"nonce", request.nonce}};
        if (!request.reply_to.empty())
            body["reply_to"] = request.reply_to;
        if (!request.sticker_id.empty())
            body["sticker"] = request.sticker_id;
        const Reply reply = http(port_, "POST", "/api/send", body.dump());
        const json r = json::parse(reply.body, nullptr, false);
        const int discord_status = r.is_discarded() ? 0 : clamp_num(num(r, "status", 0.0), 0);
        // No answer in time (the core may be waiting out a rate limit): it may still go out,
        // and its echo replaces the row. Only a refusal is "not sent" now; a row that never
        // hears back is, after a minute (poll_chat).
        if (reply.status <= 0)
            hui::sys::log("[CLIENT] send to %s: no answer yet, waiting for the echo", request.channel_id.c_str());
        else if (reply.status != 200 || discord_status < 200 || discord_status >= 300)
        {
            hui::sys::log("[CLIENT] send to %s failed (%d/%d)", request.channel_id.c_str(), reply.status,
                          discord_status);
            std::lock_guard<std::mutex> lock(mutex_);
            for (Message &m : edit_messages(snapshot_, request.channel_id))
                if (m.pending && m.nonce == request.nonce)
                {
                    m.pending = false;
                    m.failed = true;
                }
            publish();
        }
        break;
    }
    case Request::Kind::react: {
        json body{{"channel", request.channel_id}, {"message", request.message_id}, {"emoji", request.emoji},
                  {"remove", request.remove}};
        const Reply reply = http(port_, "POST", "/api/react", body.dump());
        if (reply.status != 200)
            hui::sys::log("[CLIENT] react failed (%d)", reply.status);
        break;
    }
    case Request::Kind::edit:
    case Request::Kind::remove: {
        if (request.message_id.rfind("pending-", 0) == 0) // never reached Discord: ours alone
        {
            if (request.kind == Request::Kind::remove)
            {
                std::lock_guard<std::mutex> lock(mutex_);
                std::vector<Message> &ms = edit_messages(snapshot_, request.channel_id);
                ms.erase(std::remove_if(ms.begin(), ms.end(),
                                        [&](const Message &m) { return m.id == request.message_id; }),
                         ms.end());
                publish();
            }
            break;
        }
        json body{{"channel", request.channel_id}, {"message", request.message_id}};
        if (request.kind == Request::Kind::edit)
            body["content"] = request.content;
        const Reply reply = http(port_, "POST", request.kind == Request::Kind::edit ? "/api/edit" : "/api/delete",
                                 body.dump());
        const json r = json::parse(reply.body, nullptr, false);
        const int discord_status = r.is_discarded() ? 0 : clamp_num(num(r, "status", 0.0), 0);
        if (reply.status != 200 || discord_status < 200 || discord_status >= 300)
            hui::sys::log("[CLIENT] %s failed (%d/%d)", request.kind == Request::Kind::edit ? "edit" : "delete",
                          reply.status, discord_status);
        break; // the gateway's MESSAGE_UPDATE / MESSAGE_DELETE changes the list
    }
    case Request::Kind::voice_join:
    case Request::Kind::voice_call:
    case Request::Kind::voice_answer:
    case Request::Kind::voice_decline:
    case Request::Kind::voice_leave:
    case Request::Kind::voice_set:
    case Request::Kind::voice_output:
    case Request::Kind::voice_broadcast: {
        const char *path = "/api/voice/leave";
        json body = json::object();
        switch (request.kind)
        {
        case Request::Kind::voice_join:
            path = "/api/voice/join";
            body = {{"guild", request.guild_id}, {"channel", request.channel_id}};
            break;
        case Request::Kind::voice_call:
        case Request::Kind::voice_answer:
        case Request::Kind::voice_decline:
            path = request.kind == Request::Kind::voice_call     ? "/api/voice/call"
                   : request.kind == Request::Kind::voice_answer ? "/api/voice/answer"
                                                                 : "/api/voice/decline";
            body = {{"channel", request.channel_id}};
            break;
        case Request::Kind::voice_set:
            path = "/api/voice/set";
            body = {{"mute", request.mute}, {"deaf", request.deaf}};
            break;
        case Request::Kind::voice_output:
            path = "/api/voice/output";
            body = {{"tv", request.tv}};
            break;
        case Request::Kind::voice_broadcast:
            path = "/api/voice/broadcast";
            body = {{"on", request.on}};
            break;
        default:
            break;
        }
        const Reply reply = http(port_, "POST", path, body.dump());
        if (reply.status != 202)
            hui::sys::log("[CLIENT] %s answered %d", path, reply.status);
        last_voice_ms_ = 0; // the new state comes on the next poll
        break;
    }
    case Request::Kind::remoteplay_pair:
    case Request::Kind::remoteplay_unpair:
    case Request::Kind::remoteplay_use: {
        const char *path = request.kind == Request::Kind::remoteplay_pair     ? "/api/remoteplay/pair"
                           : request.kind == Request::Kind::remoteplay_unpair ? "/api/remoteplay/unpair"
                                                                              : "/api/remoteplay/use";
        json body = {{"user", request.user_id}};
        if (request.kind == Request::Kind::remoteplay_pair)
            body["pin"] = request.content;
        const Reply reply = http(port_, "POST", path, body.dump());
        if (reply.status != 202)
            hui::sys::log("[CLIENT] %s answered %d", path, reply.status);
        last_voice_ms_ = 0; // the pairing state comes on the next poll
        break;
    }
    case Request::Kind::relay_pick: {
        const Reply reply = http(port_, "POST", "/api/voice/relay_pick", json{{"dir", request.content}}.dump());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++snapshot_.relay_pick_reply;
            snapshot_.relay_pick_error = reply.status == 202 ? "" : "Couldn’t load the overlay. Try again.";
            publish();
        }
        last_voice_ms_ = 0;
        break;
    }
    case Request::Kind::overlay_reload: {
        const Reply reply = http(port_, "POST", "/api/overlay/reload");
        if (reply.status != 202)
            hui::sys::log("[CLIENT] /api/overlay/reload answered %d", reply.status);
        last_voice_ms_ = 0;
        break;
    }
    case Request::Kind::bt: {
        const std::string path = "/api/bt/" + request.content;
        const json body = request.content == "power" ? json{{"on", request.on}} : json{{"addr", request.user_id}};
        const Reply reply = http(port_, "POST", path.c_str(), body.dump());
        if (reply.status != 202)
            hui::sys::log("[CLIENT] %s answered %d", path.c_str(), reply.status);
        last_voice_ms_ = 0;
        break;
    }
    case Request::Kind::set_pref: {
        {
            std::lock_guard<std::mutex> lock(mutex_); // shown at once, not at the next poll
            snapshot_.prefs.set(request.content, request.value);
            publish();
        }
        const Reply reply = http(port_, "POST", "/api/prefs", json{{request.content, request.value}}.dump());
        if (reply.status != 202)
            hui::sys::log("[CLIENT] /api/prefs answered %d", reply.status);
        last_voice_ms_ = 0;
        break;
    }
    case Request::Kind::voice_user: {
        // One participant, on this console only: shown at once, then the core mixes them so.
        const UserAudio audio{std::clamp(request.value, 0, 200), request.mute};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (audio == UserAudio{})
                snapshot_.voice.user_audio.erase(request.user_id);
            else
                snapshot_.voice.user_audio[request.user_id] = audio;
            publish();
        }
        const Reply reply = http(port_, "POST", "/api/voice/user",
                                 json{{"user", request.user_id}, {"volume", audio.volume}, {"muted", audio.muted}}.dump());
        if (reply.status != 202)
            hui::sys::log("[CLIENT] /api/voice/user answered %d", reply.status);
        last_voice_ms_ = 0;
        break;
    }
    case Request::Kind::video_watch: // taken by submit (watch_video), never queued
    case Request::Kind::audio_scan: {
        // Only the USB scan (src/usb_scan.h): no audio port is opened or closed for it.
        audio_scan_queued_ = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.voice.usb_scanning = true; // until the next /api/voice, which is due at once
            publish();
        }
        const Reply reply = http(port_, "POST", "/api/voice/usb_scan", "{}");
        if (reply.status != 202 && reply.status != 200)
            hui::sys::log("[CLIENT] /api/voice/usb_scan answered %d", reply.status);
        last_voice_ms_ = 0;
        break;
    }
    case Request::Kind::audio_watch:       // taken by submit
    case Request::Kind::mic_test:          // the app's own microphone (main.cpp): never for the core
    case Request::Kind::voice_note_start:  // the mic is the app's (main.cpp): nothing for the core
    case Request::Kind::voice_note_cancel:
        break;
    case Request::Kind::voice_note_send: {
        // The recording to the core in pieces (its requests hold 16 KB at most), then sent:
        // the core encodes Ogg Opus and does Discord's three-step upload (web.c).
        auto status = [&](const std::string &text) {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.note_status = text;
            publish();
        };
        if (!request.pcm || request.pcm->empty())
        {
            status("Nothing was recorded. Check the controller's mic.");
            break;
        }
        status("Sending voice message…");
        const std::vector<std::int16_t> &pcm = *request.pcm;
        constexpr std::size_t kPiece = 6000; // samples: 12000 bytes a request
        bool ok = true;
        for (std::size_t at = 0, seq = 0; ok && at < pcm.size(); at += kPiece, ++seq)
        {
            const std::size_t n = std::min(kPiece, pcm.size() - at);
            const std::string body(reinterpret_cast<const char *>(pcm.data() + at), n * 2);
            const Reply r = http(port_, "POST",
                                 "/api/voice_note/chunk?channel=" + request.channel_id + "&seq=" + std::to_string(seq),
                                 body);
            ok = r.status == 200;
            if (!ok)
                hui::sys::log("[CLIENT] /api/voice_note/chunk answered %d", r.status);
        }
        const Reply reply = ok ? http(port_, "POST", "/api/voice_note/send",
                                      json{{"channel", request.channel_id}}.dump(), kReplyMax, 60000)
                               : Reply{};
        const json r = json::parse(reply.body, nullptr, false);
        const int discord = !r.is_discarded() && r.is_object() ? clamp_num(num(r, "status", 0.0), 0) : 0;
        if (reply.status == 200 && discord >= 200 && discord < 300)
            status("Voice message sent");
        else
        {
            const std::string why = !r.is_discarded() && r.is_object() && r.contains("body") && r["body"].is_object()
                                        ? text(r["body"], "message")
                                        : std::string();
            status("Voice message not sent" + (why.empty() ? std::string() : ": " + why));
            hui::sys::log("[CLIENT] voice message: core %d, Discord %d", reply.status, discord);
        }
        chat_dirty_ = true;
        break;
    }
    case Request::Kind::voice_note_play: {
        std::string query;
        for (const unsigned char c : request.content)
        {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
                query += static_cast<char>(c);
            else
            {
                char hex[4];
                std::snprintf(hex, sizeof hex, "%%%02X", c);
                query += hex;
            }
        }
        Audio audio;
        audio.url = request.content;
        if (!request.on) // on: stop it instead
        {
            const Reply reply = http(port_, "GET", "/api/voice_note/pcm?url=" + query, {}, kChatMax, 30000);
            if (reply.status == 200 && reply.body.size() >= 2)
            {
                audio.pcm.resize(reply.body.size() / 2);
                std::memcpy(audio.pcm.data(), reply.body.data(), audio.pcm.size() * 2);
            }
            else
                hui::sys::log("[CLIENT] /api/voice_note/pcm answered %d", reply.status);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        audio_.push_back(std::move(audio));
        break;
    }
    case Request::Kind::focus_guild:
        if (request.guild_id != focus_guild_)
        {
            focus_guild_ = request.guild_id;
            focus_pending_ = !focus_guild_.empty();
            members_.focus(focus_guild_, steady_ms());
            last_chat_ms_ = 0; // ask now: its people resolve while the user looks
        }
        if (request.content != focus_want_) // who of it is in view (screens/hub_view.hpp MemberAsk)
        {
            focus_want_ = request.content;
            focus_pending_ = !focus_guild_.empty();
            if (focus_pending_)
                last_chat_ms_ = 0;
        }
        break;
    case Request::Kind::add_friend: {
        {
            std::lock_guard<std::mutex> lock(mutex_); // "Request sent" at once
            snapshot_.requests_out.insert(request.user_id);
            snapshot_.friend_error.clear();
            publish();
        }
        const Reply reply = http(port_, "POST", "/api/friend", json{{"user", request.user_id}}.dump());
        const json r = json::parse(reply.body, nullptr, false);
        const int status = !r.is_discarded() && r.is_object() ? clamp_num(num(r, "status", 0.0), 0) : 0;
        if (reply.status != 200 || status < 200 || status > 299)
        {
            // Discord refused (a captcha, their privacy settings, already friends): say so.
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.requests_out.erase(request.user_id);
            const std::string why = !r.is_discarded() && r.contains("body") && r["body"].is_object()
                                        ? text(r["body"], "message") : std::string();
            snapshot_.friend_error = why.empty() ? "Discord did not send the friend request." : why;
            publish();
            hui::sys::log("[CLIENT] /api/friend answered %d/%d", reply.status, status);
        }
        last_chat_ms_ = 0;
        break;
    }
    case Request::Kind::friend_remove: { // Ignore theirs / Cancel ours (Home's Friend requests)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.friend_error.clear();
            publish();
        }
        const Reply reply =
            http(port_, "POST", "/api/friend", json{{"user", request.user_id}, {"remove", true}}.dump());
        const json r = json::parse(reply.body, nullptr, false);
        const int status = !r.is_discarded() && r.is_object() ? clamp_num(num(r, "status", 0.0), 0) : 0;
        if (reply.status != 200 || status < 200 || status > 299)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::string why = !r.is_discarded() && r.contains("body") && r["body"].is_object()
                                        ? text(r["body"], "message") : std::string();
            snapshot_.friend_error = why.empty() ? "Discord did not remove the request." : why;
            publish();
            hui::sys::log("[CLIENT] /api/friend remove answered %d/%d", reply.status, status);
        }
        last_chat_ms_ = 0;
        break;
    }
    case Request::Kind::mod_member: { // screens/mod_sheet.hpp
        json body{{"guild", request.guild_id}, {"user", request.user_id}, {"action", request.content}};
        if (request.content == "mute" || request.content == "deafen")
            body["on"] = request.on;
        if (request.content == "move")
            body["channel"] = request.channel_id;
        const Reply reply = http(port_, "POST", "/api/mod", body.dump());
        const json r = json::parse(reply.body, nullptr, false);
        const int status = !r.is_discarded() && r.is_object() ? clamp_num(num(r, "status", 0.0), 0) : 0;
        const bool ok = reply.status == 200 && status >= 200 && status <= 299;
        const std::string why = !r.is_discarded() && r.is_object() && r.contains("body") && r["body"].is_object()
                                    ? text(r["body"], "message") : std::string();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++snapshot_.mod_result.seq;
            snapshot_.mod_result.ok = ok;
            snapshot_.mod_result.message = ok ? std::string()
                                           : !why.empty() ? why
                                           : reply.status == 404 ? std::string("This core has no moderator actions.")
                                                                 : std::string("Discord refused it.");
            publish();
        }
        hui::sys::log("[CLIENT] /api/mod %s answered %d/%d", request.content.c_str(), reply.status, status);
        last_chat_ms_ = 0;
        break;
    }
    case Request::Kind::profile_set: { // Settings > Account (discord/profile_settings.hpp)
        json body;
        if (request.key == "global_name")
            body["global_name"] = request.content;
        else if (request.key == "status")
            body["status"] = request.content;
        else if (request.key == "custom_status")
            body["custom_status"] = request.content;
        else
            break;
        const Reply reply = http(port_, "POST", "/api/profile", body.dump());
        const json r = json::parse(reply.body, nullptr, false);
        const int status = !r.is_discarded() && r.is_object() ? clamp_num(num(r, "status", 0.0), 0) : 0;
        const bool ok = reply.status == 200 && status >= 200 && status <= 299;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ok) // shown at once; the gateway's own update follows
            {
                if (request.key == "global_name" && !request.content.empty())
                    snapshot_.me.name = request.content;
                else if (request.key == "custom_status")
                    snapshot_.me.custom_status = snapshot_.self_custom = request.content;
                else if (request.key == "status")
                {
                    snapshot_.self_status = request.content;
                    snapshot_.me.presence = request.content == "idle"        ? Presence::idle
                                            : request.content == "dnd"       ? Presence::dnd
                                            : request.content == "invisible" ? Presence::offline
                                                                             : Presence::online;
                }
                snapshot_.profile_error.clear();
            }
            else
            {
                const std::string why = !r.is_discarded() && r.is_object() && r.contains("body") && r["body"].is_object()
                                            ? text(r["body"], "message") : std::string();
                snapshot_.profile_error = why.empty() ? "Discord did not save it." : why;
            }
            publish();
        }
        hui::sys::log("[CLIENT] /api/profile %s answered %d/%d", request.key.c_str(), reply.status, status);
        last_chat_ms_ = 0;
        break;
    }
    case Request::Kind::video_tiles: // taken by submit, never queued
        break;
    case Request::Kind::reconnect:
        hui::sys::log("[CLIENT] /api/reconnect answered %d", http(port_, "POST", "/api/reconnect").status);
        break;
    case Request::Kind::quit: // the core stops (Go Live and the call first), then the app closes
        hui::sys::log("[CLIENT] /api/quit answered %d", http(port_, "POST", "/api/quit").status);
        quit_ = true;
        break;
    case Request::Kind::update_check: {
        const Reply reply = http(port_, "POST", "/api/update/check", request.on ? "{\"force\":true}" : "");
        hui::sys::log("[CLIENT] /api/update/check answered %d", reply.status);
        break;
    }
    case Request::Kind::update_start: {
        const Reply reply = http(port_, "POST", "/api/update/start");
        hui::sys::log("[CLIENT] /api/update/start answered %d", reply.status);
        if (reply.status != 202) // in a call, low space...: the offer shows why
        {
            const json r = json::parse(reply.body, nullptr, false);
            start_error_ = r.is_object() && !text(r, "error").empty() ? text(r, "error") : "The update did not start.";
        }
        break;
    }
    case Request::Kind::update_apply: // the app must go for the core to swap its files
    case Request::Kind::update_restore: {
        const char *path = request.kind == Request::Kind::update_apply ? "/api/update/apply" : "/api/update/restore";
        const int status = http(port_, "POST", path).status;
        hui::sys::log("[CLIENT] %s answered %d", path, status);
        quit_ = status == 200;
        break;
    }
    case Request::Kind::sign_out: {
        // The core ends the session with Discord, forgets it and quits; poll_state starts
        // it again, at the QR code.
        const Reply reply = http(port_, "POST", "/api/signout");
        hui::sys::log("[CLIENT] /api/signout answered %d", reply.status);
        std::lock_guard<std::mutex> lock(mutex_);
        if (reply.status != 200)
        {
            snapshot_.sign_out_error = "Could not reach Discord to sign out. You are still signed in; try again.";
            publish();
            break;
        }
        const bool reinstall = snapshot_.reinstall_needed;
        snapshot_ = Snapshot{};
        snapshot_.reinstall_needed = reinstall;
        snapshot_.waiting_title = "Signing out…";
        snapshot_.status_message = "Back to the QR code in a moment.";
        ready_ = false;
        been_ready_ = false; // the core going away is the sign-out, not a drop
        signing_out_ = true;
        core_connection_.restart();
        events_next_ = -1; // the new core counts its events from the start
        chat_version_ = -1;
        publish();
        break;
    }
    case Request::Kind::open_dm: {
        const Reply reply = http(port_, "POST", "/api/dm", json{{"user", request.user_id}}.dump());
        const json r = json::parse(reply.body, nullptr, false);
        if (reply.status == 200 && !r.is_discarded() && r.contains("body") && r["body"].is_object())
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.dm_by_user[request.user_id] = text(r["body"], "id");
            publish();
        }
        else
            hui::sys::log("[CLIENT] open DM failed (%d)", reply.status);
        break;
    }
    }
}

void ensure_core()
{
    ensure_core_started(
        [] {
            const Reply reply = http(9041, "GET", "/api/state", {}, kReplyMax, 200);
            return core_reply(reply, json::parse(reply.body, nullptr, false));
        },
        [] { start_core(); }, [] { return steady_ms(); },
        [](std::int64_t ms) { usleep(static_cast<useconds_t>(ms * 1000)); });
}

} // namespace discord
