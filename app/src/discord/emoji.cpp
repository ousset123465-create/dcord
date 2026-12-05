// ps5-discord - Unicode emoji lookup and detection.
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "discord/emoji.hpp"

#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace discord
{

namespace
{

// The text without variation selector 16: the key both spellings share.
std::string bare(std::string_view s)
{
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (s.compare(i, 3, "\xEF\xB8\x8F") == 0)
            i += 2;
        else
            out += s[i];
    return out;
}

const std::unordered_map<std::string, int> &table()
{
    static const std::unordered_map<std::string, int> map = [] {
        std::unordered_map<std::string, int> m;
        for (int i = 0; i < kEmojiCount; ++i)
            m.emplace(bare(kEmojiTable[i].text), i);
        return m;
    }();
    return map;
}

// One code point decoded from text[at]; its byte length in len.
std::uint32_t decode(std::string_view s, std::size_t at, std::size_t &len)
{
    const unsigned char c = static_cast<unsigned char>(s[at]);
    const int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    len = static_cast<std::size_t>(n);
    if (at + len > s.size())
        return len = 1, c;
    std::uint32_t cp = n == 1 ? c : c & (0x3F >> (n - 1));
    for (int k = 1; k < n; ++k)
        cp = (cp << 6) | (static_cast<unsigned char>(s[at + k]) & 0x3F);
    return cp;
}

bool skin(std::uint32_t cp)
{
    return cp >= 0x1F3FB && cp <= 0x1F3FF;
}

bool regional(std::uint32_t cp)
{
    return cp >= 0x1F1E6 && cp <= 0x1F1FF;
}

// One code point at text[at] for cluster finding: anything ill-formed (a stray continuation
// byte, a cut sequence, an overlong or surrogate) is one byte, so a cluster never swallows it.
std::uint32_t decode_strict(std::string_view s, std::size_t at, std::size_t &len)
{
    const unsigned char c = static_cast<unsigned char>(s[at]);
    len = 1;
    const std::size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
    if (n <= 1 || at + n > s.size())
        return n == 1 ? c : 0xFFFD;
    std::uint32_t cp = c & (0x7F >> n);
    for (std::size_t k = 1; k < n; ++k)
    {
        const unsigned char d = static_cast<unsigned char>(s[at + k]);
        if ((d & 0xC0) != 0x80)
            return 0xFFFD;
        cp = (cp << 6) | (d & 0x3F);
    }
    const std::uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < least[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0xFFFD;
    len = n;
    return cp;
}

// Joins the character before it (UAX #29 Extend and SpacingMark, the common scripts).
bool extend(std::uint32_t cp)
{
    if (cp >= 0x0900 && cp <= 0x0DFF) // the Indic blocks share one layout of signs and vowel marks
    {
        const std::uint32_t o = cp & 0x7F;
        return o <= 0x03 || (o >= 0x3A && o <= 0x4F && o != 0x3D) || (o >= 0x51 && o <= 0x57) || o == 0x62 ||
               o == 0x63;
    }
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x0483 && cp <= 0x0489) || (cp >= 0x0591 && cp <= 0x05BD) ||
           cp == 0x05BF || cp == 0x05C1 || cp == 0x05C2 || cp == 0x05C4 || cp == 0x05C5 || cp == 0x05C7 ||
           (cp >= 0x0610 && cp <= 0x061A) || (cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 ||
           (cp >= 0x06D6 && cp <= 0x06DC) || (cp >= 0x06DF && cp <= 0x06E4) || cp == 0x06E7 || cp == 0x06E8 ||
           (cp >= 0x06EA && cp <= 0x06ED) || cp == 0x0E31 || (cp >= 0x0E34 && cp <= 0x0E3A) ||
           (cp >= 0x0E47 && cp <= 0x0E4E) || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
           cp == 0x200C || (cp >= 0x20D0 && cp <= 0x20FF) /* keycap 20E3 */ || (cp >= 0x302A && cp <= 0x302F) ||
           cp == 0x3099 || cp == 0x309A || (cp >= 0xFE00 && cp <= 0xFE0F) /* variation selectors */ ||
           (cp >= 0xFE20 && cp <= 0xFE2F) || skin(cp) || (cp >= 0xE0020 && cp <= 0xE007F) /* tags */ ||
           (cp >= 0xE0100 && cp <= 0xE01EF);
}

// Extended_Pictographic, near enough: what a ZWJ joins into one emoji.
bool pictographic(std::uint32_t cp)
{
    return (cp >= 0x1F000 && cp <= 0x1FAFF && !regional(cp) && !skin(cp)) || (cp >= 0x2600 && cp <= 0x27BF) ||
           (cp >= 0x2300 && cp <= 0x23FF) || (cp >= 0x2B00 && cp <= 0x2BFF) || (cp >= 0x2190 && cp <= 0x21FF) ||
           (cp >= 0x25A0 && cp <= 0x25FF) || cp == 0x00A9 || cp == 0x00AE || cp == 0x203C || cp == 0x2049 ||
           cp == 0x2122 || cp == 0x2139 || cp == 0x24C2 || cp == 0x2934 || cp == 0x2935 || cp == 0x3030 ||
           cp == 0x303D || cp == 0x3297 || cp == 0x3299;
}

} // namespace

std::size_t grapheme_end(std::string_view s, std::size_t at)
{
    if (at >= s.size())
        return s.size();
    std::size_t len = 0;
    const std::uint32_t first = decode_strict(s, at, len);
    std::size_t end = at + len;
    if (first == '\r' && end < s.size() && s[end] == '\n')
        return end + 1;
    if (first < 0x20 || first == 0x7F)
        return end; // a control stands alone
    if (regional(first) && end < s.size()) // a flag: a pair of letters, never more
    {
        std::size_t n = 0;
        if (regional(decode_strict(s, end, n)))
            end += n;
    }
    const bool picture = pictographic(first);
    while (end < s.size())
    {
        std::size_t n = 0;
        const std::uint32_t cp = decode_strict(s, end, n);
        if (extend(cp))
            end += n;
        else if (cp == 0x200D) // ZWJ: always joins what is before; joins the next only between emoji
        {
            end += n;
            std::size_t n2 = 0;
            if (picture && end < s.size() && pictographic(decode_strict(s, end, n2)))
                end += n2;
            else
                break;
        }
        else
            break;
    }
    return end;
}

std::size_t last_grapheme(std::string_view s)
{
    // Forward from the start: a run of regional indicators pairs up from its beginning.
    std::size_t start = 0;
    for (std::size_t at = 0; at < s.size(); at = grapheme_end(s, at))
        start = at;
    return start;
}

std::size_t grapheme_count(std::string_view s)
{
    std::size_t n = 0;
    for (std::size_t at = 0; at < s.size(); at = grapheme_end(s, at))
        ++n;
    return n;
}

int emoji_index(std::string_view text)
{
    const auto it = table().find(bare(text));
    return it == table().end() ? -1 : it->second;
}

std::size_t emoji_length(std::string_view s, std::size_t at)
{
    if (at >= s.size())
        return 0;
    std::size_t len = 0;
    const std::uint32_t first = decode(s, at, len);
    std::size_t end = at + len;
    if (regional(first)) // a flag: two letters
    {
        std::size_t n2 = 0;
        return end < s.size() && regional(decode(s, end, n2)) ? len + n2 : 0;
    }
    bool selector = false, joined = false;
    for (;;) // the sequence: selectors, a skin tone, a keycap, tags, joined parts
    {
        if (end >= s.size())
            break;
        std::size_t n = 0;
        const std::uint32_t cp = decode(s, end, n);
        if (cp == 0xFE0F || cp == 0x20E3 || skin(cp) || (cp >= 0xE0020 && cp <= 0xE007F))
        {
            selector = selector || cp == 0xFE0F || cp == 0x20E3;
            end += n;
        }
        else if (cp == 0x200D && end + n < s.size())
        {
            std::size_t n2 = 0;
            decode(s, end + n, n2);
            end += n + n2;
            joined = true;
        }
        else
            break;
    }
    // Digits, # and *, and the old text symbols (©, ®) only as emoji with their selector.
    if (first < 0x2000 && !selector)
        return 0;
    const std::string_view seq = s.substr(at, end - at);
    if (emoji_index(seq) >= 0)
        return seq.size();
    // A skin tone or a joined sequence the table lacks: the first part decides.
    if (emoji_index(s.substr(at, len)) >= 0 && (joined || seq.size() > len))
        return seq.size();
    return first >= 0x1F000 && first <= 0x1FAFF ? seq.size() : 0;
}

std::string twemoji_url(std::string_view text)
{
    // Twemoji names files by code points in hex; FE0F is left out unless a ZWJ joins the sequence.
    std::vector<std::uint32_t> points;
    for (std::size_t i = 0, n = 0; i < text.size(); i += n)
        points.push_back(decode(text, i, n));
    bool zwj = false;
    for (const std::uint32_t cp : points)
        zwj = zwj || cp == 0x200D;
    std::string name;
    for (const std::uint32_t cp : points)
    {
        if (cp == 0xFE0F && !zwj)
            continue;
        char hex[12];
        std::snprintf(hex, sizeof hex, "%s%x", name.empty() ? "" : "-", cp);
        name += hex;
    }
    return name.empty() ? std::string() : "https://cdn.jsdelivr.net/gh/jdecked/twemoji@15.1.0/assets/72x72/" + name + ".png";
}

std::string mark_emoji(const std::string &raw, std::vector<Emoji> &emojis)
{
    std::string out;
    for (std::size_t i = 0; i < raw.size();)
    {
        if (const std::size_t n = emoji_length(raw, i))
        {
            emojis.push_back({std::string(), raw.substr(i, n)});
            out += kEmojiMark;
            i += n;
            continue;
        }
        // <:name:id> or <a:name:id>
        const std::size_t close = raw[i] == '<' ? raw.find('>', i) : std::string::npos;
        const std::string tag = close != std::string::npos && close - i < 96 ? raw.substr(i + 1, close - i - 1) : "";
        const std::size_t a = tag.rfind(":", 0) == 0 ? 0 : tag.rfind("a:", 0) == 0 ? 1 : std::string::npos;
        const std::size_t b = a != std::string::npos ? tag.find(':', a + 1) : std::string::npos;
        if (b == std::string::npos || b + 1 >= tag.size())
        {
            out += raw[i++];
            continue;
        }
        emojis.push_back({tag.substr(b + 1), tag.substr(a + 1, b - a - 1)});
        out += kEmojiMark;
        i = close + 1;
    }
    return out;
}

} // namespace discord
