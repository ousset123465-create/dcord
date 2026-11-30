// ps5-discord - The fallback font chain, in the order faces are asked.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Kept free of GL and platform headers so tools/text-coverage builds it on
// the host. Every shipped face is open-licence; see docs/UI-FONTS.md.

#pragma once

#include <vector>

namespace hui::app
{

struct FallbackFont
{
    const char *file; // in assets/fonts
    bool optional;    // absent from a build that skipped tools/fetch-cjk-font.sh
};

// The first face with every visible code point of a cluster draws it, so a
// letter and its accents (or an emoji and its joined parts) share a face.
inline const std::vector<FallbackFont> &fallback_chain()
{
    static const std::vector<FallbackFont> chain = {
        {"NotoSans-Regular.ttf", false},          // Latin, Greek, Cyrillic, IPA, combining marks
        {"NotoEmoji-Regular.ttf", false},         // emoji (monochrome; colour ones are Twemoji images)
        {"NotoSansMath-Regular.ttf", false},      // "fancy" bold/script/double-struck names, arrows
        {"NotoSansSymbols2-Regular.ttf", false},  // stars, hearts, geometric shapes, Braille, dingbats
        {"NotoSansSymbols-VF.ttf", false},        // enclosed letters, misc technical
        {"NotoSansHebrew-VF.ttf", false},
        {"NotoSansArabic-VF.ttf", false},
        {"NotoSansThai-VF.ttf", false},
        {"NotoSansArmenian-VF.ttf", false},
        {"NotoSansGeorgian-VF.ttf", false},
        {"NotoSansMalayalam-Regular.ttf", false}, // Indian scripts
        {"NotoSansDevanagari-VF.ttf", false},
        {"NotoSansTamil-VF.ttf", false},
        {"NotoSansKannada-VF.ttf", false},
        {"NotoSansTelugu-VF.ttf", false},
        {"NotoSansBengali-VF.ttf", false},
        {"NotoSansCJKsc-Regular.otf", true},      // Han, kana, Hangul, fullwidth forms
        {"DejaVuSans.ttf", false},                // catch-all: box drawing, blocks, syllabics, symbols
    };
    return chain;
}

} // namespace hui::app
