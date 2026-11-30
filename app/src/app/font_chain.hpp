// ps5-discord - The fallback font chain, in the order faces are asked.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Kept free of GL and platform headers so tools/text-coverage builds it on
// the host. Every shipped face is open-licence; see docs/UI-FONTS.md.

#pragma once

#include <cstdint>
#include <vector>

namespace hui::app
{

// Code points worth reading a big lazy face for (Shaper::add_lazy_face): the face is
// opened only when one of these reaches it in the chain, never at startup.
inline bool wants_cjk(std::uint32_t c)
{
    return (c >= 0x2e80 && c <= 0x9fff) || (c >= 0xa960 && c <= 0xa97f) || (c >= 0xac00 && c <= 0xd7ff) ||
           (c >= 0xf900 && c <= 0xfaff) || (c >= 0xfe30 && c <= 0xfe4f) || (c >= 0xff00 && c <= 0xffef) ||
           (c >= 0x1100 && c <= 0x11ff) || (c >= 0x20000 && c <= 0x3ffff);
}
inline bool wants_arabic(std::uint32_t c)
{
    return (c >= 0x0600 && c <= 0x08ff) || (c >= 0xfb50 && c <= 0xfeff);
}
inline bool wants_thai(std::uint32_t c)
{
    return c >= 0x0e00 && c <= 0x0e7f;
}

struct FallbackFont
{
    const char *file; // in assets/fonts
    bool optional;    // absent from a build that skipped tools/fetch-cjk-font.sh
    bool (*lazy)(std::uint32_t) = nullptr; // set: read on first use of such a code point, not at startup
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
        {"NotoSansCJKsc-Regular.otf", true, wants_cjk}, // Han, kana, Hangul, fullwidth forms
        {"DejaVuSans.ttf", false},                // catch-all: box drawing, blocks, syllabics, symbols
    };
    return chain;
}

} // namespace hui::app
