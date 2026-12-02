// SPDX-License-Identifier: AGPL-3.0-or-later
// Which way up (src/video_orient.h, video_rtp.c, video_frame.h): the RTP video-orientation byte,
// the SEI display orientation, how long an orientation holds, and the turn itself: a portrait
// picture stays upright, a landscape one is untouched, 90 / 180 / 270 and mirrored come out right.
// gcc -std=gnu11 -Isrc tests/video_orient.c src/video_rtp.c
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "video_frame.h"
#include "video_rtp.h"

static void flags(void)
{
    assert(vorient_from_cvo(0) == 0 && vorient_from_cvo(1) == 1 && vorient_from_cvo(2) == 2 && vorient_from_cvo(3) == 3);
    assert(vorient_from_cvo(0x08 | 3) == 3); // C (which camera) is not a turn
    assert(vorient_from_cvo(0x31) == -1);    // not a video-orientation byte
    char list[80];
    // abs-send-time (3 bytes), transport-cc (2), orientation 270, padding
    const uint8_t ext[12] = {0x22, 9, 8, 7, 0x31, 0xaa, 0xbb, 0x40, 0x03, 0, 0, 0};
    assert(vorient_from_rtp_ext(ext, sizeof ext, list, sizeof list) == 3);
    assert(!strcmp(list, "2(3)=09 3(2)=aa 4(1)=03"));
    const uint8_t chrome[4] = {0xd0, 0x01, 0, 0};
    assert(vorient_from_rtp_ext(chrome, 4, NULL, 0) == 1);
    const uint8_t other[4] = {0x60, 0x01, 0, 0}; // id 6: video-content-type, not ours
    assert(vorient_from_rtp_ext(other, 4, NULL, 0) == -1);
    const uint8_t cut[2] = {0x42, 1}; // longer than the block
    assert(vorient_from_rtp_ext(cut, 2, NULL, 0) == -1);
    // SEI payload 47: cancel 0, flips 00, anticlockwise 90 degrees (0x4000) -> 270 clockwise
    uint8_t sei[] = {0, 0, 0, 1, 6, 47, 3, 0, 0, 0, 0x80, 0, 0, 1, 0x65, 1};
    const unsigned acw = 0x4000;
    sei[7] = (uint8_t)(acw >> 11), sei[8] = (uint8_t)(acw >> 3), sei[9] = (uint8_t)(acw << 5);
    assert(vorient_from_sei(sei, sizeof sei) == 3);
    sei[7] = (uint8_t)(0xC000 >> 11); // 270 anticlockwise -> 90 clockwise
    assert(vorient_from_sei(sei, sizeof sei) == 1);
    sei[7] = 0x40; // hor_flip alone
    assert(vorient_from_sei(sei, sizeof sei) == (int)VORIENT_MIRROR);
    sei[7] = 0x20; // ver_flip = mirrored half turn
    assert(vorient_from_sei(sei, sizeof sei) == (int)(VORIENT_MIRROR | 2));
    sei[7] = 0x80; // cancelled
    assert(vorient_from_sei(sei, sizeof sei) == -1);
    const uint8_t idr[] = {0, 0, 0, 1, 0x65, 47, 3, 0};
    assert(vorient_from_sei(idr, sizeof idr) == -1);
    puts("video orient: CVO 0/90/180/270, extension ids, SEI anticlockwise and flips, malformed input passed");
}

static int frames, last_orient;
static void on_frame(void *u, const vrtp_frame *f)
{
    (void)u;
    frames++;
    last_orient = f->orient;
}

static void push(vrtp_rx *r, uint16_t seq, uint32_t ts, int cvo)
{
    uint8_t p[64] = {0x80, 101 | 0x80, (uint8_t)(seq >> 8), (uint8_t)seq, 0, 0, (uint8_t)(ts >> 8), (uint8_t)ts, 0, 0, 0, 7};
    size_t n = 12;
    if (cvo >= 0) {
        p[0] |= 0x10;
        const uint8_t e[8] = {0xbe, 0xde, 0, 1, 0x40, (uint8_t)cvo, 0, 0};
        memcpy(p + n, e, 8);
        n += 8;
    }
    p[n++] = 0x65, p[n++] = 0x11, p[n++] = 0x22;
    vrtp_hdr h;
    assert(vrtp_parse(p, n, &h) == 0 && h.len == 3 && h.orient == (cvo >= 0 ? cvo : -1));
    vrtp_push(r, &h, p + h.off, 0);
}

static void sticky(void)
{
    vrtp_rx r;
    assert(vrtp_init(&r, 7, on_frame, NULL) == 0);
    push(&r, 1, 100, -1);
    assert(frames == 1 && last_orient == -1); // never said
    push(&r, 2, 200, 3);
    assert(frames == 2 && last_orient == 3);
    push(&r, 3, 300, -1);
    assert(last_orient == 3); // holds until the sender says otherwise
    push(&r, 5, 500, 0);      // ahead of a gap: not applied before its turn
    assert(frames == 3 && last_orient == 3);
    push(&r, 4, 400, 1);
    assert(frames == 5 && last_orient == 0);
    vrtp_free(&r);
    puts("video orient: per-unit, in sequence order, sticky, back to 0 when the phone turns passed");
}

// A w x h picture whose luma names its corner: top-left 40, top-right 90, bottom-left 140, bottom-right 200.
static uint8_t *corners(unsigned w, unsigned h)
{
    uint8_t *p = malloc((size_t)w * h * 3 / 2);
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            p[(size_t)y * w + x] = (uint8_t)(y < h / 2 ? (x < w / 2 ? 40 : 90) : (x < w / 2 ? 140 : 200));
    uint8_t *uv = p + (size_t)w * h;
    for (unsigned y = 0; y < h / 2; y++)
        for (unsigned x = 0; x < w / 2; x++) {
            uv[(size_t)y * w + 2 * x] = (uint8_t)(y < h / 4 ? (x < w / 4 ? 40 : 90) : (x < w / 4 ? 140 : 200));
            uv[(size_t)y * w + 2 * x + 1] = 128;
        }
    return p;
}

static void check(unsigned sw, unsigned sh, unsigned orient, unsigned ew, unsigned eh, int tl, int tr, int bl, int br)
{
    uint8_t *pic = corners(sw, sh);
    const size_t cap = vframe_reply_bound(sw, sh, 0, 0);
    assert(cap && cap <= VFRAME_HEADER + VFRAME_MAX_PAYLOAD);
    uint8_t *out = malloc(cap);
    const size_t n = vframe_build_reply(pic, sw, sh, VFRAME_PIC(1, orient), 5, 6, 0, 0, out, cap);
    vframe_header h;
    assert(n && vframe_header_decode(out, n, VFRAME_MAX_PAYLOAD, &h) == VFRAME_OK);
    assert(h.width == ew && h.height == eh && (h.flags & VFRAME_FLAG_KEYFRAME));
    unsigned uw, uh;
    vorient_size(orient, sw, sh, &uw, &uh);
    assert(h.src_width == uw && h.src_height == uh);
    assert((h.flags & VFRAME_FLAG_ORIENT) >> VFRAME_FLAG_ORIENT_SHIFT == orient && vframe_orient_todo(&h) == 0);
    assert(!orient == !(h.flags & VFRAME_FLAG_UPRIGHT));
    const uint8_t *y = out + VFRAME_HEADER, *c = y + (size_t)ew * eh;
    const unsigned x0 = ew / 8, x1 = ew - 1 - ew / 8, y0 = eh / 8, y1 = eh - 1 - eh / 8;
    assert(y[y0 * ew + x0] == tl && y[y0 * ew + x1] == tr && y[y1 * ew + x0] == bl && y[y1 * ew + x1] == br);
    const unsigned cs = h.uv_stride, cw = cs / 2, ch = vframe_half(eh); // the colour turns with the picture
    assert(c[(ch / 8) * cs + 2 * (cw / 8)] == tl && c[(ch / 8) * cs + 2 * (cw - 1 - cw / 8)] == tr);
    assert(c[(ch - 1 - ch / 8) * cs + 2 * (cw / 8)] == bl && c[(ch - 1 - ch / 8) * cs + 2 * (cw - 1 - cw / 8)] == br);
    printf("video orient: %ux%u turn %3d%s -> %ux%u sent, corners %d %d / %d %d\n", sw, sh, vorient_degrees(orient),
           orient & VORIENT_MIRROR ? " mirrored" : "", ew, eh, tl, tr, bl, br);
    free(pic);
    free(out);
}

int main(void)
{
    flags();
    sticky();
    check(1080, 1920, 0, 360, 640, 40, 90, 140, 200); // a real portrait: upright already, as sharp as a landscape
    check(1920, 1080, 0, 640, 360, 40, 90, 140, 200); // landscape: untouched
    check(1280, 720, 1, 360, 640, 140, 40, 200, 90);  // a phone held upright: 90 clockwise
    check(1280, 720, 3, 360, 640, 90, 200, 40, 140);  // held the other way: 270
    check(1280, 720, 2, 640, 360, 200, 140, 90, 40);  // upside down
    check(320, 180, 1, 180, 320, 140, 40, 200, 90);   // not scaled (factor 1)
    check(320, 180, VORIENT_MIRROR, 320, 180, 90, 40, 200, 140);
    // No picture outside the decoder's bound, either way round.
    assert(vframe_source_ok(1088, 1920) && !vframe_source_ok(1200, 1920) && !vframe_source_ok(2000, 16) && !vframe_source_ok(0, 9));
    // A thumbnail's bound (160x90) for a portrait: 90x160, not 45x80.
    unsigned w = 160, h = 90;
    vframe_bound_for(720, 1280, 0, &w, &h);
    assert(w == 90 && h == 160);
    w = 160, h = 90;
    vframe_bound_for(1280, 720, 1, &w, &h);
    assert(w == 160 && h == 90);
    puts("video orient: all passed");
    return 0;
}
