// deliverables-34: prefs video_yuv_shader on a real GL (Mesa, surfaceless EGL, OpenGL 4.5 core), with
// the app's own code: gfx/yuv_pass.cpp (probe, upload, convert, read_back) and the shader in
// gfx/yuv_video.hpp, compiled by Mesa's GLSL compiler (ps5-opengl is Mesa too). The GPU's bytes are
// compared with vframe_nv12_to_rgba (today's CPU conversion):
//  - the probe (R8/RG8/RED/RG/LUMINANCE/LUMINANCE_ALPHA) and its own pass check;
//  - a 320x180 picture as the decoder gives it (pitch 512, chroma after 192 rows), packed and converted;
//  - all 2^24 Y,Cb,Cr inputs in one 4096x4096 picture (each Cb,Cr pair with all 256 Y values);
//  - two targets alternated and a size change (320x180 -> 1280x720), as main.cpp does.
// Not in `make test` (it needs the host's Mesa libEGL/libGL and the ps5-opengl SDK's Khronos headers).
#include "gfx/gl_program.hpp"
#include "gfx/yuv_pass.hpp"
#include "gfx/yuv_video.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <vector>

namespace hui::sys
{
std::int64_t monotonic_us()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1000000 + t.tv_nsec / 1000;
}
void log(const char *format, ...)
{
    va_list a;
    va_start(a, format);
    std::vfprintf(stdout, format, a);
    va_end(a);
    std::fputc('\n', stdout);
}
} // namespace hui::sys

namespace
{

bool open_context()
{
    auto get_platform_display =
        reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    EGLDisplay display = get_platform_display != nullptr
                             ? get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr)
                             : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor) || !eglBindAPI(EGL_OPENGL_API))
        return false;
    const EGLint attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
                                 EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    return context != EGL_NO_CONTEXT && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
}

GLuint rgba_target(int w, int h)
{
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);
    return t;
}

// Converts a packed picture on the GPU into target and compares it with the CPU's bytes.
hui::gfx::yuv::Diff gpu_vs_cpu(hui::gfx::YuvPass &pass, hui::gfx::YuvPass::Planes &planes, GLuint target,
                               const std::vector<std::uint8_t> &packed, unsigned w, unsigned h,
                               const std::vector<std::uint8_t> &cpu, const char *what)
{
    using namespace hui::gfx;
    const std::int64_t t0 = hui::sys::monotonic_us();
    const GLenum up = pass.upload(planes, packed.data(), static_cast<int>(w), static_cast<int>(h));
    assert(up == GL_NO_ERROR);
    const GLenum cv = pass.convert(planes, target);
    assert(cv == GL_NO_ERROR);
    std::vector<std::uint8_t> gpu;
    assert(pass.read_back(target, static_cast<int>(w), static_cast<int>(h), gpu));
    const std::int64_t t1 = hui::sys::monotonic_us();
    const yuv::Diff d = yuv::compare(gpu.data(), cpu.data(), static_cast<std::size_t>(w) * h);
    std::printf("%s: %ux%u GPU vs CPU differing bytes %zu pixels %zu max_diff %d gpu_fnv %016llx cpu_fnv %016llx "
                "(%lld us)\n",
                what, w, h, d.bytes, d.pixels, d.max, static_cast<unsigned long long>(yuv::fnv1a(gpu.data(), gpu.size())),
                static_cast<unsigned long long>(yuv::fnv1a(cpu.data(), cpu.size())), static_cast<long long>(t1 - t0));
    return d;
}

} // namespace

int main()
{
    using namespace hui::gfx;
    if (!open_context())
    {
        std::puts("yuv-gl-test: no surfaceless EGL OpenGL 4.5 core context");
        return 1;
    }
    std::printf("GL %s / %s\n", reinterpret_cast<const char *>(glGetString(GL_VERSION)),
                reinterpret_cast<const char *>(glGetString(GL_RENDERER)));
    set_glsl_prefix("#version 450 core\n");

    YuvPass pass;
    const YuvPass::ProbeResult probe = pass.probe();
    assert(probe.r8 && probe.rg8 && probe.pass_ok);
    for (const YuvPass::FormatResult &f : probe.formats)
        std::printf("probe summary %-18s ok=%d teximage=0x%04x subimage=0x%04x\n", f.name, f.ok() ? 1 : 0,
                    f.tex_image_error, f.sub_image_error);
    assert(pass.ready());

    // A 320x180 picture as stage 4's decoder gave it: pitch 512, 192 rows, the chroma after the 192.
    {
        const unsigned w = 320, h = 180, pitch = 512, rows = 192;
        std::vector<std::uint8_t> mem(static_cast<std::size_t>(pitch) * rows * 3 / 2, 0xEE);
        std::uint32_t s = 12345;
        for (std::uint8_t &b : mem)
            s = s * 1664525u + 1013904223u, b = static_cast<std::uint8_t>(s >> 24);
        const std::uint8_t *y = mem.data(), *uv = mem.data() + static_cast<std::size_t>(pitch) * rows;
        std::vector<std::uint8_t> packed, cpu(static_cast<std::size_t>(w) * h * 4);
        assert(yuv::pack_nv12(y, pitch, uv, pitch, w, h, packed));
        vframe_nv12_to_rgba(y, pitch, uv, pitch, w, h, cpu.data());
        YuvPass::Planes planes[2];
        GLuint targets[2] = {rgba_target(w, h), rgba_target(w, h)};
        assert(gpu_vs_cpu(pass, planes[0], targets[0], packed, w, h, cpu, "decoder 320x180 pitch 512 rows 192").bytes == 0);
        // The next frame into the other pair (main.cpp alternates), then back to the first.
        for (std::uint8_t &b : mem)
            s = s * 1664525u + 1013904223u, b = static_cast<std::uint8_t>(s >> 24);
        assert(yuv::pack_nv12(y, pitch, uv, pitch, w, h, packed));
        vframe_nv12_to_rgba(y, pitch, uv, pitch, w, h, cpu.data());
        assert(gpu_vs_cpu(pass, planes[1], targets[1], packed, w, h, cpu, "second frame, other pair").bytes == 0);
        for (std::uint8_t &b : mem)
            s = s * 1664525u + 1013904223u, b = static_cast<std::uint8_t>(s >> 24);
        assert(yuv::pack_nv12(y, pitch, uv, pitch, w, h, packed));
        vframe_nv12_to_rgba(y, pitch, uv, pitch, w, h, cpu.data());
        assert(gpu_vs_cpu(pass, planes[0], targets[0], packed, w, h, cpu, "third frame, first pair (sub-image)").bytes == 0);
        // A size change: the planes are made again for 1280x720 (pitch 1536, 736 rows).
        const unsigned W = 1280, H = 720, P = 1536, R = 736;
        std::vector<std::uint8_t> big(static_cast<std::size_t>(P) * R * 3 / 2);
        for (std::uint8_t &b : big)
            s = s * 1664525u + 1013904223u, b = static_cast<std::uint8_t>(s >> 24);
        std::vector<std::uint8_t> cpu2(static_cast<std::size_t>(W) * H * 4);
        assert(yuv::pack_nv12(big.data(), P, big.data() + static_cast<std::size_t>(P) * R, P, W, H, packed));
        vframe_nv12_to_rgba(big.data(), P, big.data() + static_cast<std::size_t>(P) * R, P, W, H, cpu2.data());
        GLuint t720 = rgba_target(W, H);
        assert(gpu_vs_cpu(pass, planes[0], t720, packed, W, H, cpu2, "size change to 1280x720 pitch 1536 rows 736").bytes == 0);
        assert(planes[0].w == 1280 && planes[0].h == 720);
        for (YuvPass::Planes &p : planes)
            pass.release(p);
        glDeleteTextures(2, targets);
        glDeleteTextures(1, &t720);
    }

    // Every Y,Cb,Cr input: 4096x4096, 2x2 blocks; block b has Cb,Cr = b mod 65536 and the four pixels of
    // the 64 blocks with the same pair carry Y = 4 * (b / 65536) + 0..3, so each pair meets all 256 Y.
    {
        const unsigned N = 4096, B = N / 2;
        std::vector<std::uint8_t> packed(yuv::packed_size(N, N));
        std::uint8_t *uv = packed.data() + yuv::packed_uv_offset(N, N);
        for (unsigned by = 0; by < B; ++by)
            for (unsigned bx = 0; bx < B; ++bx)
            {
                const unsigned b = by * B + bx, pair = b & 0xffff, rep = b >> 16;
                uv[(static_cast<std::size_t>(by) * B + bx) * 2] = static_cast<std::uint8_t>(pair & 0xff);
                uv[(static_cast<std::size_t>(by) * B + bx) * 2 + 1] = static_cast<std::uint8_t>(pair >> 8);
                for (unsigned k = 0; k < 4; ++k)
                    packed[static_cast<std::size_t>(2 * by + (k >> 1)) * N + 2 * bx + (k & 1)] =
                        static_cast<std::uint8_t>(rep * 4 + k);
            }
        std::vector<std::uint8_t> cpu(static_cast<std::size_t>(N) * N * 4);
        vframe_nv12_to_rgba(packed.data(), N, uv, N, N, N, cpu.data());
        YuvPass::Planes planes;
        GLuint t = rgba_target(N, N);
        const yuv::Diff d = gpu_vs_cpu(pass, planes, t, packed, N, N, cpu, "all 2^24 Y,Cb,Cr inputs");
        assert(d.bytes == 0);
        pass.release(planes);
        glDeleteTextures(1, &t);
    }
    std::puts("yuv-gl-test: all passed");
    return 0;
}
