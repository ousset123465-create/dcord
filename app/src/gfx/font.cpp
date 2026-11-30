// ps5-homebrew-ui - Baked SDF font: loading, measuring and glyph layout.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gfx/font.hpp"

#include "gfx/shaper.hpp"
#include "gfx/utf8.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace hui::gfx
{

namespace ff = font_format;

namespace
{

void (*g_missing_hook)(std::uint32_t) = nullptr;
std::size_t g_missing_count = 0;

// White square: drawn where no face has a glyph (a "tofu" box, as browsers
// draw), so a missing letter is visible as missing rather than as text.
constexpr std::uint32_t kTofu = 0x25a1;

// A glyph is laid out again every frame, so the same missing code point is met
// over and over. Report each distinct one once (count and hook), otherwise the
// count means "frames drawn" and the log is flooded. The set is bounded: when
// full it is cleared, so a flood of distinct code points still cannot grow it.
constexpr std::size_t kReportedMax = 512;
std::vector<std::uint32_t> g_reported;

void report_missing(std::uint32_t codepoint)
{
    if (std::find(g_reported.begin(), g_reported.end(), codepoint) != g_reported.end())
        return;
    if (g_reported.size() >= kReportedMax)
        g_reported.clear();
    g_reported.push_back(codepoint);
    ++g_missing_count;
    if (g_missing_hook != nullptr)
        g_missing_hook(codepoint);
}

} // namespace

void set_missing_glyph_hook(void (*hook)(std::uint32_t codepoint))
{
    g_missing_hook = hook;
}

std::size_t missing_glyph_count()
{
    return g_missing_count;
}

std::uint32_t next_codepoint(std::string_view text, std::size_t *index)
{
    return utf8::decode(text, index);
}

void next_cluster(std::string_view text, std::size_t *index)
{
    std::uint32_t previous = next_codepoint(text, index);
    int regional = utf8::is_regional_indicator(previous) ? 1 : 0;
    while (*index < text.size())
    {
        // ASCII never extends a cluster: skip the Unicode tables for it.
        if (static_cast<unsigned char>(text[*index]) < 0x80)
            break;
        std::size_t probe = *index;
        const std::uint32_t next = next_codepoint(text, &probe);
        // Two regional indicators make one flag; a third starts the next.
        const bool flag = regional == 1 && utf8::is_regional_indicator(next);
        if (!flag && !utf8::is_emoji_extender(next) && !utf8::is_default_ignorable(next) &&
            !Shaper::joins(previous, next))
            break;
        regional = flag ? 2 : 0;
        *index = probe;
        previous = next;
    }
}

bool Font::load(std::string_view data)
{
    error_.clear();
    if (data.size() < sizeof(ff::Header))
    {
        error_ = "font too small";
        return false;
    }
    std::memcpy(&header_, data.data(), sizeof(header_));
    if (header_.magic != ff::kMagic || header_.version != ff::kVersion ||
        header_.pixel_size <= 0.0f)
    {
        error_ = "not a huifont v1";
        return false;
    }
    const std::size_t glyph_bytes =
        static_cast<std::size_t>(header_.glyph_count) * sizeof(ff::Glyph);
    const std::size_t kern_bytes = static_cast<std::size_t>(header_.kern_count) * sizeof(ff::Kern);
    const std::size_t atlas_bytes = static_cast<std::size_t>(header_.atlas_width) *
                                    static_cast<std::size_t>(header_.atlas_height);
    if (data.size() != sizeof(ff::Header) + glyph_bytes + kern_bytes + atlas_bytes)
    {
        error_ = "font size mismatch";
        return false;
    }
    const char *cursor = data.data() + sizeof(ff::Header);
    // A font may have no glyphs or (monospaced faces) no kerning pairs.
    glyphs_.resize(header_.glyph_count);
    if (glyph_bytes != 0)
        std::memcpy(glyphs_.data(), cursor, glyph_bytes);
    cursor += glyph_bytes;
    kerns_.resize(header_.kern_count);
    if (kern_bytes != 0)
        std::memcpy(kerns_.data(), cursor, kern_bytes);
    cursor += kern_bytes;
    atlas_.assign(reinterpret_cast<const std::uint8_t *>(cursor),
                  reinterpret_cast<const std::uint8_t *>(cursor) + atlas_bytes);
    for (const ff::Glyph &glyph : glyphs_)
    {
        if (glyph.x + glyph.w > header_.atlas_width || glyph.y + glyph.h > header_.atlas_height)
        {
            error_ = "glyph outside atlas";
            return false;
        }
    }
    return true;
}

const ff::Glyph *Font::find(std::uint32_t codepoint) const
{
    const auto it =
        std::lower_bound(glyphs_.begin(), glyphs_.end(), codepoint,
                         [](const ff::Glyph &g, std::uint32_t c) { return g.codepoint < c; });
    return it != glyphs_.end() && it->codepoint == codepoint ? &*it : nullptr;
}

float Font::kern(std::uint32_t first, std::uint32_t second) const
{
    const auto it = std::lower_bound(
        kerns_.begin(), kerns_.end(), std::make_pair(first, second),
        [](const ff::Kern &k, const std::pair<std::uint32_t, std::uint32_t> &key)
        { return k.first != key.first ? k.first < key.first : k.second < key.second; });
    return it != kerns_.end() && it->first == first && it->second == second ? it->amount : 0.0f;
}

std::string Font::fit(std::string_view text, float size, float max_width, float tracking) const
{
    if (measure(text, size, tracking) <= max_width)
        return std::string(text);
    constexpr std::string_view kEllipsis = "\xE2\x80\xA6";
    const std::string_view mark = has_glyph(0x2026) ? kEllipsis : std::string_view("...");
    std::string best;
    for (std::size_t index = 0; index < text.size();)
    {
        const std::size_t start = index;
        next_cluster(text, &index);
        std::string candidate(text.substr(0, start));
        while (!candidate.empty() && candidate.back() == ' ')
            candidate.pop_back();
        candidate.append(mark);
        if (measure(candidate, size, tracking) > max_width)
            break;
        best = std::move(candidate);
    }
    return best;
}

bool Font::has_glyph(std::uint32_t codepoint) const
{
    return has_baked(codepoint) || utf8::is_default_ignorable(codepoint) ||
           (shaper_ != nullptr && shaper_->face_for(codepoint) >= 0);
}

bool Font::has_baked(std::uint32_t codepoint) const
{
    if (find(codepoint) != nullptr)
        return true;
    for (const Fallback &fallback : fallbacks_)
    {
        if (fallback.face->find(codepoint) != nullptr)
            return true;
    }
    return false;
}

Font::Resolved Font::resolve(std::uint32_t *codepoint) const
{
    if (const ff::Glyph *glyph = find(*codepoint))
        return {this, glyph, 0};
    for (const Fallback &fallback : fallbacks_)
    {
        if (const ff::Glyph *glyph = fallback.face->find(*codepoint))
            return {fallback.face, glyph, fallback.texture};
    }
    *codepoint = '?';
    return {this, find('?'), 0};
}

bool Font::baked_cluster(std::string_view cluster) const
{
    for (std::size_t i = 0; i < cluster.size();)
    {
        const std::uint32_t cp = next_codepoint(cluster, &i);
        if (!has_baked(cp) && !utf8::is_default_ignorable(cp))
            return false;
    }
    return true;
}

int Font::shaper_face(std::string_view cluster) const
{
    if (shaper_ == nullptr)
        return -1;
    // The first face with every visible code point of the cluster: a letter
    // and its accents, or an emoji and its joined parts, come from one face so
    // the marks sit on their base.
    for (int face = 0; face < shaper_->face_count(); ++face)
        if (shaper_covers(face, cluster))
            return face;
    return -1;
}

bool Font::shaper_covers(int face, std::string_view cluster) const
{
    bool any = false;
    for (std::size_t i = 0; i < cluster.size();)
    {
        const std::uint32_t cp = next_codepoint(cluster, &i);
        if (utf8::is_default_ignorable(cp))
            continue;
        if (!shaper_->covers(face, cp))
            return false;
        any = true;
    }
    return any;
}

float Font::walk(std::string_view text, float x, float y, float size, float tracking,
                 std::vector<GlyphQuad> *quads) const
{
    float pen = x;
    std::uint32_t previous = 0;
    const Font *previous_face = nullptr;
    int glyphs = 0;

    // One code point from the baked faces (this one or a baked fallback).
    const auto baked = [&](std::uint32_t codepoint)
    {
        const Resolved resolved = resolve(&codepoint);
        const ff::Glyph *glyph = resolved.glyph;
        if (glyph == nullptr)
            return;
        if (glyphs++ > 0)
            pen += tracking;
        const ff::Header &face = resolved.face->header_;
        const float scale = size / face.pixel_size;
        // Each face has metrics of its own; pairs are kerned within one face.
        if (previous != 0 && previous_face == resolved.face)
            pen += resolved.face->kern(previous, codepoint) * scale;
        if (quads != nullptr && glyph->w > 0 && glyph->h > 0)
        {
            const float inverse_w = 1.0f / static_cast<float>(face.atlas_width);
            const float inverse_h = 1.0f / static_cast<float>(face.atlas_height);
            GlyphQuad quad;
            quad.x0 = pen + glyph->offset_x * scale;
            quad.y0 = y + glyph->offset_y * scale;
            quad.x1 = quad.x0 + static_cast<float>(glyph->w) * scale;
            quad.y1 = quad.y0 + static_cast<float>(glyph->h) * scale;
            quad.u0 = static_cast<float>(glyph->x) * inverse_w;
            quad.v0 = static_cast<float>(glyph->y) * inverse_h;
            quad.u1 = static_cast<float>(glyph->x + glyph->w) * inverse_w;
            quad.v1 = static_cast<float>(glyph->y + glyph->h) * inverse_h;
            quad.texture = resolved.texture;
            quad.range = resolved.face->sdf_range(size);
            quads->push_back(quad);
        }
        pen += glyph->advance * scale;
        previous = codepoint;
        previous_face = resolved.face;
    };
    // A run of text all in one shaper face.
    const auto shaped = [&](int face, std::string_view run)
    {
        if (glyphs++ > 0)
            pen += tracking;
        pen += shaper_->shape(face, run, pen, y, size, quads);
        previous = 0;
        previous_face = nullptr;
    };
    // Where nothing has the code point: a tofu box, and a report of what was
    // missing (the log names it, so a font can be added for it).
    const auto missing = [&](std::uint32_t codepoint)
    {
        report_missing(codepoint);
        if (has_baked(kTofu))
            baked(kTofu);
        else if (const int face = shaper_ != nullptr ? shaper_->face_for(kTofu) : -1; face >= 0)
            shaped(face, "\xE2\x96\xA1");
        else
            baked('?');
    };

    for (std::size_t index = 0; index < text.size();)
    {
        const std::size_t start = index;
        // ASCII followed by ASCII (most text) is a cluster of one: no tables.
        const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(text[at]); };
        if (byte(index) < 0x80 && (index + 1 >= text.size() || byte(index + 1) < 0x80))
            ++index;
        else
            next_cluster(text, &index);
        const std::string_view cluster = text.substr(start, index - start);

        if (baked_cluster(cluster))
        {
            for (std::size_t i = 0; i < cluster.size();)
            {
                const std::uint32_t cp = next_codepoint(cluster, &i);
                if (has_baked(cp))
                    baked(cp); // default-ignorables the face lacks draw as nothing
            }
            continue;
        }
        // A run the baked faces lack goes to the shaper whole: its letters
        // join and reorder, so they are laid out together.
        if (const int face = shaper_face(cluster); face >= 0)
        {
            while (index < text.size())
            {
                if (byte(index) < 0x80 && has_baked(byte(index)))
                    break; // a baked space or letter ends the run
                std::size_t probe = index;
                next_cluster(text, &probe);
                const std::string_view next = text.substr(index, probe - index);
                if (baked_cluster(next) || !shaper_covers(face, next))
                    break;
                index = probe;
            }
            shaped(face, text.substr(start, index - start));
            continue;
        }
        // No one face has the whole cluster: each code point on its own.
        for (std::size_t i = 0; i < cluster.size();)
        {
            const std::size_t at = i;
            const std::uint32_t cp = next_codepoint(cluster, &i);
            if (has_baked(cp))
                baked(cp);
            else if (const int face = shaper_ != nullptr ? shaper_->face_for(cp) : -1; face >= 0)
                shaped(face, cluster.substr(at, i - at));
            else if (!utf8::is_default_ignorable(cp))
                missing(cp);
        }
    }
    return pen - x;
}

float Font::measure(std::string_view text, float size, float tracking) const
{
    return walk(text, 0.0f, 0.0f, size, tracking, nullptr);
}

float Font::layout(std::string_view text, float x, float y, float size, Align align,
                   std::vector<GlyphQuad> &quads, float tracking) const
{
    const float width = measure(text, size, tracking);
    float pen = x;
    if (align == Align::center)
        pen -= width * 0.5f;
    else if (align == Align::right)
        pen -= width;
    walk(text, pen, y, size, tracking, &quads);
    return width;
}

std::vector<std::string> Font::wrap(std::string_view text, float size, float max_width) const
{
    std::string key = std::to_string(static_cast<int>(size * 4)) + '|' + std::to_string(static_cast<int>(max_width)) +
                      '|' + std::string(text);
    if (const auto found = wrapped_.find(key); found != wrapped_.end())
        return found->second;
    if (wrapped_.size() > 2048) // ponytail: dropped wholesale; an LRU if it churns
        wrapped_.clear();
    return wrapped_.emplace(std::move(key), wrap_uncached(text, size, max_width)).first->second;
}

std::vector<std::string> Font::wrap_uncached(std::string_view text, float size, float max_width) const
{
    std::vector<std::string> lines;
    std::string line;
    std::size_t index = 0;
    while (index <= text.size())
    {
        const std::size_t newline = text.find('\n', index);
        const std::string_view paragraph = text.substr(
            index, newline == std::string_view::npos ? std::string_view::npos : newline - index);
        std::size_t word_start = 0;
        line.clear();
        while (word_start <= paragraph.size())
        {
            std::size_t word_end = paragraph.find(' ', word_start);
            if (word_end == std::string_view::npos)
                word_end = paragraph.size();
            const std::string_view word = paragraph.substr(word_start, word_end - word_start);
            std::string candidate =
                line.empty() ? std::string(word) : line + " " + std::string(word);
            if (measure(candidate, size) <= max_width)
            {
                line = std::move(candidate);
            }
            else
            {
                if (!line.empty())
                    lines.push_back(line);
                // The word starts a line of its own. One wider than the line
                // gives up as many code points as fit, line after line.
                std::size_t start = 0;
                while (measure(word.substr(start), size) > max_width)
                {
                    std::size_t end = start;
                    next_cluster(word, &end);
                    for (std::size_t next = end; next < word.size(); end = next)
                    {
                        next_cluster(word, &next);
                        if (measure(word.substr(start, next - start), size) > max_width)
                            break;
                    }
                    if (end >= word.size())
                        break;
                    lines.emplace_back(word.substr(start, end - start));
                    start = end;
                }
                line.assign(word.substr(start));
            }
            word_start = word_end + 1;
        }
        lines.push_back(line);
        if (newline == std::string_view::npos)
            break;
        index = newline + 1;
    }
    return lines;
}

} // namespace hui::gfx

namespace hui::gfx
{

std::string first_letter(std::string_view name)
{
    // Skip spaces and invisible padding (Hangul fillers, zero-width marks)
    // that some names start with; the letter keeps its accents or joined parts.
    for (std::size_t index = 0; index < name.size();)
    {
        const std::size_t start = index;
        std::size_t probe = index;
        const std::uint32_t cp = next_codepoint(name, &probe);
        next_cluster(name, &index);
        if (cp == ' ' || utf8::is_default_ignorable(cp) || cp == utf8::kReplacement)
            continue;
        std::string out(name.substr(start, index - start));
        if (out.size() == 1 && out[0] >= 'a' && out[0] <= 'z')
            out[0] = static_cast<char>(out[0] - 'a' + 'A');
        return out;
    }
    return "?";
}

} // namespace hui::gfx
