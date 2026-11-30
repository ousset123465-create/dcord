// SPDX-License-Identifier: AGPL-3.0-or-later
// Host test for src/video_rtp.c: synthetic RTP in, Annex-B access units out.
//   cc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -Isrc
//      tests/video_rtp.c src/video_rtp.c -o video-rtp-test && ./video-rtp-test
#include "video_rtp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        checks++;                                                                        \
        if (!(c)) {                                                                      \
            failures++;                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                 \
        }                                                                                \
    } while (0)

// ---- frame capture ----
#define MAX_FRAMES 16
static struct {
    uint8_t data[8192];
    size_t len;
    uint32_t ts;
    int key;
    unsigned nals;
} got[MAX_FRAMES];
static int n_got;

static void on_frame(void *user, const vrtp_frame *f)
{
    (void)user;
    if (n_got < MAX_FRAMES && f->len <= sizeof got[0].data) {
        memcpy(got[n_got].data, f->data, f->len);
        got[n_got].len = f->len;
        got[n_got].ts = f->ts;
        got[n_got].key = f->keyframe;
        got[n_got].nals = f->nals;
    }
    n_got++;
}

// ---- packet building ----
#define SSRC 0x11223344u
static size_t rtp(uint8_t *out, uint16_t seq, uint32_t ts, int marker, const uint8_t *pl, size_t n)
{
    out[0] = 0x80;
    out[1] = (uint8_t)(VRTP_PT_H264 | (marker ? 0x80 : 0));
    out[2] = (uint8_t)(seq >> 8), out[3] = (uint8_t)seq;
    out[4] = (uint8_t)(ts >> 24), out[5] = (uint8_t)(ts >> 16), out[6] = (uint8_t)(ts >> 8), out[7] = (uint8_t)ts;
    out[8] = 0x11, out[9] = 0x22, out[10] = 0x33, out[11] = 0x44;
    memcpy(out + 12, pl, n);
    return 12 + n;
}

static int64_t clock_ms = 1000;
static void feed(vrtp_rx *r, uint16_t seq, uint32_t ts, int marker, const uint8_t *pl, size_t n)
{
    uint8_t pkt[1600];
    size_t len = rtp(pkt, seq, ts, marker, pl, n);
    vrtp_hdr h;
    CHECK(vrtp_parse(pkt, len, &h) == 0);
    CHECK(h.seq == seq && h.ts == ts && h.marker == (marker != 0) && h.ssrc == SSRC && h.pt == VRTP_PT_H264);
    vrtp_push(r, &h, pkt + h.off, clock_ms);
}

// Fills a NAL: header byte then a counting pattern.
static void make_nal(uint8_t *nal, size_t n, uint8_t header, uint8_t seed)
{
    nal[0] = header;
    for (size_t i = 1; i < n; i++)
        nal[i] = (uint8_t)(seed + i);
}

// Expected Annex-B for a list of NALs.
static size_t annexb(uint8_t *out, const uint8_t *const *nals, const size_t *lens, int count)
{
    size_t o = 0;
    for (int i = 0; i < count; i++) {
        out[o++] = 0, out[o++] = 0, out[o++] = 0, out[o++] = 1;
        memcpy(out + o, nals[i], lens[i]);
        o += lens[i];
    }
    return o;
}

// FU-A fragments of one NAL into 3 payloads (nal[0] dropped, header rebuilt from indicator+FU header).
static void fu3(const uint8_t *nal, size_t n, uint8_t frag[3][600], size_t flen[3])
{
    size_t body = n - 1, a = body / 3, b = body / 3, c = body - a - b;
    size_t sizes[3] = {a, b, c}, off = 1;
    for (int i = 0; i < 3; i++) {
        frag[i][0] = (uint8_t)((nal[0] & 0xe0) | 28);
        frag[i][1] = (uint8_t)((i == 0 ? 0x80 : 0) | (i == 2 ? 0x40 : 0) | (nal[0] & 0x1f));
        memcpy(frag[i] + 2, nal + off, sizes[i]);
        off += sizes[i];
        flen[i] = 2 + sizes[i];
    }
}

static void test_single_nal(void)
{
    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    uint8_t idr[40];
    make_nal(idr, sizeof idr, 0x65, 1); // NRI 3, type 5 (IDR)
    feed(&r, 100, 9000, 1, idr, sizeof idr);
    uint8_t want[64];
    const uint8_t *nals[] = {idr};
    size_t lens[] = {sizeof idr};
    size_t wn = annexb(want, nals, lens, 1);
    CHECK(n_got == 1);
    CHECK(got[0].len == wn && memcmp(got[0].data, want, wn) == 0);
    CHECK(got[0].key == 1 && got[0].ts == 9000 && got[0].nals == 1);
    CHECK(r.st.frames == 1 && r.st.keyframes == 1);
    CHECK(!vrtp_take_keyframe_request(&r, clock_ms)); // a keyframe came first: nothing to ask
    printf("ok   single NAL -> 1 AU, %zu bytes, 4-byte start code, keyframe\n", got[0].len);
    vrtp_free(&r);
}

static void test_stap_a(void)
{
    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    uint8_t sps[12], pps[5], idr[30], stap[64];
    make_nal(sps, sizeof sps, 0x67, 10);
    make_nal(pps, sizeof pps, 0x68, 20);
    make_nal(idr, sizeof idr, 0x65, 30);
    size_t o = 0;
    stap[o++] = 0x78; // F=0 NRI=3 type 24
    stap[o++] = 0, stap[o++] = sizeof sps;
    memcpy(stap + o, sps, sizeof sps), o += sizeof sps;
    stap[o++] = 0, stap[o++] = sizeof pps;
    memcpy(stap + o, pps, sizeof pps), o += sizeof pps;
    feed(&r, 7, 3000, 0, stap, o);
    CHECK(n_got == 0); // no marker yet
    feed(&r, 8, 3000, 1, idr, sizeof idr);
    uint8_t want[128];
    const uint8_t *nals[] = {sps, pps, idr};
    size_t lens[] = {sizeof sps, sizeof pps, sizeof idr};
    size_t wn = annexb(want, nals, lens, 3);
    CHECK(n_got == 1);
    CHECK(got[0].len == wn && memcmp(got[0].data, want, wn) == 0);
    CHECK(got[0].nals == 3 && got[0].key == 1);
    printf("ok   STAP-A(SPS,PPS) + IDR -> 1 AU, 3 NALs each behind 00 00 00 01, %zu bytes\n", got[0].len);

    // A STAP-A whose size runs past the packet is malformed: the unit is dropped.
    uint8_t bad[] = {0x78, 0x00, 0x40, 0x67, 0x01};
    feed(&r, 9, 6000, 1, bad, sizeof bad);
    CHECK(n_got == 1 && r.st.malformed == 1 && r.st.dropped_frames == 1);
    printf("ok   malformed STAP-A -> dropped (malformed %u, dropped %u)\n", r.st.malformed, r.st.dropped_frames);
    vrtp_free(&r);
}

static void test_fu_a_in_order_and_reordered(void)
{
    uint8_t idr[901];
    make_nal(idr, sizeof idr, 0x65, 77);
    uint8_t frag[3][600];
    size_t flen[3];
    fu3(idr, sizeof idr, frag, flen);
    uint8_t want[1024];
    const uint8_t *nals[] = {idr};
    size_t lens[] = {sizeof idr};
    size_t wn = annexb(want, nals, lens, 1);

    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    feed(&r, 200, 1000, 0, frag[0], flen[0]);
    feed(&r, 201, 1000, 0, frag[1], flen[1]);
    feed(&r, 202, 1000, 1, frag[2], flen[2]);
    CHECK(n_got == 1 && got[0].len == wn && memcmp(got[0].data, want, wn) == 0 && got[0].key);
    printf("ok   FU-A over 3 packets -> NAL header rebuilt (0x%02x), %zu bytes match\n", got[0].data[4], got[0].len);
    vrtp_free(&r);

    // Same fragments arriving 1st, 3rd, 3rd again (duplicate while buffered), 2nd, 2nd again (late).
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    feed(&r, 400, 2000, 0, frag[0], flen[0]);  // seq 400 in order (sets next)
    feed(&r, 402, 2000, 1, frag[2], flen[2]);  // the end, early
    CHECK(n_got == 0 && r.buffered == 1);
    feed(&r, 402, 2000, 1, frag[2], flen[2]);  // duplicate while buffered
    CHECK(r.st.duplicates == 1);
    feed(&r, 401, 2000, 0, frag[1], flen[1]);  // the gap fills: all three go
    CHECK(n_got == 1 && got[0].len == wn && memcmp(got[0].data, want, wn) == 0);
    feed(&r, 401, 2000, 0, frag[1], flen[1]);  // a late duplicate after the frame went out
    CHECK(r.st.late == 1 && n_got == 1 && r.buffered == 0);
    printf("ok   out-of-order (400,402,402dup,401,401late) -> 1 AU identical, duplicates %u, late %u\n",
           r.st.duplicates, r.st.late);
    vrtp_free(&r);
}

static void test_gap_and_keyframe_request(void)
{
    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    clock_ms = 5000;

    // The stream starts mid-GOP: a P frame (type 1) first. Dropped, and a keyframe is asked for.
    uint8_t p1[50];
    make_nal(p1, sizeof p1, 0x41, 3);
    feed(&r, 10, 100, 1, p1, sizeof p1);
    CHECK(n_got == 0 && r.st.dropped_frames == 1);
    CHECK(vrtp_take_keyframe_request(&r, clock_ms) == 1);
    CHECK(vrtp_take_keyframe_request(&r, clock_ms) == 0); // once
    printf("ok   start on a P frame -> dropped, PLI requested once (requests %u)\n", r.st.pli_requests);

    // The IDR arrives: it goes out.
    uint8_t idr[60];
    make_nal(idr, sizeof idr, 0x65, 9);
    feed(&r, 11, 200, 1, idr, sizeof idr);
    CHECK(n_got == 1 && got[0].key);

    // A P frame in 3 FU-A fragments whose middle never comes.
    uint8_t p2[301];
    make_nal(p2, sizeof p2, 0x41, 5);
    uint8_t frag[3][600];
    size_t flen[3];
    fu3(p2, sizeof p2, frag, flen);
    feed(&r, 12, 300, 0, frag[0], flen[0]);
    feed(&r, 14, 300, 1, frag[2], flen[2]);
    vrtp_poll(&r, clock_ms + VRTP_GAP_MS - 1); // not long enough yet
    CHECK(r.st.lost == 0 && n_got == 1);
    vrtp_poll(&r, clock_ms + VRTP_GAP_MS); // seq 13 is given up
    CHECK(r.st.lost == 1 && n_got == 1 && r.buffered == 0);
    CHECK(r.st.dropped_frames == 2);
    // Rate limit: the last request was at clock_ms, so not yet...
    CHECK(vrtp_take_keyframe_request(&r, clock_ms + VRTP_GAP_MS) == 0);
    // ...but once VRTP_PLI_MIN_MS has passed.
    CHECK(vrtp_take_keyframe_request(&r, clock_ms + VRTP_PLI_MIN_MS) == 1);
    printf("ok   gap (seq 13 lost) -> waited %d ms, AU dropped, PLI after rate limit (requests %u)\n",
           VRTP_GAP_MS, r.st.pli_requests);

    // A complete P frame after the loss is still dropped: its references are gone.
    feed(&r, 15, 400, 1, p1, sizeof p1);
    CHECK(n_got == 1 && r.st.dropped_frames == 3);
    // The next IDR restores output.
    feed(&r, 16, 500, 1, idr, sizeof idr);
    CHECK(n_got == 2 && got[1].key && got[1].ts == 500);
    // Then P frames go out again.
    feed(&r, 17, 600, 1, p1, sizeof p1);
    CHECK(n_got == 3 && !got[2].key);
    printf("ok   after loss: P dropped until IDR, then P resumes (frames %u, keyframes %u, dropped %u)\n",
           r.st.frames, r.st.keyframes, r.st.dropped_frames);
    vrtp_free(&r);
}

static void test_gap_at_unit_start(void)
{
    // The lost packet is the first of a keyframe (its STAP-A with SPS/PPS): the IDR slice that
    // follows must not go out as a keyframe without them.
    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    clock_ms = 9000;
    uint8_t idr[20];
    make_nal(idr, sizeof idr, 0x65, 2);
    feed(&r, 1, 100, 1, idr, sizeof idr);
    CHECK(n_got == 1);
    feed(&r, 3, 200, 1, idr, sizeof idr); // seq 2 (the STAP-A) lost
    vrtp_poll(&r, clock_ms + VRTP_GAP_MS);
    CHECK(n_got == 1 && r.st.lost == 1);
    printf("ok   gap at a unit's start -> that unit is dropped too (lost %u, dropped %u)\n", r.st.lost,
           r.st.dropped_frames);
    vrtp_free(&r);
}

static void test_wrap_and_reset(void)
{
    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    uint8_t idr[901];
    make_nal(idr, sizeof idr, 0x65, 1);
    uint8_t frag[3][600];
    size_t flen[3];
    fu3(idr, sizeof idr, frag, flen);
    feed(&r, 65535, 7, 0, frag[0], flen[0]);
    feed(&r, 1, 7, 1, frag[2], flen[2]);
    feed(&r, 0, 7, 0, frag[1], flen[1]);
    CHECK(n_got == 1 && got[0].len == 4 + sizeof idr);
    printf("ok   sequence wrap 65535 -> 0 -> 1 (out of order) -> 1 AU\n");
    // A jump past the window starts over and asks for a keyframe.
    uint8_t p1[10];
    make_nal(p1, sizeof p1, 0x41, 1);
    feed(&r, 2000, 99, 1, p1, sizeof p1);
    CHECK(r.st.resets == 1 && n_got == 1 && vrtp_take_keyframe_request(&r, clock_ms));
    printf("ok   jump of %d > window %d -> reset, P dropped, PLI\n", 1999, VRTP_SLOTS);
    vrtp_free(&r);
}

static void test_fu_a_malformed(void)
{
    vrtp_rx r;
    CHECK(vrtp_init(&r, SSRC, on_frame, NULL) == 0);
    n_got = 0;
    uint8_t mid[] = {0x7c, 0x05, 1, 2, 3}; // FU-A middle with no start
    feed(&r, 50, 1, 1, mid, sizeof mid);
    uint8_t both[] = {0x7c, 0xc5, 1, 2}; // S and E together
    feed(&r, 51, 2, 1, both, sizeof both);
    uint8_t stapb[] = {0x79, 0, 0}; // STAP-B: not in packetization-mode 1
    feed(&r, 52, 3, 1, stapb, sizeof stapb);
    CHECK(n_got == 0 && r.st.malformed == 3 && r.st.dropped_frames == 3);
    printf("ok   FU-A without start, FU-A S+E, STAP-B -> all dropped (malformed %u)\n", r.st.malformed);
    vrtp_free(&r);
}

static void test_parse_rtx_rtcp(void)
{
    // Extension (one word) and 4 bytes of padding.
    uint8_t p[] = {0xb0, 0xe5, 0x12, 0x34, 0, 0, 0, 9, 0xaa, 0xbb, 0xcc, 0xdd, 0xbe, 0xde, 0, 1, 0x10, 0xff, 0, 0,
                   0x00, 0x2a, 0x65, 0x01, 0, 0, 0, 4};
    vrtp_hdr h;
    CHECK(vrtp_parse(p, sizeof p, &h) == 0);
    CHECK(h.pt == 101 && h.marker && h.seq == 0x1234 && h.ts == 9 && h.ssrc == 0xaabbccdd);
    CHECK(h.off == 20 && h.len == 4);
    CHECK(vrtp_rtx_unwrap(p, &h) == 0 && h.seq == 0x002a && h.off == 22 && h.len == 2 && p[h.off] == 0x65);
    uint8_t shortp[] = {0x80, 0x65, 0, 1};
    CHECK(vrtp_parse(shortp, sizeof shortp, &h) != 0);
    printf("ok   RTP parse (extension + padding), RTX unwrap OSN 0x%04x\n", h.seq);

    uint8_t pli[12];
    CHECK(vrtp_build_pli(pli, 0x01020304, 0xa0b0c0d0) == 12);
    const uint8_t want_pli[] = {0x81, 206, 0, 2, 1, 2, 3, 4, 0xa0, 0xb0, 0xc0, 0xd0};
    CHECK(memcmp(pli, want_pli, 12) == 0);
    uint8_t fir[20];
    CHECK(vrtp_build_fir(fir, 1, 0xa0b0c0d0, 7) == 20);
    CHECK(fir[0] == 0x84 && fir[1] == 206 && fir[3] == 4 && fir[12] == 0xa0 && fir[16] == 7);
    printf("ok   PLI = 81 ce 00 02 | sender | media ; FIR 20 bytes\n");
}

int main(void)
{
    test_single_nal();
    test_stap_a();
    test_fu_a_in_order_and_reordered();
    test_gap_and_keyframe_request();
    test_gap_at_unit_start();
    test_wrap_and_reset();
    test_fu_a_malformed();
    test_parse_rtx_rtcp();
    printf("%s: %d checks, %d failed\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
