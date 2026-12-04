// ps5-discord - the GPU side of prefs video_yuv_shader (deliverables-34): NV12 planes in, RGBA8 out.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gfx/yuv_pass.hpp"

#include "gfx/gl_program.hpp"
#include "gfx/yuv_video.hpp"
#include "platform/ps5/system.hpp"

#include <cstring>

namespace hui::gfx
{

namespace
{

// Legacy formats, not in the core profile's header: the probe tries them to log what the GL says.
constexpr GLenum kLuminance = 0x1909;
constexpr GLenum kLuminanceAlpha = 0x190A;

// Writes the sampled texel unchanged, so the readback shows which channels a format fills.
constexpr const char *kProbeFragment = R"(
layout(location = 0) uniform sampler2D u_t;
out vec4 frag_color;
void main()
{
    frag_color = texelFetch(u_t, ivec2(gl_FragCoord.xy), 0);
}
)";

GLenum drain_errors()
{
    GLenum first = GL_NO_ERROR;
    for (int i = 0; i < 32; ++i)
    {
        const GLenum e = glGetError();
        if (e == GL_NO_ERROR)
            break;
        if (first == GL_NO_ERROR)
            first = e;
    }
    return first;
}

void single_level(GLenum filter)
{
    // One level (a mip chain leaves ps5-opengl's fast path, and an incomplete chain samples as 0).
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(filter));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(filter));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

void unbind_all()
{
    glBindVertexArray(0);
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

} // namespace

YuvPass::~YuvPass()
{
    if (framebuffer_)
        glDeleteFramebuffers(1, &framebuffer_);
    if (vao_)
        glDeleteVertexArrays(1, &vao_);
    if (program_)
        glDeleteProgram(program_);
}

YuvPass::ProbeResult YuvPass::probe()
{
    ProbeResult out;
    drain_errors();
    GLuint program = build_program("yuvprobe", yuv::kVertex, kProbeFragment);
    GLuint vao = 0, fb = 0, target = 0;
    glGenVertexArrays(1, &vao);
    glGenFramebuffers(1, &fb);
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    single_level(GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    const bool fb_ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const GLenum setup_error = drain_errors();
    sys::log("[YUV] probe setup program=%u framebuffer_complete=%d gl_error=0x%04x", program, fb_ok ? 1 : 0,
             setup_error);

    struct Candidate
    {
        const char *name;
        GLint internal;
        GLenum format;
        int channels;
        bool r8, rg8;
    };
    const Candidate candidates[] = {
        {"R8/RED", GL_R8, GL_RED, 1, true, false},
        {"RG8/RG", GL_RG8, GL_RG, 2, false, true},
        {"RED/RED(unsized)", GL_RED, GL_RED, 1, false, false},
        {"RG/RG(unsized)", GL_RG, GL_RG, 2, false, false},
        {"LUMINANCE", static_cast<GLint>(kLuminance), kLuminance, 1, false, false},
        {"LUMINANCE_ALPHA", static_cast<GLint>(kLuminanceAlpha), kLuminanceAlpha, 2, false, false},
    };
    for (const Candidate &c : candidates)
    {
        FormatResult r;
        r.name = c.name;
        r.framebuffer_complete = fb_ok;
        std::uint8_t data[32];
        for (int i = 0; i < 16; ++i)
        {
            data[i * c.channels] = static_cast<std::uint8_t>(10 + 15 * i);
            if (c.channels == 2)
                data[i * 2 + 1] = static_cast<std::uint8_t>(250 - 13 * i);
        }
        std::uint8_t zeros[32] = {};
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        drain_errors();
        glTexImage2D(GL_TEXTURE_2D, 0, c.internal, 4, 4, 0, c.format, GL_UNSIGNED_BYTE, zeros);
        r.tex_image_error = drain_errors();
        single_level(GL_NEAREST);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, c.format, GL_UNSIGNED_BYTE, data);
        r.sub_image_error = drain_errors();
        if (r.tex_image_error == 0 && r.sub_image_error == 0 && program && fb_ok)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, fb);
            glViewport(0, 0, 4, 4);
            glDisable(GL_BLEND);
            glDisable(GL_SCISSOR_TEST);
            glUseProgram(program);
            glUniform1i(0, 0);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex);
            glBindVertexArray(vao);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            std::uint8_t got[64] = {};
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, got);
            r.draw_error = drain_errors();
            for (int i = 0; i < 16; ++i)
            {
                const std::uint8_t a = data[i * c.channels];
                const std::uint8_t b = c.channels == 2 ? data[i * 2 + 1] : 0;
                std::uint8_t want[4];
                if (c.format == kLuminance)
                    want[0] = want[1] = want[2] = a, want[3] = 255;
                else if (c.format == kLuminanceAlpha)
                    want[0] = want[1] = want[2] = a, want[3] = b;
                else
                    want[0] = a, want[1] = b, want[2] = 0, want[3] = 255;
                r.texels_ok += std::memcmp(want, got + i * 4, 4) == 0 ? 1 : 0;
            }
            sys::log("[YUV] probe %s teximage=0x%04x subimage=0x%04x draw=0x%04x texels_ok=%d/16 texel0=%u,%u,%u,%u "
                     "texel15=%u,%u,%u,%u",
                     c.name, r.tex_image_error, r.sub_image_error, r.draw_error, r.texels_ok, got[0], got[1], got[2],
                     got[3], got[60], got[61], got[62], got[63]);
        }
        else
            sys::log("[YUV] probe %s teximage=0x%04x subimage=0x%04x (not sampled)", c.name, r.tex_image_error,
                     r.sub_image_error);
        glDeleteTextures(1, &tex);
        if (c.r8)
            out.r8 = r.ok();
        if (c.rg8)
            out.rg8 = r.ok();
        out.formats.push_back(r);
    }
    unbind_all();
    glDeleteTextures(1, &target);
    glDeleteFramebuffers(1, &fb);
    glDeleteVertexArrays(1, &vao);
    if (program)
        glDeleteProgram(program);
    drain_errors();

    // The pass itself on a known 6x4 picture whose values hit both clamps, against the CPU's bytes.
    if (out.r8 && out.rg8 && init())
    {
        constexpr int w = 6, h = 4;
        std::uint8_t ypl[w * h], uvpl[w * 2];
        for (int i = 0; i < w * h; ++i)
            ypl[i] = static_cast<std::uint8_t>(i * 11);                       // 0 .. 253
        const std::uint8_t uv[] = {0, 255, 255, 0, 128, 128, 16, 240, 240, 16, 90, 200};
        std::memcpy(uvpl, uv, sizeof uv);
        std::vector<std::uint8_t> packed, cpu(w * h * 4), gpu;
        yuv::pack_nv12(ypl, w, uvpl, w, w, h, packed);
        vframe_nv12_to_rgba(ypl, w, uvpl, w, w, h, cpu.data());
        Planes planes;
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        single_level(GL_LINEAR);
        const GLenum up = upload(planes, packed.data(), w, h);
        const GLenum cv = up == 0 ? convert(planes, t) : up;
        const bool read = cv == 0 && read_back(t, w, h, gpu);
        const yuv::Diff d = read ? yuv::compare(gpu.data(), cpu.data(), w * h) : yuv::Diff{};
        out.pass_ok = read && d.bytes == 0;
        sys::log("[YUV] probe pass %dx%d upload=0x%04x convert=0x%04x read=%d differing_bytes=%zu max_diff=%d "
                 "gpu_fnv=%016llx cpu_fnv=%016llx",
                 w, h, up, cv, read ? 1 : 0, d.bytes, d.max,
                 static_cast<unsigned long long>(read ? yuv::fnv1a(gpu.data(), gpu.size()) : 0),
                 static_cast<unsigned long long>(yuv::fnv1a(cpu.data(), cpu.size())));
        release(planes);
        glDeleteTextures(1, &t);
        checked_target_ = 0; // t's name may come back for a real target
        unbind_all();
    }
    sys::log("[YUV] probe result r8=%d rg8=%d pass=%d -> %s", out.r8 ? 1 : 0, out.rg8 ? 1 : 0, out.pass_ok ? 1 : 0,
             out.r8 && out.rg8 && out.pass_ok ? "GPU conversion on" : "GPU conversion OFF (today's path stays)");
    return out;
}

bool YuvPass::init()
{
    if (program_)
        return true;
    program_ = build_program("yuv2rgb", yuv::kVertex, yuv::kFragment);
    if (!program_)
        return false;
    glGenVertexArrays(1, &vao_);
    glGenFramebuffers(1, &framebuffer_);
    return true;
}

void YuvPass::release(Planes &planes)
{
    if (planes.y)
        glDeleteTextures(1, &planes.y);
    if (planes.uv)
        glDeleteTextures(1, &planes.uv);
    planes = Planes{};
}

GLenum YuvPass::upload(Planes &planes, const std::uint8_t *packed, int w, int h)
{
    if (!packed || w <= 0 || h <= 0)
        return GL_INVALID_VALUE;
    const int cw = static_cast<int>(yuv::chroma_width(static_cast<unsigned>(w)));
    const int ch = static_cast<int>(yuv::chroma_height(static_cast<unsigned>(h)));
    const std::uint8_t *uv = packed + yuv::packed_uv_offset(static_cast<unsigned>(w), static_cast<unsigned>(h));
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (planes.w != w || planes.h != h || !planes.y)
    {
        release(planes);
        glGenTextures(1, &planes.y);
        glBindTexture(GL_TEXTURE_2D, planes.y);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, packed);
        single_level(GL_NEAREST);
        glGenTextures(1, &planes.uv);
        glBindTexture(GL_TEXTURE_2D, planes.uv);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, cw, ch, 0, GL_RG, GL_UNSIGNED_BYTE, uv);
        single_level(GL_NEAREST);
        planes.w = w;
        planes.h = h;
    }
    else
    {
        glBindTexture(GL_TEXTURE_2D, planes.y);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, packed);
        glBindTexture(GL_TEXTURE_2D, planes.uv);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RG, GL_UNSIGNED_BYTE, uv);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
    return glGetError();
}

GLenum YuvPass::convert(const Planes &planes, GLuint target)
{
    if (!program_ || !planes.y || !planes.uv || !target)
        return GL_INVALID_OPERATION;
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    if (target != checked_target_)
    {
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        }
        checked_target_ = target;
    }
    glViewport(0, 0, planes.w, planes.h);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glUseProgram(program_);
    glUniform1i(0, 0);
    glUniform1i(1, 1);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, planes.uv);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, planes.y);
    glBindVertexArray(vao_);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    unbind_all();
    return glGetError();
}

bool YuvPass::read_back(GLuint target, int w, int h, std::vector<std::uint8_t> &rgba)
{
    if (!framebuffer_ || !target || w <= 0 || h <= 0)
        return false;
    rgba.assign(static_cast<std::size_t>(w) * h * 4, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return glGetError() == GL_NO_ERROR;
}

} // namespace hui::gfx
