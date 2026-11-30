// spot5 - Text in scripts the baked fonts lack, shaped with HarfBuzz and drawn
// from glyphs rasterised at runtime into a bounded cache of atlas pages.
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "gfx/shaper.hpp"

#include <hb.h>

#include "third_party/stb/stb_truetype.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace hui::gfx
{

namespace
{

// Glyphs are rasterised as the baked fonts are: 56 px em, 8 px distance spread.
constexpr float kPixels = 56.0f;
constexpr int kRange = 8;

// Felzenszwalb and Huttenlocher's 1D squared distance transform.
void distance_1d(const float *f, float *d, int *v, float *z, int n)
{
    v[0] = 0;
    z[0] = -1e20f;
    z[1] = 1e20f;
    for (int q = 1, k = 0; q < n; ++q)
    {
        float s = 0.0f;
        while ((s = ((f[q] + static_cast<float>(q * q)) - (f[v[k]] + static_cast<float>(v[k] * v[k]))) /
                    static_cast<float>(2 * q - 2 * v[k])) <= z[k])
            --k;
        ++k;
        v[k] = q;
        z[k] = s;
        z[k + 1] = 1e20f;
    }
    for (int q = 0, k = 0; q < n; ++q)
    {
        while (z[k + 1] < static_cast<float>(q))
            ++k;
        d[q] = static_cast<float>((q - v[k]) * (q - v[k])) + f[v[k]];
    }
}

void distance_2d(std::vector<float> &grid, int w, int h)
{
    const int n = std::max(w, h);
    std::vector<float> f(static_cast<std::size_t>(n)), d(static_cast<std::size_t>(n)),
        z(static_cast<std::size_t>(n) + 1);
    std::vector<int> v(static_cast<std::size_t>(n));
    for (int x = 0; x < w; ++x)
    {
        for (int y = 0; y < h; ++y)
            f[static_cast<std::size_t>(y)] = grid[static_cast<std::size_t>(y * w + x)];
        distance_1d(f.data(), d.data(), v.data(), z.data(), h);
        for (int y = 0; y < h; ++y)
            grid[static_cast<std::size_t>(y * w + x)] = d[static_cast<std::size_t>(y)];
    }
    for (int y = 0; y < h; ++y)
    {
        std::copy_n(&grid[static_cast<std::size_t>(y * w)], w, f.begin());
        distance_1d(f.data(), d.data(), v.data(), z.data(), w);
        std::copy_n(d.begin(), w, &grid[static_cast<std::size_t>(y * w)]);
    }
}

} // namespace

struct Shaper::Face
{
    std::string path;                       // lazy faces: read from here on first use
    bool (*wanted)(std::uint32_t) = nullptr; // lazy faces: code points worth loading for
    bool loaded = false;
    bool failed = false;
    std::string data;
    float scale = 1.0f;
    stbtt_fontinfo info{};
    float raster_scale = 0.0f; // font units to atlas pixels
    hb_font_t *font = nullptr;
    float upem = 1000.0f;

    ~Face()
    {
        hb_font_destroy(font);
    }
};

Shaper::Shaper() = default;

Shaper::~Shaper() = default;

namespace
{

// Parses a face's bytes into f (stb_truetype and HarfBuzz hold pointers into f.data).
bool init_face(Shaper::Face &f)
{
    const auto *bytes = reinterpret_cast<const unsigned char *>(f.data.data());
    const int offset = stbtt_GetFontOffsetForIndex(bytes, 0);
    if (offset < 0 || !stbtt_InitFont(&f.info, bytes, offset))
        return false;
    f.raster_scale = stbtt_ScaleForMappingEmToPixels(&f.info, kPixels);
    hb_blob_t *blob = hb_blob_create(f.data.data(), static_cast<unsigned>(f.data.size()),
                                     HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_face_t *hb_face = hb_face_create(blob, 0);
    f.font = hb_font_create(hb_face);
    f.upem = static_cast<float>(hb_face_get_upem(hb_face));
    hb_face_destroy(hb_face);
    hb_blob_destroy(blob);
    f.loaded = true;
    return true;
}

// One fread of the whole file (the 4 KiB read loop of save::read_file costs
// thousands of syscalls on a 16 MB face).
bool read_all(const std::string &path, std::string *out)
{
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
        return false;
    bool ok = std::fseek(file, 0, SEEK_END) == 0;
    const long size = ok ? std::ftell(file) : -1;
    ok = ok && size > 0 && size <= (64l << 20) && std::fseek(file, 0, SEEK_SET) == 0;
    if (ok)
    {
        out->resize(static_cast<std::size_t>(size));
        ok = std::fread(out->data(), 1, out->size(), file) == out->size();
    }
    std::fclose(file);
    return ok;
}

} // namespace

bool Shaper::add_face(std::string data, float scale)
{
    auto face = std::make_unique<Face>();
    face->data = std::move(data);
    face->scale = scale;
    if (!init_face(*face))
        return false;
    faces_.push_back(std::move(face));
    return true;
}

void Shaper::add_lazy_face(std::string path, bool (*wanted)(std::uint32_t), float scale)
{
    auto face = std::make_unique<Face>();
    face->path = std::move(path);
    face->wanted = wanted;
    face->scale = scale;
    faces_.push_back(std::move(face));
}

void Shaper::set_cache(int page_size, int max_pages)
{
    page_size_ = std::clamp(page_size, 256, 4096);
    max_pages_ = std::clamp(max_pages, 1, 64);
}

void Shaper::attach(AtlasBackend backend)
{
    backend_ = std::move(backend);
}

void Shaper::upload()
{
    for (Page &page : pages_)
    {
        if (page.texture == 0 && backend_.create)
        {
            page.texture = backend_.create(page_size_, page.pixels.data());
            page.dirty_top = page.dirty_bottom = 0;
        }
        if (page.texture != 0 && page.dirty_bottom > page.dirty_top && backend_.update)
            backend_.update(page.texture, page.dirty_top, page.dirty_bottom - page.dirty_top, page_size_,
                            &page.pixels[static_cast<std::size_t>(page.dirty_top) * page_size_]);
        page.dirty_top = page.dirty_bottom = 0;
    }
    rasterised_ = 0;
    deferred_ = 0;
    ++frame_;
}

const std::vector<std::uint8_t> *Shaper::page_pixels(std::uint32_t texture, int *size) const
{
    for (const Page &page : pages_)
        if (page.texture == texture && texture != 0)
        {
            *size = page_size_;
            return &page.pixels;
        }
    return nullptr;
}

int Shaper::face_for(std::uint32_t codepoint) const
{
    for (std::size_t i = 0; i < faces_.size(); ++i)
    {
        if (covers(static_cast<int>(i), codepoint))
            return static_cast<int>(i);
    }
    return -1;
}

bool Shaper::covers(int face, std::uint32_t codepoint) const
{
    Face &f = *faces_[static_cast<std::size_t>(face)];
    if (!f.loaded)
    {
        // A lazy face is read the first time a code point it is meant for
        // reaches it; a failed read is not retried.
        if (f.path.empty() || f.failed || (f.wanted != nullptr && !f.wanted(codepoint)))
            return false;
        if (!read_all(f.path, &f.data) || !init_face(f))
        {
            f.failed = true;
            f.data = std::string();
            return false;
        }
    }
    return stbtt_FindGlyphIndex(&f.info, static_cast<int>(codepoint)) != 0;
}

bool Shaper::joins(std::uint32_t previous, std::uint32_t next)
{
    if (next == 0x200c || next == 0x200d || previous == 0x200d)
        return true;
    hb_unicode_funcs_t *unicode = hb_unicode_funcs_get_default();
    switch (hb_unicode_general_category(unicode, next))
    {
    case HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK:
    case HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK:
    case HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK:
        return true;
    default:
        return hb_unicode_combining_class(unicode, previous) == HB_UNICODE_COMBINING_CLASS_VIRAMA;
    }
}

const Shaper::Shaped &Shaper::shaped(int face, std::string_view text)
{
    std::string key(1, static_cast<char>(face));
    key.append(text);
    if (const auto it = shaped_.find(key); it != shaped_.end())
        return it->second;
    // ponytail: dropped wholesale when large; an LRU if titles churn it.
    if (shaped_.size() > 4096)
        shaped_.clear();
    hb_buffer_t *buffer = hb_buffer_create();
    hb_buffer_set_flags(buffer, HB_BUFFER_FLAG_DO_NOT_INSERT_DOTTED_CIRCLE);
    hb_buffer_add_utf8(buffer, text.data(), static_cast<int>(text.size()), 0,
                       static_cast<int>(text.size()));
    hb_buffer_guess_segment_properties(buffer);
    hb_shape(faces_[static_cast<std::size_t>(face)]->font, buffer, nullptr, 0);
    unsigned count = 0;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buffer, &count);
    const hb_glyph_position_t *position = hb_buffer_get_glyph_positions(buffer, &count);
    Shaped result;
    result.glyphs.reserve(count);
    for (unsigned i = 0; i < count; ++i)
    {
        result.glyphs.push_back({info[i].codepoint, static_cast<float>(position[i].x_advance),
                                 static_cast<float>(position[i].x_offset),
                                 static_cast<float>(position[i].y_offset)});
        result.advance += static_cast<float>(position[i].x_advance);
    }
    hb_buffer_destroy(buffer);
    return shaped_.emplace(std::move(key), std::move(result)).first->second;
}

int Shaper::place(int w, int h, int *x, int *y)
{
    if (w + 2 > page_size_ || h + 2 > page_size_)
        return -1;
    const auto fits = [&](Page &page) {
        if (page.pen_x + w + 1 > page_size_)
        {
            page.pen_x = 1;
            page.pen_y += page.shelf + 1;
            page.shelf = 0;
        }
        return page.pen_y + h + 1 <= page_size_;
    };
    // Shelf packing into the newest page; a full one stays as it is (its
    // glyphs are still good) and the next opens, up to max_pages_.
    if (!pages_.empty() && fits(pages_.back()))
    {
        const int index = static_cast<int>(pages_.size()) - 1;
        *x = pages_.back().pen_x;
        *y = pages_.back().pen_y;
        return index;
    }
    int index = -1;
    if (static_cast<int>(pages_.size()) < max_pages_)
    {
        Page page;
        page.pixels.assign(static_cast<std::size_t>(page_size_) * page_size_, 0);
        pages_.push_back(std::move(page));
        index = static_cast<int>(pages_.size()) - 1;
    }
    else
    {
        // Every page is full: empty the least recently drawn one. A page drawn
        // this frame is never taken (its quads are already out), so the glyph
        // waits instead; the cache cannot grow past max_pages_.
        std::uint64_t oldest = frame_;
        for (std::size_t i = 0; i < pages_.size(); ++i)
            if (pages_[i].used < oldest)
            {
                oldest = pages_[i].used;
                index = static_cast<int>(i);
            }
        if (index < 0)
            return -1;
        for (auto it = slots_.begin(); it != slots_.end();)
            it = it->second.page == index ? slots_.erase(it) : std::next(it);
        Page &page = pages_[static_cast<std::size_t>(index)];
        std::fill(page.pixels.begin(), page.pixels.end(), 0);
        page.pen_x = page.pen_y = 1;
        page.shelf = 0;
        page.dirty_top = 0;
        page.dirty_bottom = page_size_;
        ++evictions_;
        // Keep packing into this page from now on: move it to the back.
        if (index != static_cast<int>(pages_.size()) - 1)
        {
            std::swap(pages_[static_cast<std::size_t>(index)], pages_.back());
            const int last = static_cast<int>(pages_.size()) - 1;
            for (auto &entry : slots_)
                if (entry.second.page == last)
                    entry.second.page = static_cast<std::uint16_t>(index);
            index = last;
        }
    }
    Page &page = pages_[static_cast<std::size_t>(index)];
    if (!fits(page))
        return -1;
    *x = page.pen_x;
    *y = page.pen_y;
    return index;
}

const Shaper::Slot *Shaper::slot(int face, std::uint32_t glyph)
{
    const std::uint64_t key = (static_cast<std::uint64_t>(face) << 32) | glyph;
    if (const auto it = slots_.find(key); it != slots_.end())
    {
        if (it->second.w == 0)
            return &it->second; // a space: nothing to draw
        Page &page = pages_[it->second.page];
        if (page.texture == 0)
        {
            ++deferred_; // the page's texture is made by the next upload
            return nullptr;
        }
        page.used = frame_;
        return &it->second;
    }
    if (rasterised_ >= per_frame)
    {
        ++deferred_;
        return nullptr;
    }

    // TinySDF's method: an anti-aliased coverage bitmap, then exact distance
    // transforms inside and out. ~30x faster than stb_truetype's own SDF.
    const Face &f = *faces_[static_cast<std::size_t>(face)];
    const int index = static_cast<int>(glyph);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphBitmapBox(&f.info, index, f.raster_scale, f.raster_scale, &x0, &y0, &x1, &y1);
    Slot result;
    if (x1 <= x0 || y1 <= y0)
        return &slots_.emplace(key, result).first->second;
    const int w = x1 - x0 + 2 * kRange;
    const int h = y1 - y0 + 2 * kRange;
    int px = 0, py = 0;
    const int page_index = place(w, h, &px, &py);
    if (page_index < 0)
    {
        ++deferred_;
        return nullptr;
    }
    ++rasterised_;
    Page &page = pages_[static_cast<std::size_t>(page_index)];
    std::vector<std::uint8_t> coverage(static_cast<std::size_t>(w * h), 0);
    stbtt_MakeGlyphBitmap(&f.info, &coverage[static_cast<std::size_t>(kRange * w + kRange)], x1 - x0,
                          y1 - y0, w, f.raster_scale, f.raster_scale, index);
    std::vector<float> outside(coverage.size()), inside(coverage.size());
    for (std::size_t i = 0; i < coverage.size(); ++i)
    {
        const float a = static_cast<float>(coverage[i]) / 255.0f;
        outside[i] = a >= 1.0f ? 0.0f : a <= 0.0f ? 1e20f : std::max(0.0f, 0.5f - a) * std::max(0.0f, 0.5f - a);
        inside[i] = a >= 1.0f ? 1e20f : a <= 0.0f ? 0.0f : std::max(0.0f, a - 0.5f) * std::max(0.0f, a - 0.5f);
    }
    distance_2d(outside, w, h);
    distance_2d(inside, w, h);
    // The baked fonts' encoding: 128 on the edge, 128 / range less per pixel out.
    for (int y = 0; y < h; ++y)
    {
        for (int x = 0; x < w; ++x)
        {
            const std::size_t i = static_cast<std::size_t>(y * w + x);
            const float value =
                128.0f - (std::sqrt(outside[i]) - std::sqrt(inside[i])) * (128.0f / kRange);
            page.pixels[static_cast<std::size_t>((py + y) * page_size_ + px + x)] =
                static_cast<std::uint8_t>(std::clamp(value, 0.0f, 255.0f));
        }
    }
    result.x = static_cast<std::uint16_t>(px);
    result.y = static_cast<std::uint16_t>(py);
    result.w = static_cast<std::uint16_t>(w);
    result.h = static_cast<std::uint16_t>(h);
    result.offset_x = static_cast<float>(x0 - kRange);
    result.offset_y = static_cast<float>(y0 - kRange);
    result.page = static_cast<std::uint16_t>(page_index);
    if (page.dirty_bottom <= page.dirty_top)
        page.dirty_top = page.dirty_bottom = py;
    page.dirty_top = std::min(page.dirty_top, py);
    page.dirty_bottom = std::max(page.dirty_bottom, py + h);
    page.pen_x += w + 1;
    page.shelf = std::max(page.shelf, h);
    page.used = frame_;
    const Slot *stored = &slots_.emplace(key, result).first->second;
    if (page.texture == 0)
    {
        ++deferred_;
        return nullptr; // drawn once the next upload has made the page
    }
    return stored;
}

float Shaper::shape(int face, std::string_view text, float x, float y, float size,
                    std::vector<GlyphQuad> *quads)
{
    const Shaped &run = shaped(face, text);
    const Face &f = *faces_[static_cast<std::size_t>(face)];
    const float units = size * f.scale / f.upem;  // font units to output pixels
    const float pixels = size * f.scale / kPixels; // atlas pixels to output pixels
    if (quads == nullptr)
        return run.advance * units;
    const float inverse = 1.0f / static_cast<float>(page_size_);
    float pen = x;
    for (const Placed &placed : run.glyphs)
    {
        const Slot *s = slot(face, placed.glyph);
        if (s != nullptr && s->w > 0)
        {
            GlyphQuad quad;
            quad.x0 = pen + placed.offset_x * units + s->offset_x * pixels;
            quad.y0 = y - placed.offset_y * units + s->offset_y * pixels;
            quad.x1 = quad.x0 + static_cast<float>(s->w) * pixels;
            quad.y1 = quad.y0 + static_cast<float>(s->h) * pixels;
            quad.u0 = static_cast<float>(s->x) * inverse;
            quad.v0 = static_cast<float>(s->y) * inverse;
            quad.u1 = static_cast<float>(s->x + s->w) * inverse;
            quad.v1 = static_cast<float>(s->y + s->h) * inverse;
            quad.texture = pages_[s->page].texture;
            quad.range = static_cast<float>(kRange) * pixels;
            quads->push_back(quad);
        }
        pen += placed.advance * units;
    }
    return run.advance * units;
}

} // namespace hui::gfx
