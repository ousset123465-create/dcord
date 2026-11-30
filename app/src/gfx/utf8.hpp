// ps5-discord - UTF-8 decoding and the Unicode properties text layout needs.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Discord sends every name and message as UTF-8 (JSON \u escapes are decoded
// by nlohmann::json, surrogate pairs included). Everything that walks text
// goes through decode() so no screen assumes one byte is one letter.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace hui::gfx::utf8
{

constexpr std::uint32_t kReplacement = 0xfffd;

// Decodes the code point at text[*index] and advances *index past it.
// Strict (Unicode 16 section 3.9, table 3-7): overlong forms, surrogates and
// values past U+10FFFF are rejected. An ill-formed sequence decodes as one
// U+FFFD per maximal subpart, so a truncated sequence never swallows the
// valid text after it.
inline std::uint32_t decode(std::string_view text, std::size_t *index)
{
    const std::size_t i = *index;
    if (i >= text.size())
        return kReplacement;
    const auto at = [&](std::size_t k) { return static_cast<unsigned char>(text[k]); };
    const unsigned char lead = at(i);
    if (lead < 0x80)
    {
        *index = i + 1;
        return lead;
    }
    int length = 0;
    std::uint32_t value = 0;
    unsigned char low = 0x80, high = 0xbf; // the second byte's valid range
    if (lead >= 0xc2 && lead <= 0xdf)
    {
        length = 2;
        value = lead & 0x1fu;
    }
    else if (lead >= 0xe0 && lead <= 0xef)
    {
        length = 3;
        value = lead & 0x0fu;
        if (lead == 0xe0)
            low = 0xa0; // no overlong three-byte forms
        else if (lead == 0xed)
            high = 0x9f; // no UTF-16 surrogates
    }
    else if (lead >= 0xf0 && lead <= 0xf4)
    {
        length = 4;
        value = lead & 0x07u;
        if (lead == 0xf0)
            low = 0x90; // no overlong four-byte forms
        else if (lead == 0xf4)
            high = 0x8f; // nothing past U+10FFFF
    }
    else
    {
        *index = i + 1; // a stray continuation byte, C0, C1 or F5..FF
        return kReplacement;
    }
    for (int k = 1; k < length; ++k)
    {
        const std::size_t p = i + static_cast<std::size_t>(k);
        if (p >= text.size())
        {
            *index = p;
            return kReplacement;
        }
        const unsigned char c = at(p);
        const bool ok = k == 1 ? (c >= low && c <= high) : (c & 0xc0u) == 0x80u;
        if (!ok)
        {
            *index = p; // resynchronise on the byte that broke the sequence
            return kReplacement;
        }
        value = (value << 6) | (c & 0x3fu);
    }
    *index = i + static_cast<std::size_t>(length);
    return value;
}

// Appends the UTF-8 form of a code point (U+FFFD for surrogates and values
// past U+10FFFF).
inline void encode(std::uint32_t cp, std::string *out)
{
    if ((cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
        cp = kReplacement;
    if (cp < 0x80)
        out->push_back(static_cast<char>(cp));
    else if (cp < 0x800)
    {
        out->push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
    else if (cp < 0x10000)
    {
        out->push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
    else
    {
        out->push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

// Default_Ignorable_Code_Point (DerivedCoreProperties.txt): drawn as nothing
// when no font has a glyph for it. Discord names are full of these: variation
// selector 16 after an emoji, zero-width joiners, direction marks, and the
// Hangul filler people use for "blank" names.
constexpr bool is_default_ignorable(std::uint32_t cp)
{
    return cp == 0x00ad || cp == 0x034f || cp == 0x061c || cp == 0x115f || cp == 0x1160 ||
           (cp >= 0x17b4 && cp <= 0x17b5) || (cp >= 0x180b && cp <= 0x180f) ||
           (cp >= 0x200b && cp <= 0x200f) || (cp >= 0x202a && cp <= 0x202e) ||
           (cp >= 0x2060 && cp <= 0x206f) || cp == 0x3164 || (cp >= 0xfe00 && cp <= 0xfe0f) ||
           cp == 0xfeff || cp == 0xffa0 || (cp >= 0xfff0 && cp <= 0xfff8) ||
           (cp >= 0x1bca0 && cp <= 0x1bca3) || (cp >= 0x1d173 && cp <= 0x1d17a) ||
           (cp >= 0xe0000 && cp <= 0xe0fff);
}

// Emoji modifiers (skin tones) and tag characters extend the emoji before
// them, so a line never breaks between the two.
constexpr bool is_emoji_extender(std::uint32_t cp)
{
    return (cp >= 0x1f3fb && cp <= 0x1f3ff) || (cp >= 0xe0020 && cp <= 0xe007f);
}

constexpr bool is_regional_indicator(std::uint32_t cp)
{
    return cp >= 0x1f1e6 && cp <= 0x1f1ff;
}

// Number of code points (not bytes) in text.
inline std::size_t length(std::string_view text)
{
    std::size_t n = 0;
    for (std::size_t i = 0; i < text.size(); ++n)
        decode(text, &i);
    return n;
}

} // namespace hui::gfx::utf8
