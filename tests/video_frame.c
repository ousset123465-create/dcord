// SPDX-License-Identifier: AGPL-3.0-or-later
// Phase 2b transport (src/video_frame.h): the reply header round-trip and its refusals, the
// stride and size maths, the integer box downscale on synthetic NV12 with known values, the
// NV12 -> RGBA conversion, the 15 fps pace, and the whole reply as the core builds it read back
// as the app does (decode + convert), at the source sizes Discord sends.
#include "video_frame.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t nv12_size(unsigned w, unsigned h) { return (size_t)w * h + (size_t)2 * vframe_half(w) * vframe_half(h); }

// A synthetic picture: luma = (x + 2y) & 255, Cb = 16 + cx, Cr = 200 - cy (chroma coords).
static uint8_t *synth(unsigned w, unsigned h)
{
    uint8_t *p = malloc(nv12_size(w, h));
    assert(p);
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            p[(size_t)y * w + x] = (uint8_t)((x + 2 * y) & 255);
    uint8_t *uv = p + (size_t)w * h;
    for (unsigned y = 0; y < vframe_half(h); y++)
        for (unsigned x = 0; x < vframe_half(w); x++) {
            uv[(size_t)y * 2 * vframe_half(w) + 2 * x] = (uint8_t)(16 + (x & 127));
            uv[(size_t)y * 2 * vframe_half(w) + 2 * x + 1] = (uint8_t)(200 - (y & 127));
        }
    return p;
}

static void header_round_trip(void)
{
    vframe_header h;
    memset(&h, 0, sizeof h);
    h.width = 640, h.height = 360, h.y_stride = 640, h.uv_stride = 640;
    h.format = VFRAME_FORMAT_NV12, h.flags = VFRAME_FLAG_KEYFRAME | VFRAME_FLAG_SCALED;
    h.src_width = 1280, h.src_height = 720;
    h.seq = 0x0123456789abcdefull, h.at_ms = -5; // all 64 bits, and a sign, survive
    h.payload = (uint32_t)vframe_payload_size(640, 360, 640, 640);
    assert(h.payload == 345600);
    uint8_t buf[VFRAME_HEADER + 345600];
    memset(buf, 0, sizeof buf);
    assert(vframe_header_encode(&h, buf) == VFRAME_OK);
    assert(memcmp(buf, "DVF1", 4) == 0 && buf[4] == 0x80 && buf[5] == 0x02); // 640 little-endian
    vframe_header r;
    assert(vframe_header_decode(buf, sizeof buf, VFRAME_MAX_PAYLOAD, &r) == VFRAME_OK);
    assert(r.width == 640 && r.height == 360 && r.y_stride == 640 && r.uv_stride == 640 && r.format == 1 &&
           r.flags == 3 && r.src_width == 1280 && r.src_height == 720 && r.seq == h.seq && r.at_ms == -5 &&
           r.payload == 345600);

    // Refusals, each on its own.
    assert(vframe_header_decode(buf, VFRAME_HEADER - 1, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_SHORT);
    assert(vframe_header_decode(NULL, 100, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_SHORT);
    assert(vframe_header_decode(buf, sizeof buf - 1, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_PAYLOAD); // a byte short
    assert(vframe_header_decode(buf, sizeof buf, 345599, &r) == VFRAME_E_TOO_BIG);
    uint8_t bad[VFRAME_HEADER + 345600];
    memcpy(bad, buf, sizeof bad);
    bad[3] = '2';
    assert(vframe_header_decode(bad, sizeof bad, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_MAGIC);
    memcpy(bad, buf, VFRAME_HEADER);
    bad[12] = 2;
    assert(vframe_header_decode(bad, sizeof bad, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_FORMAT);
    memcpy(bad, buf, VFRAME_HEADER);
    bad[4] = bad[5] = 0; // width 0
    assert(vframe_header_decode(bad, sizeof bad, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_SIZE);
    memcpy(bad, buf, VFRAME_HEADER);
    bad[4] = 0x81, bad[5] = 0x07; // width 1921
    assert(vframe_header_decode(bad, sizeof bad, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_SIZE);
    memcpy(bad, buf, VFRAME_HEADER);
    bad[8] = 0x7f; // y_stride 639 < width 640
    assert(vframe_header_decode(bad, sizeof bad, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_STRIDE);
    memcpy(bad, buf, VFRAME_HEADER);
    bad[36] ^= 1; // payload field one off
    assert(vframe_header_decode(bad, sizeof bad, VFRAME_MAX_PAYLOAD, &r) == VFRAME_E_PAYLOAD);
    // An encode of an inconsistent header is refused too.
    vframe_header e = h;
    e.payload++;
    assert(vframe_header_encode(&e, bad) == VFRAME_E_PAYLOAD);
    e = h, e.uv_stride = 638;
    assert(vframe_header_encode(&e, bad) == VFRAME_E_STRIDE);
    e = h, e.format = 0;
    assert(vframe_header_encode(&e, bad) == VFRAME_E_FORMAT);

    // Stride maths: padded strides count, odd sizes round chroma up.
    assert(vframe_payload_size(641, 361, 641, 642) == (size_t)641 * 361 + (size_t)642 * 181);
    assert(vframe_payload_size(641, 361, 641, 641) == 0); // CbCr row needs 2*ceil(641/2) = 642
    assert(vframe_payload_size(640, 360, 704, 704) == (size_t)704 * 360 + (size_t)704 * 180);
    assert(vframe_payload_size(0, 360, 640, 640) == 0 && vframe_payload_size(640, 0, 640, 640) == 0);
    assert(vframe_payload_size(1920, 1088, 1920, 1920) == (size_t)1920 * 1088 * 3 / 2);
    assert(vframe_payload_size(1921, 1088, 1921, 1922) == 0);
    puts("video frame: header round-trip (64-bit seq, signed at_ms), 7 refusal codes, stride and size maths passed");
}

static void scale_maths(void)
{
    // The factor and the size that fits the bound, for Discord's sizes.
    struct { unsigned sw, sh, mw, mh, f, dw, dh; } c[] = {
        {1280, 720, 640, 360, 2, 640, 360},  {1920, 1080, 640, 360, 3, 640, 360}, {1920, 1088, 640, 360, 4, 480, 272},
        {320, 180, 640, 360, 1, 320, 180},   {640, 360, 640, 360, 1, 640, 360},   {854, 480, 640, 360, 2, 427, 240},
        {1280, 720, 480, 270, 3, 426, 240},  {1920, 1080, 480, 270, 4, 480, 270}, {720, 1280, 640, 360, 4, 180, 320},
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        const unsigned f = vframe_scale_factor(c[i].sw, c[i].sh, c[i].mw, c[i].mh);
        unsigned dw, dh;
        vframe_scaled_size(c[i].sw, c[i].sh, f, &dw, &dh);
        if (f != c[i].f || dw != c[i].dw || dh != c[i].dh)
            printf("case %zu: f %u %ux%u\n", i, f, dw, dh);
        assert(f == c[i].f && dw == c[i].dw && dh == c[i].dh);
        assert(dw <= c[i].mw && dh <= c[i].mh);
    }
    unsigned mw = 4000, mh = 0;
    vframe_clamp_bound(&mw, &mh); // over the cap: the send cap (the viewer's); absent: a tile's
    assert(mw == VFRAME_SEND_MAX_W && mh == VFRAME_TILE_MAX_H);
    mw = 2, mh = 3;
    vframe_clamp_bound(&mw, &mh);
    assert(mw == VFRAME_MIN_W && mh == VFRAME_MIN_H);
    puts("video frame: integer scale factor and output size for 720p/1080p/1088/portrait/odd sources, bound clamp passed");
}

static void downscale_values(void)
{
    // 4x4 luma, 2x2 chroma pairs, f 2 -> 2x2 luma, 1x1 chroma pair: the rounded means.
    const uint8_t src[16 + 8] = {
        10, 20, 30, 40, //
        50, 60, 70, 80, //
        0, 0, 255, 255, //
        1, 2, 255, 254, //
        // CbCr rows: (100,200) (110,210) / (120,220) (131,231)
        100, 200, 110, 210, //
        120, 220, 131, 231,
    };
    uint8_t dst[4 + 2];
    vframe_downscale_nv12(src, 4, 4, 2, dst);
    assert(dst[0] == 35);  // (10+20+50+60)/4
    assert(dst[1] == 55);  // (30+40+70+80)/4
    assert(dst[2] == 1);   // (0+0+1+2)/4 = 0.75 -> 1
    assert(dst[3] == 255); // (255+255+255+254)/4 = 254.75 -> 255
    assert(dst[4] == 115); // (100+110+120+131)/4 = 115.25 -> 115
    assert(dst[5] == 215); // (200+210+220+231)/4 = 215.25 -> 215

    // Uniform pictures stay uniform at any factor (edge chroma clamped, not read past the plane).
    const unsigned sizes[][2] = {{1280, 720}, {1920, 1080}, {854, 480}, {33, 17}};
    for (size_t k = 0; k < 4; k++) {
        const unsigned sw = sizes[k][0], sh = sizes[k][1];
        uint8_t *p = malloc(nv12_size(sw, sh));
        memset(p, 77, (size_t)sw * sh);
        for (size_t i = 0; i < (size_t)vframe_half(sw) * vframe_half(sh); i++)
            p[(size_t)sw * sh + 2 * i] = 90, p[(size_t)sw * sh + 2 * i + 1] = 160;
        for (unsigned f = 1; f <= 4; f++) {
            unsigned dw, dh;
            vframe_scaled_size(sw, sh, f, &dw, &dh);
            uint8_t *d = malloc(nv12_size(dw, dh));
            vframe_downscale_nv12(p, sw, sh, f, d);
            for (size_t i = 0; i < (size_t)dw * dh; i++)
                assert(d[i] == 77);
            for (size_t i = 0; i < (size_t)vframe_half(dw) * vframe_half(dh); i++)
                assert(d[(size_t)dw * dh + 2 * i] == 90 && d[(size_t)dw * dh + 2 * i + 1] == 160);
            free(d);
        }
        free(p);
    }

    // The synthetic gradient at 1280x720, f 2: luma (x + 2y) & 255 -> mean of a 2x2 block.
    uint8_t *g = synth(1280, 720);
    uint8_t *d = malloc(nv12_size(640, 360));
    vframe_downscale_nv12(g, 1280, 720, 2, d);
    for (unsigned y = 0; y < 360; y++)
        for (unsigned x = 0; x < 640; x++) {
            unsigned sum = 0;
            for (unsigned j = 0; j < 2; j++)
                for (unsigned i = 0; i < 2; i++)
                    sum += ((2 * x + i) + 2 * (2 * y + j)) & 255;
            assert(d[(size_t)y * 640 + x] == (sum + 2) / 4);
        }
    // Chroma: Cb = 16 + (cx & 127): the mean of 2 neighbours in x and their copies in y.
    for (unsigned y = 0; y < 180; y++)
        for (unsigned x = 0; x < 320; x++) {
            const unsigned cb = (unsigned)(16 + ((2 * x) & 127)) + (unsigned)(16 + ((2 * x + 1) & 127));
            const unsigned cr = (unsigned)(200 - ((2 * y) & 127)) + (unsigned)(200 - ((2 * y + 1) & 127));
            assert(d[640 * 360 + (size_t)y * 640 + 2 * x] == (2 * cb + 2) / 4);
            assert(d[640 * 360 + (size_t)y * 640 + 2 * x + 1] == (2 * cr + 2) / 4);
        }
    free(d);
    free(g);
    puts("video frame: box downscale exact on a 4x4 picture, uniform at f 1-4 on 720p/1080p/854x480/33x17, "
         "gradient 1280x720 -> 640x360 luma and chroma exact passed");
}

static void convert_values(void)
{
    // Limited-range BT.601 reference points: black, white, mid grey, and the primaries' extremes.
    const uint8_t y[2] = {16, 235}, uv[2] = {128, 128};
    uint8_t rgba[8];
    vframe_nv12_to_rgba(y, 2, uv, 2, 2, 1, rgba);
    assert(rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255);
    assert(rgba[4] == 255 && rgba[5] == 255 && rgba[6] == 255 && rgba[7] == 255);
    const uint8_t red_y[2] = {81, 81}, red_uv[2] = {90, 240}; // BT.601 limited red
    vframe_nv12_to_rgba(red_y, 2, red_uv, 2, 2, 1, rgba);
    assert(rgba[0] >= 250 && rgba[1] <= 4 && rgba[2] <= 4);
    const uint8_t blue_y[2] = {41, 41}, blue_uv[2] = {240, 110};
    vframe_nv12_to_rgba(blue_y, 2, blue_uv, 2, 2, 1, rgba);
    assert(rgba[0] <= 4 && rgba[1] <= 4 && rgba[2] >= 250);
    puts("video frame: NV12 -> RGBA (BT.601 limited): black, white, red, blue passed");
}

static void pacing(void)
{
    assert(vframe_pace_ok(-1, 0, VFRAME_MIN_INTERVAL_MS));
    assert(!vframe_pace_ok(1000, 1066, VFRAME_MIN_INTERVAL_MS));
    assert(vframe_pace_ok(1000, 1067, VFRAME_MIN_INTERVAL_MS));
    assert(vframe_pace_ok(1000, 900, VFRAME_MIN_INTERVAL_MS)); // a clock that went back never blocks
    // 60 fps of requests for one second: 15 frames pass.
    int64_t last = -1;
    int sent = 0;
    for (int64_t t = 0; t < 1000; t += 16)
        if (vframe_pace_ok(last, t, VFRAME_MIN_INTERVAL_MS))
            last = t, sent++;
    assert(sent <= 15 && sent >= 12);
    printf("video frame: pace backstop passed (%d of 63 requests in 1 s at 60 Hz served)\n", sent);
}

// The core's reply, read back as the app reads it, for each source size.
static void end_to_end(void)
{
    const unsigned src[][2] = {{320, 180}, {1280, 720}, {1920, 1080}, {854, 480}};
    for (size_t k = 0; k < 4; k++) {
        const unsigned sw = src[k][0], sh = src[k][1];
        uint8_t *pic = synth(sw, sh);
        const size_t cap = vframe_reply_bound(sw, sh, 0, 0); // no bound named: a tile's
        uint8_t *reply = malloc(cap);
        const size_t n = vframe_build_reply(pic, sw, sh, 1, 42 + k, 1234, 0, 0, reply, cap);
        assert(n == cap);
        assert(vframe_build_reply(pic, sw, sh, 1, 1, 1, 0, 0, reply, cap - 1) == 0); // too small: nothing
        vframe_header h;
        assert(vframe_header_decode(reply, n, VFRAME_MAX_PAYLOAD, &h) == VFRAME_OK);
        assert(h.seq == 42 + k && h.at_ms == 1234 && (h.flags & VFRAME_FLAG_KEYFRAME));
        assert(h.src_width == sw && h.src_height == sh);
        assert(h.width <= VFRAME_TILE_MAX_W && h.height <= VFRAME_TILE_MAX_H);
        assert(!!(h.flags & VFRAME_FLAG_SCALED) == (h.width != sw));
        // The payload is exactly the downscale of the picture.
        const unsigned f = vframe_scale_factor(sw, sh, VFRAME_TILE_MAX_W, VFRAME_TILE_MAX_H);
        uint8_t *want = malloc(nv12_size(h.width, h.height));
        vframe_downscale_nv12(pic, sw, sh, f, want);
        assert(memcmp(want, reply + VFRAME_HEADER, h.payload) == 0);
        // And it converts.
        uint8_t *rgba = malloc((size_t)h.width * h.height * 4);
        const uint8_t *yp = reply + VFRAME_HEADER;
        vframe_nv12_to_rgba(yp, h.y_stride, yp + (size_t)h.y_stride * h.height, h.uv_stride, h.width, h.height, rgba);
        for (size_t i = 0; i < (size_t)h.width * h.height; i++)
            assert(rgba[4 * i + 3] == 255);
        printf("video frame: %ux%u source -> %ux%u NV12, %zu bytes a frame (header %d + payload %u), %.2f MB/s at 15 fps\n",
               sw, sh, h.width, h.height, n, VFRAME_HEADER, h.payload, n * 15.0 / 1e6);
        free(rgba);
        free(want);
        free(reply);
        free(pic);
    }
    // The smallest acceptable format the app may ask for (max 480x270).
    const size_t small720 = vframe_reply_bound(1280, 720, 480, 270), small1080 = vframe_reply_bound(1920, 1080, 480, 270);
    printf("video frame: with max_w=480&max_h=270: 720p -> %zu bytes, 1080p -> %zu bytes a frame\n", small720, small1080);
    assert(small720 == VFRAME_HEADER + (size_t)426 * 240 * 3 / 2 && small1080 == VFRAME_HEADER + (size_t)480 * 270 * 3 / 2);
    // An invalid picture builds nothing.
    uint8_t tiny[64];
    assert(vframe_build_reply(NULL, 16, 16, 0, 1, 0, 0, 0, tiny, sizeof tiny) == 0);
    assert(vframe_build_reply(tiny, 0, 16, 0, 1, 0, 0, 0, tiny, sizeof tiny) == 0);
    assert(vframe_build_reply(tiny, 2000, 16, 0, 1, 0, 0, 0, tiny, sizeof tiny) == 0);
    puts("video frame: core reply -> app decode + convert end to end passed");
}

int main(void)
{
    header_round_trip();
    scale_maths();
    downscale_values();
    convert_values();
    pacing();
    end_to_end();
    puts("video frame: all passed");
    return 0;
}
