// ps5-discord - Host check that names and messages in any script draw with
// real glyphs: no '?' and no boxes for text the shipped fonts cover.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// usage: text_coverage <assets dir> [out.png]
//
// Loads the app's baked fonts and its fallback chain (app/font_chain.hpp),
// lays out sample server names and messages (Cyrillic, CJK, emoji, combining
// accents, "fancy" Unicode, RTL scripts, invisible padding, broken UTF-8),
// and reports, per code point, which face draws it. It also replays the old
// chain (before this fix) to show what used to come out as '?'. With an
// output path it renders every sample from the same SDF atlases the GPU
// samples, so the glyphs can be looked at. Exit status 0 only if every check
// passes.

#include "app/font_chain.hpp"
#include "gfx/font.hpp"
#include "gfx/shaper.hpp"
#include "gfx/utf8.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "../../third_party/stb/stb_image_write.h"
#pragma GCC diagnostic pop

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace gfx = hui::gfx;
namespace utf8 = hui::gfx::utf8;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok)
        ++failures;
}

bool read(const std::string &path, std::string *out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out->assign(std::istreambuf_iterator<char>(in), {});
    return true;
}

std::string hex(std::uint32_t cp)
{
    char buffer[16];
    std::snprintf(buffer, sizeof buffer, "U+%04X", static_cast<unsigned>(cp));
    return buffer;
}

struct Sample
{
    const char *label;
    std::string text;
};

// In-memory atlas pages: texture handles 1, 2, ... map to page pixels.
struct MemoryBackend
{
    std::uint32_t next = 1;
    gfx::AtlasBackend make()
    {
        gfx::AtlasBackend backend;
        backend.create = [this](int, const std::uint8_t *) { return next++; };
        backend.update = [](std::uint32_t, int, int, int, const std::uint8_t *) {};
        return backend;
    }
};

// Lays a sample out until every glyph is rasterised (the shaper does a few
// per frame, as on the console) and returns the final quads.
std::vector<gfx::GlyphQuad> settle(const gfx::Font &font, gfx::Shaper &shaper, const std::string &text,
                                   float x, float y, float size, int *frames)
{
    std::vector<gfx::GlyphQuad> quads;
    for (*frames = 1; *frames < 200; ++*frames)
    {
        quads.clear();
        font.layout(text, x, y, size, gfx::Align::left, quads);
        const bool complete = shaper.deferred() == 0;
        shaper.upload();
        if (complete)
            break;
    }
    return quads;
}

// Coverage the way the code before this branch saw it: baked face, then the
// first shaper face with the code point, else '?' (default-ignorables too).
int old_question_marks(const gfx::Font &baked, const gfx::Shaper &old_chain, const std::string &text)
{
    int marks = 0;
    for (std::size_t i = 0; i < text.size();)
    {
        const std::uint32_t cp = utf8::decode(text, &i);
        if (!utf8::is_default_ignorable(cp) && baked.has_glyph(cp))
            continue;
        if (old_chain.face_for(cp) < 0)
            ++marks;
    }
    return marks;
}

void blend(std::vector<std::uint8_t> &image, int width, int height, int x, int y, float alpha,
           std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
    if (x < 0 || y < 0 || x >= width || y >= height || alpha <= 0.0f)
        return;
    std::uint8_t *p = &image[(static_cast<std::size_t>(y) * width + x) * 3];
    p[0] = static_cast<std::uint8_t>(p[0] + (r - p[0]) * alpha);
    p[1] = static_cast<std::uint8_t>(p[1] + (g - p[1]) * alpha);
    p[2] = static_cast<std::uint8_t>(p[2] + (b - p[2]) * alpha);
}

// The batch shader's text path on the CPU: bilinear SDF sample, edge at 128.
void draw_quads(std::vector<std::uint8_t> &image, int width, int height, const std::vector<gfx::GlyphQuad> &quads,
                const gfx::Font &font, const gfx::Shaper &shaper)
{
    for (const gfx::GlyphQuad &q : quads)
    {
        const std::vector<std::uint8_t> *pixels = &font.atlas();
        int aw = font.atlas_width(), ah = font.atlas_height();
        if (q.texture != 0)
        {
            int size = 0;
            pixels = shaper.page_pixels(q.texture, &size);
            if (pixels == nullptr)
                continue;
            aw = ah = size;
        }
        const auto sample = [&](float u, float v) {
            const float fx = u * aw - 0.5f, fy = v * ah - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, aw - 1);
            const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, ah - 1);
            const int x1 = std::min(x0 + 1, aw - 1), y1 = std::min(y0 + 1, ah - 1);
            const float tx = std::clamp(fx - x0, 0.0f, 1.0f), ty = std::clamp(fy - y0, 0.0f, 1.0f);
            const auto at = [&](int x, int y) { return static_cast<float>((*pixels)[static_cast<std::size_t>(y) * aw + x]); };
            return (at(x0, y0) * (1 - tx) + at(x1, y0) * tx) * (1 - ty) + (at(x0, y1) * (1 - tx) + at(x1, y1) * tx) * ty;
        };
        for (int y = static_cast<int>(q.y0); y <= static_cast<int>(q.y1); ++y)
            for (int x = static_cast<int>(q.x0); x <= static_cast<int>(q.x1); ++x)
            {
                const float s = (x + 0.5f - q.x0) / (q.x1 - q.x0), t = (y + 0.5f - q.y0) / (q.y1 - q.y0);
                if (s < 0 || s > 1 || t < 0 || t > 1)
                    continue;
                const float d = (sample(q.u0 + (q.u1 - q.u0) * s, q.v0 + (q.v1 - q.v0) * t) - 128.0f) / 128.0f * q.range;
                blend(image, width, height, x, y, std::clamp(d + 0.5f, 0.0f, 1.0f), 0xf2, 0xf3, 0xf5);
            }
    }
}

void utf8_checks()
{
    std::printf("UTF-8 decoder (gfx/utf8.hpp)\n");
    const auto decode_all = [](const std::string &s) {
        std::vector<std::uint32_t> out;
        for (std::size_t i = 0; i < s.size();)
            out.push_back(utf8::decode(s, &i));
        return out;
    };
    using V = std::vector<std::uint32_t>;
    check(decode_all("A\xD0\x96\xE6\x97\xA5\xF0\x9F\x8E\xAE") == V{0x41, 0x416, 0x65e5, 0x1f3ae},
          "1-, 2-, 3- and 4-byte forms decode");
    check(decode_all("\xC0\xAF") == V{0xfffd, 0xfffd}, "overlong '/' (C0 AF) is rejected");
    check(decode_all("\xE0\x80\xAF") == V{0xfffd, 0xfffd, 0xfffd}, "overlong 3-byte form is rejected");
    check(decode_all("\xED\xA0\x80") == V{0xfffd, 0xfffd, 0xfffd}, "UTF-16 surrogate D800 is rejected");
    check(decode_all("\xF4\x90\x80\x80") == V{0xfffd, 0xfffd, 0xfffd, 0xfffd}, "code point past U+10FFFF is rejected");
    check(decode_all("\xF8\x88\x80\x80\x80") == V(5, 0xfffd), "F8 lead (was read as a 3-byte lead) is rejected");
    check(decode_all("\xE6\x97" "ab") == V{0xfffd, 'a', 'b'}, "truncated sequence keeps the text after it");
    check(decode_all("x\xF0\x9F\x8E") == V{'x', 0xfffd}, "truncated at end of string");
    std::string round;
    for (std::uint32_t cp : {0x41u, 0x416u, 0x65e5u, 0x1f3aeu, 0x10ffffu})
        utf8::encode(cp, &round);
    check(decode_all(round) == V{0x41, 0x416, 0x65e5, 0x1f3ae, 0x10ffff}, "encode/decode round trip");
    std::string lone;
    utf8::encode(0xd800, &lone);
    check(lone == "\xEF\xBF\xBD", "lone surrogate encodes as U+FFFD");
    check(gfx::first_letter("\xC3\x89mile") == "\xC3\x89", "first_letter keeps a 2-byte letter whole (was its lead byte)");
    check(gfx::first_letter("\xE3\x85\xA4\xE6\x97\xA5\xE6\x9C\xAC") == "\xE6\x97\xA5",
          "first_letter skips a Hangul-filler pad");
    check(gfx::first_letter("e\xCC\x81tude") == "e\xCC\x81", "first_letter keeps a combining accent");
    check(gfx::first_letter("night shift") == "N", "first_letter upper-cases ASCII");
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: %s <assets dir> [out.png]\n", argv[0]);
        return 2;
    }
    const std::string assets = argv[1];
    utf8_checks();

    std::string data;
    gfx::Font regular, plain; // plain: the same face with no fallback (baked glyphs only)
    if (!read(assets + "/fonts/nunito-sans-regular.huifont", &data) || !regular.load(data) || !plain.load(data))
    {
        std::fprintf(stderr, "cannot load nunito-sans-regular.huifont\n");
        return 2;
    }

    // The chain as shipped by this branch.
    gfx::Shaper shaper;
    std::vector<std::string> names;
    std::printf("\nFallback chain (app/font_chain.hpp)\n");
    bool cjk = false;
    for (const hui::app::FallbackFont &font : hui::app::fallback_chain())
    {
        std::string bytes;
        bool ok;
        if (font.lazy != nullptr) // as the app does: not read until a code point it is for is drawn
        {
            ok = read(assets + "/fonts/" + font.file, &bytes);
            if (ok)
                shaper.add_lazy_face(assets + "/fonts/" + font.file, font.lazy);
            bytes.clear();
            bytes.shrink_to_fit();
        }
        else
            ok = read(assets + "/fonts/" + font.file, &bytes) && shaper.add_face(std::move(bytes));
        std::printf("  %-32s %s\n", font.file, ok ? "loaded" : font.optional ? "absent (optional)" : "FAILED");
        if (ok)
            names.push_back(font.file);
        if (ok && std::string(font.file).find("CJK") != std::string::npos)
            cjk = true;
        if (!ok && !font.optional)
            ++failures;
    }
    shaper.set_cache(1024, 8);
    MemoryBackend backend;
    shaper.attach(backend.make());
    regular.set_shaper(&shaper);

    // The chain before this branch, shipped faces only (the console's own
    // CJK/Arabic/Thai fonts are not readable on a PC, nor, it seems, on 13.60).
    gfx::Shaper old_chain;
    for (const char *file : {"NotoSans-Regular.ttf", "NotoEmoji-Regular.ttf", "NotoSansMalayalam-Regular.ttf",
                             "NotoSansDevanagari-VF.ttf", "NotoSansTamil-VF.ttf", "NotoSansKannada-VF.ttf",
                             "NotoSansTelugu-VF.ttf", "NotoSansBengali-VF.ttf"})
    {
        std::string bytes;
        if (read(assets + "/fonts/" + file, &bytes))
            old_chain.add_face(std::move(bytes));
    }

    const std::vector<Sample> samples = {
        {"Cyrillic", "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82, \xD0\xBC\xD0\xB8\xD1\x80! \xD0\xA1\xD0\xB5\xD1\x80\xD0\xB2\xD0\xB5\xD1\x80"},
        {"CJK", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC \xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4 \xE4\xB8\xAD\xE6\x96\x87\xE9\xA2\x91\xE9\x81\x93"},
        {"emoji", "\xF0\x9F\x8E\xAE \xF0\x9F\x94\xA5 \xE2\x9D\xA4\xEF\xB8\x8F \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7 \xF0\x9F\x87\xAF\xF0\x9F\x87\xB5"},
        {"combining accents", "Cafe\xCC\x81 n\xCC\x83 a\xCC\x88 Z\xCC\x8C"},
        {"fancy name", "\xF0\x9D\x93\x95\xF0\x9D\x93\xAA\xF0\x9D\x93\xB7\xF0\x9D\x93\xAC\xF0\x9D\x94\x82 \xF0\x9D\x90\x92\xF0\x9D\x90\x9E\xF0\x9D\x90\xAB\xF0\x9D\x90\xAF\xF0\x9D\x90\x9E\xF0\x9D\x90\xAB \xE2\x98\x85\xE5\xBD\xA1 \xE2\x9C\xA6 \xE2\x99\xA1 \xE3\x80\x8E\xE2\x93\x96\xE2\x93\x90\xE2\x93\x9C\xE2\x93\x94\xE3\x80\x8F"},
        {"RTL + Thai", "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D \xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5"},
        {"box drawing + pad", "\xE3\x85\xA4\xE2\x95\x94\xE2\x95\x90\xE2\x95\x97 \xE2\x80\x8Bvoid\xE2\x80\x8E \xC2\xAD"},
    };

    std::printf("\nSamples (Nunito Sans baked + fallback chain)\n");
    const int width = 1500, line = 92;
    const int height = line * static_cast<int>(samples.size() + 1) + 40;
    std::vector<std::uint8_t> image(static_cast<std::size_t>(width) * height * 3);
    for (std::size_t i = 0; i < image.size(); i += 3)
    {
        image[i] = 0x31; // a neutral dark background
        image[i + 1] = 0x33;
        image[i + 2] = 0x38;
    }
    int y = 70;
    for (const Sample &sample : samples)
    {
        if (std::string(sample.label) == "CJK" && !cjk)
        {
            std::printf("- %s: skipped (run tools/fetch-cjk-font.sh)\n", sample.label);
            ++failures;
            continue;
        }
        const std::size_t before = gfx::missing_glyph_count();
        int frames = 0;
        const std::vector<gfx::GlyphQuad> quads = settle(regular, shaper, sample.text, 30, static_cast<float>(y), 48.0f, &frames);
        const std::size_t missing = gfx::missing_glyph_count() - before;
        const int old_marks = old_question_marks(plain, old_chain, sample.text);
        std::printf("- %-18s \"%s\"\n", sample.label, sample.text.c_str());
        // Which face each visible code point comes from.
        std::map<std::string, std::vector<std::string>> by_face;
        for (std::size_t i = 0; i < sample.text.size();)
        {
            const std::uint32_t cp = utf8::decode(sample.text, &i);
            std::string face;
            if (cp == ' ')
                continue;
            if (!utf8::is_default_ignorable(cp) && plain.has_glyph(cp))
                face = "baked Nunito Sans";
            else if (const int f = shaper.face_for(cp); f >= 0)
                face = names[static_cast<std::size_t>(f)];
            else if (utf8::is_default_ignorable(cp))
                face = "zero-width (default-ignorable)";
            else
                face = "MISSING";
            by_face[face].push_back(hex(cp));
        }
        for (const auto &[face, cps] : by_face)
        {
            std::printf("    %-30s", face.c_str());
            for (std::size_t k = 0; k < cps.size() && k < 8; ++k)
                std::printf(" %s", cps[k].c_str());
            if (cps.size() > 8)
                std::printf(" (+%zu)", cps.size() - 8);
            std::printf("\n");
        }
        std::printf("    %zu glyph quads after %d frame(s); before this fix: %d code point(s) drawn as '?'\n",
                    quads.size(), frames, old_marks);
        check(missing == 0, std::string(sample.label) + ": every glyph found (0 boxes, 0 '?')");
        check(!quads.empty(), std::string(sample.label) + ": glyphs are laid out");
        draw_quads(image, width, height, quads, regular, shaper);
        y += line;
    }

    // An unassigned code point must show as a box (and be reported), never '?'.
    const std::size_t before = gfx::missing_glyph_count();
    int frames = 0;
    const std::vector<gfx::GlyphQuad> tofu = settle(regular, shaper, "\xF4\x8F\xBF\xBD", 30, static_cast<float>(y), 48.0f, &frames);
    check(gfx::missing_glyph_count() - before == 1 && tofu.size() == 1,
          "unassigned U+10FFFD draws one tofu box and is reported (not '?')");
    draw_quads(image, width, height, tofu, regular, shaper);

    // The cache stays bounded however much CJK goes through it.
    if (cjk)
    {
        gfx::Shaper small;
        std::string bytes;
        read(assets + "/fonts/NotoSansCJKsc-Regular.otf", &bytes);
        small.add_face(std::move(bytes));
        small.set_cache(256, 2);
        MemoryBackend b2;
        small.attach(b2.make());
        small.per_frame = 1000;
        std::string han;
        for (std::uint32_t cp = 0x4e00; cp < 0x4e00 + 400; ++cp)
            utf8::encode(cp, &han);
        std::vector<gfx::GlyphQuad> q;
        for (int frame = 0; frame < 4; ++frame)
        {
            for (std::size_t i = 0; i < han.size();)
            {
                const std::size_t start = i;
                utf8::decode(han, &i);
                q.clear();
                small.shape(0, std::string_view(han).substr(start, i - start), 0, 0, 48, &q);
                small.upload(); // one glyph per "frame": the LRU can reuse pages
            }
        }
        std::printf("\nLRU cache: 400 Han glyphs through 2 pages of 256x256: %d pages, %d evictions\n",
                    small.page_count(), small.evictions());
        check(small.page_count() == 2 && small.evictions() > 0, "glyph cache stays at its page budget and evicts");
    }

    if (argc > 2)
    {
        stbi_write_png(argv[2], width, height, 3, image.data(), width * 3);
        std::printf("\nwrote %s\n", argv[2]);
    }
    std::printf("\n%s: %d failure(s)\n", failures == 0 ? "OK" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
