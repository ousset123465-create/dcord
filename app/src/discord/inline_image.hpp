// ps5-discord - Pictures posted in a text channel, drawn inline in the message list at a sensible
// size (the whole picture, never a cropped thumbnail), and the URL of that size. Pure:
// tests/ui_batch.cpp checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   size:  the picture's own aspect, fitted inside kMaxW x kMaxH, never upscaled past its
//          own pixels, never thinner than kMinSide. The aspect comes from the screen-sized copy's
//          URL (client.cpp builds Attachment::full_url with width= and height= at the picture's
//          aspect), else from the loaded texture, else 16:9 until it loads.
//   URL:   the media proxy's copy at exactly that size (format=jpeg, a tenth of PNG's bytes),
//          derived from full_url, so the inline copy is fetched lazily by the first draw that
//          shows it (ArtSet::remote is fetch-on-draw and keeps an LRU texture cache).
#pragma once

#include <algorithm>
#include <cstdlib>
#include <string>

#include "discord/model.hpp"

namespace discord::inline_image
{

inline constexpr float kMaxW = 640.0f, kMaxH = 400.0f, kMinSide = 48.0f;

// A number after "key=" in a URL's query (0: none).
inline int query_int(const std::string &url, const char *key)
{
    const std::string k = std::string(key) + "=";
    std::size_t at = url.find('?');
    while (at != std::string::npos)
    {
        ++at;
        if (url.compare(at, k.size(), k) == 0)
            return std::atoi(url.c_str() + at + k.size());
        at = url.find('&', at);
    }
    return 0;
}

struct Size
{
    float w = 0, h = 0;
    bool known = false; // the aspect came from the picture (not the 16:9 stand-in)
};

// The picture's pixel size as far as known: full_url's width/height, else the texture's.
inline Size source_size(const Attachment &a, int tex_w = 0, int tex_h = 0)
{
    const int w = query_int(a.full_url, "width"), h = query_int(a.full_url, "height");
    if (w > 0 && h > 0)
        return {static_cast<float>(w), static_cast<float>(h), true};
    if (tex_w > 0 && tex_h > 0)
        return {static_cast<float>(tex_w), static_cast<float>(tex_h), true};
    return {16.0f, 9.0f, false};
}

// The size drawn in the list: aspect kept, inside max_w x max_h, not upscaled past the source.
inline Size fit(const Size &src, float max_w = kMaxW, float max_h = kMaxH)
{
    if (src.w <= 0 || src.h <= 0)
        return {max_w, max_w * 9.0f / 16.0f, false};
    float scale = std::min(max_w / src.w, max_h / src.h);
    if (src.known)
        scale = std::min(scale, 1.0f); // a small picture stays its own size
    else
        scale = std::min(max_w / src.w, max_h / src.h);
    Size out{std::max(kMinSide, src.w * scale), std::max(kMinSide, src.h * scale), src.known};
    out.w = std::min(out.w, max_w);
    out.h = std::min(out.h, max_h);
    return out;
}

// The media proxy copy at the drawn size: full_url with its width/height replaced (whole pixels).
inline std::string url_for(const Attachment &a, const Size &drawn)
{
    if (a.full_url.empty())
        return a.url;
    const std::string &u = a.full_url;
    const std::size_t q = u.find('?');
    std::string base = q == std::string::npos ? u : u.substr(0, q);
    std::string out = base + "?";
    // Keep every parameter but width/height/format, then ask for this size as JPEG.
    if (q != std::string::npos)
    {
        std::size_t at = q + 1;
        while (at <= u.size())
        {
            std::size_t end = u.find('&', at);
            if (end == std::string::npos)
                end = u.size();
            const std::string item = u.substr(at, end - at);
            if (!item.empty() && item.rfind("width=", 0) != 0 && item.rfind("height=", 0) != 0 &&
                item.rfind("format=", 0) != 0)
                out += item + "&";
            at = end + 1;
        }
    }
    out += "format=jpeg&width=" + std::to_string(static_cast<int>(drawn.w + 0.5f)) +
           "&height=" + std::to_string(static_cast<int>(drawn.h + 0.5f));
    return out;
}

// A picture's two media-proxy copies from its proxy URL and pixel size (0 when unknown): a
// small PNG preview, and a screen-sized JPEG (at most 1760x860, its own aspect) for the
// full-screen view, whose width/height also give the inline size its aspect. The proxy answers
// in WebP unless told otherwise, which stb_image cannot read. Posted attachments and embed
// pictures (discord/embeds.hpp) both go through here: one image path.
inline void set_proxy_urls(Attachment &a, const std::string &proxy_url, double w, double h)
{
    const std::string join = (proxy_url.find('?') == std::string::npos ? "?" : "&") + std::string("format=");
    if (w > 0 && h > 0 && w < 1e7 && h < 1e7)
    {
        const double scale = std::min({1.0, 1760.0 / w, 860.0 / h});
        a.full_url = proxy_url + join + "jpeg&width=" + std::to_string(static_cast<int>(w * scale)) +
                     "&height=" + std::to_string(static_cast<int>(h * scale));
    }
    else
        a.full_url = proxy_url + join + "jpeg&width=1760";
    a.url = proxy_url + join + "png&width=440&height=248";
}

// The pictures of a message, in order (the full-screen viewer pages through these).
inline int image_count(const Message &m)
{
    int n = 0;
    for (const Attachment &a : m.attachments)
        n += a.image && !a.voice ? 1 : 0;
    return n;
}

} // namespace discord::inline_image
