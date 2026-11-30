// spot5 - Text in scripts the baked fonts lack (Malayalam, Devanagari, CJK,
// symbols, emoji, ...): shaped with HarfBuzz, its glyphs rasterised at
// runtime into atlas pages kept in a bounded least-recently-used cache.
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "gfx/font.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace hui::gfx
{

class GlBatch;

// Where atlas pages go: the renderer (attach(GlBatch&)) or, on the host, a
// test that keeps them in memory.
struct AtlasBackend
{
    // Makes a size x size R8 texture from pixels; returns its handle (not 0).
    std::function<std::uint32_t(int size, const std::uint8_t *pixels)> create;
    // Replaces rows [y, y + rows) of a page; pixels points at row y.
    std::function<void(std::uint32_t texture, int y, int rows, int size, const std::uint8_t *pixels)> update;
};

// Draw thread only (HarfBuzz is built without thread safety).
class Shaper
{
  public:
    Shaper();
    ~Shaper();
    Shaper(const Shaper &) = delete;
    Shaper &operator=(const Shaper &) = delete;

    // A TrueType/OpenType face (CFF-flavoured .otf included); scale sizes its
    // letters against the baked fonts (1: same em). False if the data is not
    // a font.
    bool add_face(std::string data, float scale = 1.0f);
    // A face read from path the first time a code point for which wanted
    // (null: any) is true reaches it in the chain. Keeps a 16 MB CJK font
    // off the startup path. The read happens on the draw thread.
    void add_lazy_face(std::string path, bool (*wanted)(std::uint32_t), float scale = 1.0f);
    int face_count() const
    {
        return static_cast<int>(faces_.size());
    }

    // Glyph cache bounds: pages of page_size x page_size R8 pixels, at most
    // max_pages of them (CPU copy plus GPU texture each). Call before attach.
    void set_cache(int page_size, int max_pages);
    // Where pages are uploaded; call once the renderer is up.
    void attach(GlBatch &batch);
    void attach(AtlasBackend backend);
    // Makes pages opened since the last call and sends glyphs rasterised
    // since then. Once per frame, after the screens have laid out their text
    // and before drawing.
    void upload(GlBatch &batch);
    void upload();

    // The first face that has the code point, or -1.
    int face_for(std::uint32_t codepoint) const;
    bool covers(int face, std::uint32_t codepoint) const;
    // Shapes text (all in one face) with its pen at x on baseline y; returns
    // the advance. Appends glyph quads when quads is given; a glyph not yet
    // rasterised (a few per frame) is left out until a later frame.
    float shape(int face, std::string_view text, float x, float y, float size,
                std::vector<GlyphQuad> *quads);

    // New glyphs rasterised per frame (~0.1 ms each on a PC); the rest wait
    // for later frames, so a screen of new text fills in instead of stalling.
    int per_frame = 12;

    // Glyphs left out of this frame's quads (not rasterised yet, or on a page
    // whose texture comes with the next upload). 0: the frame is complete.
    int deferred() const
    {
        return deferred_;
    }
    int page_count() const
    {
        return static_cast<int>(pages_.size());
    }
    int evictions() const
    {
        return evictions_;
    }
    // The pixels behind a page texture (host tests render from them), or null.
    const std::vector<std::uint8_t> *page_pixels(std::uint32_t texture, int *size) const;

    // True when a line may not break or be cut between previous and next:
    // a mark, a joiner, or a letter after a virama belongs to the cluster.
    static bool joins(std::uint32_t previous, std::uint32_t next);

  public:
    struct Face; // opaque; public only for the file-local helpers in shaper.cpp

  private:
    struct Placed
    {
        std::uint32_t glyph;
        float advance, offset_x, offset_y; // font units
    };
    struct Shaped
    {
        std::vector<Placed> glyphs;
        float advance = 0.0f; // font units
    };
    struct Slot
    {
        std::uint16_t x = 0, y = 0, w = 0, h = 0;
        float offset_x = 0.0f, offset_y = 0.0f; // atlas pixels from the pen
        std::uint16_t page = 0;
    };
    struct Page
    {
        std::vector<std::uint8_t> pixels;
        std::uint32_t texture = 0; // 0 until the next upload makes it
        int pen_x = 1, pen_y = 1, shelf = 0;
        int dirty_top = 0, dirty_bottom = 0; // rows waiting for upload
        std::uint64_t used = 0;              // frame it last drew a glyph
    };

    const Shaped &shaped(int face, std::string_view text);
    const Slot *slot(int face, std::uint32_t glyph);
    // A page with room for a w x h glyph (opening or evicting one), or -1.
    int place(int w, int h, int *x, int *y);

    std::vector<std::unique_ptr<Face>> faces_;
    std::unordered_map<std::string, Shaped> shaped_;
    std::unordered_map<std::uint64_t, Slot> slots_;
    std::vector<Page> pages_;
    int page_size_ = 1024;
    int max_pages_ = 8;
    std::uint64_t frame_ = 1;
    int rasterised_ = 0; // this frame
    int deferred_ = 0;   // this frame
    int evictions_ = 0;
    AtlasBackend backend_;
};

} // namespace hui::gfx
