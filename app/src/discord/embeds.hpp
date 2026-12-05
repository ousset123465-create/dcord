// ps5-discord - A message's embeds (link previews, GIFs, Instagram and other cards) as inline
// pictures. Each embed with a picture becomes an Attachment (image, embed) that the chat list
// draws like a posted picture, through the same fetch, decode and texture path, with the
// site's name and the title over it. Pure: tests/chat_embeds.cpp checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   picture: the embed's image, else its thumbnail (gifv, video and Instagram posts carry one),
//            by its proxy_url (images-ext-N / media.discordapp.net: the hosts the core's
//            /api/image fetches from, src/web.c image_target), or its url when that is itself
//            on one of those hosts. Anything else is skipped: no new network path.
//   dedupe:  a picture already shown (a posted attachment, an earlier embed) is not repeated,
//            nor a second picture of the same post (galleries arrive as embeds sharing a url);
//            a message whose text is only the link to a picture or GIF shows the picture alone.
//            Only the message's own embeds count: a quoted reply or forward draws none.
//   limits:  kMaxCards cards a message; a URL too long for the core's request is skipped. The
//            picture's size is the posted pictures' own (inline_image.hpp). Every skip has a
//            reason, logged by the caller.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "discord/inline_image.hpp"
#include "discord/model.hpp"
#include "nlohmann/json.hpp"

namespace discord::embeds
{

inline constexpr std::size_t kMaxCards = 2;
// The core reads /api/image?url=<percent-encoded> from a 2048-byte request target, so the
// encoded URL (with the size the drawer appends) must stay under that.
inline constexpr std::size_t kMaxEncodedUrl = 1960;

using json = nlohmann::json;

inline std::string str(const json &j, const char *key)
{
    if (!j.is_object())
        return std::string();
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

inline double number(const json &j, const char *key)
{
    if (!j.is_object())
        return 0.0;
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}

inline const json &member(const json &j, const char *key)
{
    static const json none;
    if (!j.is_object())
        return none;
    const auto it = j.find(key);
    return it != j.end() ? *it : none;
}

inline std::string host_of(const std::string &url)
{
    const std::size_t start = url.find("://");
    if (start == std::string::npos)
        return std::string();
    const std::size_t from = start + 3, end = url.find_first_of("/?#", from);
    return url.substr(from, end == std::string::npos ? std::string::npos : end - from);
}

// The hosts the core fetches pictures from (src/web.c image_target, less the Twemoji one).
inline bool fetchable(const std::string &url)
{
    if (url.rfind("https://", 0) != 0 || url.find_first_of("\r\n ") != std::string::npos)
        return false;
    const std::string host = host_of(url);
    const std::string tail = ".discordapp.net";
    return host == "cdn.discordapp.com" || host == "media.discordapp.net" ||
           (host.rfind("images-ext-", 0) == 0 && host.size() > 26 &&
            host.compare(host.size() - tail.size(), tail.size(), tail) == 0);
}

// Its length as Client::fetch_images percent-encodes it.
inline std::size_t encoded_size(const std::string &url)
{
    std::size_t n = 0;
    for (const unsigned char c : url)
        n += (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' ||
                     c == '.' || c == '~'
                 ? 1
                 : 3;
    return n;
}

inline std::string without_query(const std::string &url)
{
    return url.substr(0, url.find_first_of("?#"));
}

// One line, spaces trimmed, at most max bytes (cut on a UTF-8 character boundary).
inline std::string one_line(const std::string &in, std::size_t max = 120)
{
    std::string out;
    for (const char c : in)
    {
        if (c == '\n' && !out.empty())
            break;
        out += c == '\r' || c == '\t' || c == '\n' ? ' ' : c;
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    std::size_t start = out.find_first_not_of(' ');
    out = start == std::string::npos ? std::string() : out.substr(start);
    if (out.size() > max)
    {
        std::size_t cut = max;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
            --cut;
        out = out.substr(0, cut) + "\xE2\x80\xA6"; // …
    }
    return out;
}

struct Picture
{
    std::string url; // fetchable: a proxy copy
    double w = 0, h = 0;
    std::string why; // empty url: why not
};

// The embed's picture: its image, else its thumbnail.
inline Picture picture_of(const json &e)
{
    std::string why = "no image or thumbnail";
    for (const char *key : {"image", "thumbnail"})
    {
        const json &p = member(e, key);
        if (!p.is_object())
            continue;
        std::string url = str(p, "proxy_url");
        if (!fetchable(url))
            url = str(p, "url");
        if (fetchable(url))
            return {url, number(p, "width"), number(p, "height"), std::string()};
        const std::string raw = str(p, "url");
        if (!raw.empty())
            why = std::string(key) + " on " + host_of(raw) + " without a Discord proxy copy";
    }
    return {std::string(), 0, 0, why};
}

// The site's name: the provider's, else the page's host without "www.".
inline std::string site_of(const json &e)
{
    std::string site = one_line(str(member(e, "provider"), "name"), 60);
    if (site.empty())
    {
        site = host_of(str(e, "url"));
        if (site.rfind("www.", 0) == 0)
            site.erase(0, 4);
    }
    return site;
}

// The title, else the author (an Instagram or X post), else the description's first line.
inline std::string title_of(const json &e)
{
    std::string title = one_line(str(e, "title"));
    if (title.empty())
        title = one_line(str(member(e, "author"), "name"));
    if (title.empty())
        title = one_line(str(e, "description"));
    return title;
}

struct Result
{
    std::vector<Attachment> cards;    // at most kMaxCards, in the embeds' order
    std::vector<std::string> skipped; // "embed 2 (rich): over the 2-a-message cap"
    bool hide_content = false;        // the text is only the link a card shows as a picture
};

// The cards of a message as Discord (or the core's event) carries it: m's own "embeds"
// only, never those of its referenced_message or message_snapshots.
inline Result cards_for(const json &m)
{
    Result r;
    const json &list = member(m, "embeds");
    if (!list.is_array())
        return r;
    std::vector<std::string> pictures, links;
    const json &posted = member(m, "attachments");
    if (posted.is_array())
        for (const json &a : posted)
            for (const char *key : {"proxy_url", "url"})
                if (const std::string u = str(a, key); !u.empty())
                    pictures.push_back(without_query(u));
    const std::string content = one_line(str(m, "content"), 4096);
    auto seen = [](const std::vector<std::string> &v, const std::string &x) {
        for (const std::string &s : v)
            if (s == x)
                return true;
        return false;
    };
    for (std::size_t i = 0; i < list.size(); ++i)
    {
        const json &e = list[i];
        const std::string type = str(e, "type");
        const std::string tag = "embed " + std::to_string(i) + " (" + (type.empty() ? "?" : type) + "): ";
        if (!e.is_object())
        {
            r.skipped.push_back(tag + "not an object");
            continue;
        }
        const Picture p = picture_of(e);
        const std::string link = str(e, "url");
        if (p.url.empty())
            r.skipped.push_back(tag + p.why);
        else if (seen(pictures, without_query(p.url)))
            r.skipped.push_back(tag + "the same picture is shown already");
        else if (!link.empty() && seen(links, link))
            r.skipped.push_back(tag + "another picture of the same post");
        else if (r.cards.size() >= kMaxCards)
            r.skipped.push_back(tag + "over the " + std::to_string(kMaxCards) + "-a-message cap");
        else if (const std::size_t n = encoded_size(p.url) + 48; n > kMaxEncodedUrl)
            r.skipped.push_back(tag + "picture URL too long for the core's image fetch (" + std::to_string(n) +
                                " bytes encoded)");
        else
        {
            Attachment a;
            a.image = true;
            a.embed = true;
            inline_image::set_proxy_urls(a, p.url, p.w, p.h);
            a.embed_site = site_of(e);
            a.embed_title = title_of(e);
            a.embed_link = link;
            a.name = !a.embed_title.empty() ? a.embed_title : !a.embed_site.empty() ? a.embed_site : "Embed";
            r.cards.push_back(std::move(a));
            pictures.push_back(without_query(p.url));
            if (!link.empty())
                links.push_back(link);
            // A bare link to a picture or GIF reads as that picture (as Discord shows it).
            const std::string raw = str(member(e, "image").is_object() ? member(e, "image") : member(e, "thumbnail"), "url");
            if ((type == "image" || type == "gifv") && !content.empty() && (content == link || content == raw))
                r.hide_content = true;
        }
    }
    return r;
}

// The embed cards' attachments dropped (a MESSAGE_UPDATE brings the current ones).
inline void drop_cards(std::vector<Attachment> &attachments)
{
    std::vector<Attachment> kept;
    for (Attachment &a : attachments)
        if (!a.embed)
            kept.push_back(std::move(a));
    attachments.swap(kept);
}

// One log line's worth: "embed 1 (rich): ...; embed 3 (image): ..." ("" when nothing was skipped).
inline std::string skipped_text(const Result &r)
{
    std::string out;
    for (const std::string &s : r.skipped)
        out += (out.empty() ? "" : "; ") + s;
    return out;
}

} // namespace discord::embeds
