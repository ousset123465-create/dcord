// ps5-discord - NV12 video frames converted to RGB on the GPU (prefs video_yuv_shader, deliverables-34).
// SPDX-License-Identifier: GPL-3.0-or-later
//
// No GL here: the plane packing, the shader source and a CPU copy of the shader's maths, so the host
// tests can check all three (tests/yuv_video.cpp). The GL side is gfx/yuv_pass.cpp.
//
// Today (video_yuv_shader 0) a decoded NV12 picture is converted to RGBA8 on the CPU
// (vframe_nv12_to_rgba, src/video_frame.h) and the 4 bytes a pixel are uploaded with glTexSubImage2D.
// With the pref on, the visible part of the picture is packed tightly (1.5 bytes a pixel), Y is
// uploaded as an R8 texture and the interleaved CbCr as an RG8 texture of half the size each way, and a
// fragment shader writes the RGBA pixels into the same RGBA8 texture the old path filled (through a
// framebuffer), so everything that draws the video is unchanged.
//
// The shader repeats vframe_nv12_to_rgba's integer maths exactly (BT.601 limited range, x1024 fixed
// point, +512 rounding, arithmetic shift, clamp; the chroma sample of pixel x,y is x/2,y/2), so the
// two paths give the same bytes: tests/yuv_video.cpp checks every one of the 2^24 Y,Cb,Cr inputs.

#pragma once

#include "../../../src/video_frame.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace hui::gfx::yuv
{

// The chroma plane of a w x h NV12 picture: ceil(w/2) x ceil(h/2) CbCr pairs.
inline unsigned chroma_width(unsigned w) { return (w + 1) / 2; }
inline unsigned chroma_height(unsigned h) { return (h + 1) / 2; }
// Bytes of a tightly packed w x h NV12 picture: Y w*h, then CbCr 2*ceil(w/2) a row, ceil(h/2) rows.
inline std::size_t packed_size(unsigned w, unsigned h)
{
    return static_cast<std::size_t>(w) * h + 2u * static_cast<std::size_t>(chroma_width(w)) * chroma_height(h);
}
// Where the chroma starts in a packed picture.
inline std::size_t packed_uv_offset(unsigned w, unsigned h) { return static_cast<std::size_t>(w) * h; }

// Copies the visible w x h of an NV12 picture into out, packed as above. The decoder's pictures are
// wider and taller than what shows (stage 4: pitch 512 for a 320-wide picture, 192 rows for 180):
// y_pitch / uv_pitch are the row strides, and uv points at the chroma plane wherever it starts (after
// the padded height, not after h rows), so the padding columns and rows are never copied.
inline bool pack_nv12(const std::uint8_t *y, unsigned y_pitch, const std::uint8_t *uv, unsigned uv_pitch, unsigned w,
                      unsigned h, std::vector<std::uint8_t> &out)
{
    const unsigned uv_row = 2 * chroma_width(w);
    if (!y || !uv || w == 0 || h == 0 || y_pitch < w || uv_pitch < uv_row)
        return false;
    out.resize(packed_size(w, h));
    std::uint8_t *o = out.data();
    for (unsigned r = 0; r < h; ++r, o += w)
        std::memcpy(o, y + static_cast<std::size_t>(r) * y_pitch, w);
    for (unsigned r = 0; r < chroma_height(h); ++r, o += uv_row)
        std::memcpy(o, uv + static_cast<std::size_t>(r) * uv_pitch, uv_row);
    return true;
}

// The frame a client thread hands to the UI: today's RGBA (yuv false: exactly the old call, rgba
// filled, nv12 left alone) or the packed NV12 (yuv true: nv12 filled, rgba left alone).
inline bool fill_frame(bool yuv, const std::uint8_t *y, unsigned y_pitch, const std::uint8_t *uv, unsigned uv_pitch,
                       unsigned w, unsigned h, std::vector<std::uint8_t> &rgba, std::vector<std::uint8_t> &nv12)
{
    if (yuv)
        return pack_nv12(y, y_pitch, uv, uv_pitch, w, h, nv12);
    rgba.resize(static_cast<std::size_t>(w) * h * 4);
    vframe_nv12_to_rgba(y, y_pitch, uv, uv_pitch, w, h, rgba.data());
    return true;
}

// ---- the shader, and its maths on the CPU ----

// A triangle that covers the target: no vertex buffer (an empty vertex array is bound).
constexpr const char *kVertex = R"(
void main()
{
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Target pixel (x, y) is picture pixel (x, y): framebuffer row 0 is texture row 0, which is the first
// row uploaded (the top one), so no flip. texelFetch: no filtering, no normalised coordinates.
// An 8-bit UNORM texel reads back as n / 255.0; n / 255.0 written to an RGBA8 target stores n.
constexpr const char *kFragment = R"(
layout(location = 0) uniform sampler2D u_y;
layout(location = 1) uniform sampler2D u_uv;
out vec4 frag_color;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    int y = int(texelFetch(u_y, p, 0).r * 255.0 + 0.5);
    vec2 c = texelFetch(u_uv, p >> 1, 0).rg;
    int u = int(c.r * 255.0 + 0.5) - 128;
    int v = int(c.g * 255.0 + 0.5) - 128;
    int k = 1192 * (y - 16);
    ivec3 rgb = (ivec3(k + 1634 * v, k - 401 * u - 833 * v, k + 2066 * u) + 512) >> 10;
    frag_color = vec4(vec3(clamp(rgb, 0, 255)) / 255.0, 1.0);
}
)";

// What the shader computes for one pixel, written the way the shader does it: UNORM in, the same
// integer expression, the float out through UNORM rounding.
inline void shader_pixel(std::uint8_t Y, std::uint8_t Cb, std::uint8_t Cr, std::uint8_t out[4])
{
    const auto unorm_in = [](std::uint8_t n) { return static_cast<int>(static_cast<float>(n) / 255.0f * 255.0f + 0.5f); };
    const int y = unorm_in(Y);
    const int u = unorm_in(Cb) - 128;
    const int v = unorm_in(Cr) - 128;
    const int k = 1192 * (y - 16);
    const int c[3] = {(k + 1634 * v + 512) >> 10, (k - 401 * u - 833 * v + 512) >> 10, (k + 2066 * u + 512) >> 10};
    for (int i = 0; i < 3; ++i)
    {
        const int clamped = c[i] < 0 ? 0 : c[i] > 255 ? 255 : c[i];
        const float f = static_cast<float>(clamped) / 255.0f;
        out[i] = static_cast<std::uint8_t>(f * 255.0f + 0.5f); // UNORM8 store: round(f * 255)
    }
    out[3] = 255;
}

// The shader over a whole packed picture (what the GPU pass writes into the w x h RGBA8 target).
inline void shader_picture(const std::uint8_t *packed, unsigned w, unsigned h, std::uint8_t *rgba)
{
    const std::uint8_t *uv = packed + packed_uv_offset(w, h);
    const unsigned uv_row = 2 * chroma_width(w);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
        {
            const std::uint8_t *c = uv + static_cast<std::size_t>(y >> 1) * uv_row + (x >> 1) * 2;
            shader_pixel(packed[static_cast<std::size_t>(y) * w + x], c[0], c[1],
                         rgba + (static_cast<std::size_t>(y) * w + x) * 4);
        }
}

// FNV-1a 64 over bytes: the console logs it for the GPU's pixels and the CPU's, so the two can be compared.
inline std::uint64_t fnv1a(const std::uint8_t *p, std::size_t n)
{
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// A byte-by-byte comparison of two RGBA pictures.
struct Diff
{
    std::size_t bytes = 0;      // bytes that differ
    std::size_t pixels = 0;     // pixels with any byte different
    int max = 0;                // the largest |a - b|
    long first = -1;            // the first differing pixel (-1: none)
};
inline Diff compare(const std::uint8_t *a, const std::uint8_t *b, std::size_t pixels)
{
    Diff d;
    for (std::size_t i = 0; i < pixels; ++i)
    {
        bool any = false;
        for (int c = 0; c < 4; ++c)
        {
            const int e = a[i * 4 + c] > b[i * 4 + c] ? a[i * 4 + c] - b[i * 4 + c] : b[i * 4 + c] - a[i * 4 + c];
            if (e)
            {
                ++d.bytes;
                any = true;
                if (e > d.max)
                    d.max = e;
            }
        }
        if (any)
        {
            if (d.first < 0)
                d.first = static_cast<long>(i);
            ++d.pixels;
        }
    }
    return d;
}

} // namespace hui::gfx::yuv
