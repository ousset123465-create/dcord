// ps5-discord - the GPU side of prefs video_yuv_shader (deliverables-34): NV12 planes in, RGBA8 out.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Nothing here runs with the pref at 0 (main.cpp creates the pass the first time the pref is on).
// probe() is the empirical check of the single and dual channel texture formats the GL takes
// (R8/RG8, unsized RED/RG, the legacy LUMINANCE/LUMINANCE_ALPHA): each is uploaded, sampled by a
// shader into a framebuffer and read back. The pass is only used when R8 and RG8 both work.

#pragma once

#include <GL/glcorearb.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hui::gfx
{

class YuvPass
{
  public:
    YuvPass() = default;
    YuvPass(const YuvPass &) = delete;
    YuvPass &operator=(const YuvPass &) = delete;
    ~YuvPass();

    // One format's result: the glGetError after glTexImage2D and after glTexSubImage2D, the GL error
    // after the sampling draw, and how many of the 16 texels read back as expected.
    struct FormatResult
    {
        const char *name = "";
        GLenum tex_image_error = 0, sub_image_error = 0, draw_error = 0;
        bool framebuffer_complete = false;
        int texels_ok = 0, texels = 16;
        bool ok() const { return tex_image_error == 0 && sub_image_error == 0 && draw_error == 0 && texels_ok == texels; }
    };
    struct ProbeResult
    {
        std::vector<FormatResult> formats;
        bool r8 = false, rg8 = false; // the two the pass needs
        bool pass_ok = false;         // the conversion of a known 4x4 picture matched the CPU's bytes
    };
    // Needs the GL context current; restores the framebuffer, program, vertex array and texture bindings
    // it touches to 0 / unit 0 (GlBatch::draw sets everything it uses each frame).
    ProbeResult probe();

    bool init();     // the program, the empty vertex array, the framebuffer (after a good probe)
    bool ready() const { return program_ != 0; }

    // A plane pair for a w x h picture: Y as R8 w x h, CbCr as RG8 ceil(w/2) x ceil(h/2).
    struct Planes
    {
        GLuint y = 0, uv = 0;
        int w = 0, h = 0;
    };
    void release(Planes &planes);
    // Uploads a packed picture (gfx/yuv_video.hpp pack_nv12), (re)creating the planes for its size.
    // Returns the GL error (0: ok).
    GLenum upload(Planes &planes, const std::uint8_t *packed, int w, int h);
    // Draws the planes into target (an RGBA8 texture of planes.w x planes.h, GlBatch::create_texture).
    // Returns the GL error, or GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT if target cannot be drawn to.
    GLenum convert(const Planes &planes, GLuint target);
    // Reads target's w x h RGBA8 pixels back (the colour check; it waits for the GPU).
    bool read_back(GLuint target, int w, int h, std::vector<std::uint8_t> &rgba);

  private:
    GLuint program_ = 0, vao_ = 0, framebuffer_ = 0;
    GLuint checked_target_ = 0; // the last target the framebuffer was found complete with
};

} // namespace hui::gfx
