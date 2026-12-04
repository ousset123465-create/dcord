// deliverables-34: prefs video_yuv_shader without a GPU (app/src/gfx/yuv_video.hpp).
//  1. pack_nv12 keeps exactly the visible w x h of a decoder picture whose pitch is wider than w and whose
//     chroma plane starts after padded rows (stage 4: pitch 512 for 320 wide, 192 rows for 180), and odd sizes.
//  2. The shader's maths (shader_pixel, written as the GLSL does it) gives vframe_nv12_to_rgba's bytes for
//     every one of the 2^24 Y,Cb,Cr inputs, and for whole padded pictures.
//  3. Known BT.601 limited-range colours come out where the standard puts them (within 1).
//  4. fill_frame(false), the pref-0 path, is byte-for-byte today's call and leaves the NV12 buffer alone.
#include "gfx/yuv_video.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace hui::gfx::yuv;

namespace
{

// A decoder-like NV12 picture: pitch x alloc_h luma, then the chroma plane at pitch * alloc_h.
// Visible bytes come from a pattern, padding bytes are the sentinel 0xEE.
struct Picture
{
    unsigned w, h, pitch, alloc_h;
    std::vector<std::uint8_t> mem;
    const std::uint8_t *y() const { return mem.data(); }
    const std::uint8_t *uv() const { return mem.data() + static_cast<std::size_t>(pitch) * alloc_h; }
};

Picture make_picture(unsigned w, unsigned h, unsigned pitch, unsigned alloc_h, unsigned seed)
{
    Picture p{w, h, pitch, alloc_h, {}};
    p.mem.assign(static_cast<std::size_t>(pitch) * alloc_h + static_cast<std::size_t>(pitch) * ((alloc_h + 1) / 2), 0xEE);
    std::uint32_t s = seed;
    auto rnd = [&s] { s = s * 1664525u + 1013904223u; return static_cast<std::uint8_t>(s >> 24); };
    for (unsigned r = 0; r < h; ++r)
        for (unsigned x = 0; x < w; ++x)
            p.mem[static_cast<std::size_t>(r) * pitch + x] = rnd();
    for (unsigned r = 0; r < chroma_height(h); ++r)
        for (unsigned x = 0; x < 2 * chroma_width(w); ++x)
            p.mem[static_cast<std::size_t>(pitch) * alloc_h + static_cast<std::size_t>(r) * pitch + x] = rnd();
    return p;
}

void test_pack(unsigned w, unsigned h, unsigned pitch, unsigned alloc_h)
{
    const Picture p = make_picture(w, h, pitch, alloc_h, w * 31 + h);
    std::vector<std::uint8_t> out;
    assert(pack_nv12(p.y(), p.pitch, p.uv(), p.pitch, w, h, out));
    assert(out.size() == packed_size(w, h));
    assert(out.size() == static_cast<std::size_t>(w) * h + 2u * ((w + 1) / 2) * ((h + 1) / 2));
    std::size_t sentinels = 0;
    for (unsigned r = 0; r < h; ++r)
        for (unsigned x = 0; x < w; ++x)
            assert(out[static_cast<std::size_t>(r) * w + x] == p.y()[static_cast<std::size_t>(r) * pitch + x]);
    const std::uint8_t *uv = out.data() + packed_uv_offset(w, h);
    for (unsigned r = 0; r < chroma_height(h); ++r)
        for (unsigned x = 0; x < 2 * chroma_width(w); ++x)
            assert(uv[static_cast<std::size_t>(r) * 2 * chroma_width(w) + x] == p.uv()[static_cast<std::size_t>(r) * pitch + x]);
    for (std::uint8_t b : out)
        sentinels += b == 0xEE ? 1 : 0;
    // The pattern can produce 0xEE by chance; padding would add whole rows of it. Count the pattern's own.
    std::size_t expected = 0;
    for (unsigned r = 0; r < h; ++r)
        for (unsigned x = 0; x < w; ++x)
            expected += p.y()[static_cast<std::size_t>(r) * pitch + x] == 0xEE ? 1 : 0;
    for (unsigned r = 0; r < chroma_height(h); ++r)
        for (unsigned x = 0; x < 2 * chroma_width(w); ++x)
            expected += p.uv()[static_cast<std::size_t>(r) * pitch + x] == 0xEE ? 1 : 0;
    assert(sentinels == expected);
    // The whole-picture shader maths over the packed planes == today's conversion over the padded picture.
    std::vector<std::uint8_t> cpu(static_cast<std::size_t>(w) * h * 4), gpu(cpu.size());
    vframe_nv12_to_rgba(p.y(), p.pitch, p.uv(), p.pitch, w, h, cpu.data());
    shader_picture(out.data(), w, h, gpu.data());
    const Diff d = compare(gpu.data(), cpu.data(), static_cast<std::size_t>(w) * h);
    std::printf("pack %ux%u pitch %u rows %u: packed %zu B (padded picture %zu B), padding copied 0, "
                "shader vs CPU differing bytes %zu, fnv %016llx\n",
                w, h, pitch, alloc_h, out.size(), p.mem.size(), d.bytes,
                static_cast<unsigned long long>(fnv1a(gpu.data(), gpu.size())));
    assert(d.bytes == 0);
}

} // namespace

int main()
{
    // 1. Plane splitting with pitch padding.
    test_pack(320, 180, 512, 192);   // stage 4's 320x180 picture as the decoder gives it
    test_pack(1280, 720, 1280, 736); // 720p with padded rows, pitch == width
    test_pack(1280, 720, 1536, 736); // 720p with a wider pitch as well
    test_pack(7, 5, 16, 8);          // odd width and height: ceil(w/2) x ceil(h/2) chroma
    test_pack(1, 1, 64, 2);
    {
        std::vector<std::uint8_t> out{1, 2, 3}, y(64), uv(64);
        assert(!pack_nv12(y.data(), 3, uv.data(), 8, 4, 2, out));  // pitch < width
        assert(!pack_nv12(y.data(), 8, uv.data(), 3, 4, 2, out));  // chroma pitch < 2*ceil(w/2)
        assert(!pack_nv12(nullptr, 8, uv.data(), 8, 4, 2, out));
        assert(!pack_nv12(y.data(), 8, uv.data(), 8, 0, 2, out));
        assert(out.size() == 3); // refused: out untouched
        puts("pack: bad pitch / null / zero size refused");
    }

    // 2. Every Y,Cb,Cr input: the shader's maths == vframe_nv12_to_rgba.
    {
        std::size_t differ = 0, clamped_low = 0, clamped_high = 0;
        for (unsigned u = 0; u < 256; ++u)
            for (unsigned v = 0; v < 256; ++v)
            {
                const std::uint8_t uvp[2] = {static_cast<std::uint8_t>(u), static_cast<std::uint8_t>(v)};
                std::uint8_t ys[256], cpu[256 * 4], gpu[4];
                for (unsigned y = 0; y < 256; ++y)
                    ys[y] = static_cast<std::uint8_t>(y);
                for (unsigned y = 0; y < 256; ++y)
                    vframe_nv12_to_rgba(ys + y, 1, uvp, 2, 1, 1, cpu + y * 4);
                for (unsigned y = 0; y < 256; ++y)
                {
                    shader_pixel(static_cast<std::uint8_t>(y), uvp[0], uvp[1], gpu);
                    differ += std::memcmp(gpu, cpu + y * 4, 4) != 0;
                    for (int c = 0; c < 3; ++c)
                        clamped_low += gpu[c] == 0, clamped_high += gpu[c] == 255;
                }
            }
        std::printf("shader maths: 16777216 Y,Cb,Cr inputs, %zu differ from vframe_nv12_to_rgba "
                    "(channels at 0: %zu, at 255: %zu)\n", differ, clamped_low, clamped_high);
        assert(differ == 0);
        assert(clamped_low > 0 && clamped_high > 0); // both clamps exercised
    }

    // 3. Known colours (BT.601 limited range, the standard's double-precision matrix, within 1).
    {
        struct Known
        {
            const char *name;
            std::uint8_t y, cb, cr;
        };
        const Known known[] = {{"black", 16, 128, 128}, {"white", 235, 128, 128}, {"grey", 126, 128, 128},
                               {"red", 81, 90, 240},    {"green", 145, 54, 34},   {"blue", 41, 240, 110},
                               {"yellow", 210, 16, 146}, {"cyan", 170, 166, 16},   {"magenta", 106, 202, 222}};
        for (const Known &k : known)
        {
            std::uint8_t got[4];
            shader_pixel(k.y, k.cb, k.cr, got);
            const double yy = 255.0 / 219.0 * (k.y - 16), cb = 255.0 / 224.0 * (k.cb - 128), cr = 255.0 / 224.0 * (k.cr - 128);
            const double ref[3] = {yy + 1.402 * cr, yy - 0.344136 * cb - 0.714136 * cr, yy + 1.772 * cb};
            int worst = 0;
            for (int c = 0; c < 3; ++c)
            {
                const int r = static_cast<int>(std::lround(std::fmin(255.0, std::fmax(0.0, ref[c]))));
                worst = std::max(worst, std::abs(r - got[c]));
            }
            std::printf("known %-8s Y=%3u Cb=%3u Cr=%3u -> %3u %3u %3u (BT.601 reference %6.1f %6.1f %6.1f) max error %d\n",
                        k.name, k.y, k.cb, k.cr, got[0], got[1], got[2], ref[0], ref[1], ref[2], worst);
            assert(worst <= 1);
        }
        // The same grey under BT.709 would differ for chroma; under BT.601 a saturated red with BT.709's
        // matrix gives a visibly different green channel: shown here so the log states the size of the risk.
        std::uint8_t red[4];
        shader_pixel(81, 90, 240, red);
        const double yy = 255.0 / 219.0 * (81 - 16), cb = 255.0 / 224.0 * (90 - 128), cr = 255.0 / 224.0 * (240 - 128);
        std::printf("BT.601 red decoded with BT.709's matrix would be %.0f %.0f %.0f (the 601 path gives %u %u %u)\n",
                    yy + 1.5748 * cr, yy - 0.1873 * cb - 0.4681 * cr, yy + 1.8556 * cb, red[0], red[1], red[2]);
    }

    // 4. The pref-0 path is today's call; the pref-1 path is the pack.
    {
        const Picture p = make_picture(320, 180, 512, 192, 7);
        std::vector<std::uint8_t> old_rgba(320 * 180 * 4), rgba, nv12{9, 9, 9};
        vframe_nv12_to_rgba(p.y(), p.pitch, p.uv(), p.pitch, 320, 180, old_rgba.data());
        assert(fill_frame(false, p.y(), p.pitch, p.uv(), p.pitch, 320, 180, rgba, nv12));
        assert(rgba == old_rgba);
        assert((nv12 == std::vector<std::uint8_t>{9, 9, 9})); // untouched
        std::vector<std::uint8_t> rgba2{5}, nv12b, packed;
        assert(fill_frame(true, p.y(), p.pitch, p.uv(), p.pitch, 320, 180, rgba2, nv12b));
        assert(pack_nv12(p.y(), p.pitch, p.uv(), p.pitch, 320, 180, packed));
        assert(nv12b == packed && rgba2 == std::vector<std::uint8_t>{5});
        std::printf("fill_frame: yuv=0 gives today's RGBA byte for byte (fnv %016llx == %016llx), NV12 untouched; "
                    "yuv=1 gives the packed planes (%zu B vs %zu B RGBA, %.2fx fewer bytes), RGBA untouched\n",
                    static_cast<unsigned long long>(fnv1a(rgba.data(), rgba.size())),
                    static_cast<unsigned long long>(fnv1a(old_rgba.data(), old_rgba.size())), nv12b.size(),
                    old_rgba.size(), static_cast<double>(old_rgba.size()) / nv12b.size());
    }
    puts("yuv-video-test: all passed");
    return 0;
}
