// ps5-discord - Unicode emoji: the baked picker set (assets/art/emoji.png, Twemoji) and
// finding emoji in text, so they draw in colour as Discord draws them.
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "discord/model.hpp"

namespace discord
{

struct EmojiEntry
{
    int group; // into kEmojiGroups
    const char *text;
    const char *name; // Unicode's (CLDR) name: "grinning face"
};

#include "discord/emoji_table.inc"

constexpr int kEmojiCount = static_cast<int>(sizeof kEmojiTable / sizeof *kEmojiTable);
constexpr int kEmojiGroupCount = static_cast<int>(sizeof kEmojiGroups / sizeof *kEmojiGroups);

// The emoji's cell in the atlas (kEmojiTable order), -1 when it is not baked (a skin tone,
// a newer one): those come from twemoji_url. Variation selectors do not matter.
int emoji_index(std::string_view text);
// Bytes of the emoji sequence that starts at text[at] (with its skin tone, joined parts,
// keycap or flag), 0 when none starts there. Plain digits, # and * are not emoji.
std::size_t emoji_length(std::string_view text, std::size_t at);
// User-perceived characters (grapheme clusters, after Unicode's UAX #29 for the cases chat
// meets): a letter with its combining marks, an emoji with its selector, skin tone, keycap,
// tags and ZWJ-joined parts, a flag's two regional indicators. Ill-formed bytes stand alone.
// The byte after the cluster that starts at text[at].
std::size_t grapheme_end(std::string_view text, std::size_t at);
// Where the last cluster begins (0 for empty text): backspace erases from here.
std::size_t last_grapheme(std::string_view text);
std::size_t grapheme_count(std::string_view text);
// Text as written (a draft) as it is drawn: each emoji, Unicode or a server's <:name:id>,
// becomes kEmojiMark, listed in order in emojis.
std::string mark_emoji(const std::string &raw, std::vector<Emoji> &emojis);
// Twemoji's picture of a Unicode emoji, as Discord draws it (through the core's proxy).
std::string twemoji_url(std::string_view text);

} // namespace discord
