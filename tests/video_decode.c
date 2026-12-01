// SPDX-License-Identifier: AGPL-3.0-or-later
// Host check of the core's H.264 decode (src/video_decode.c, docs/INAPP-VIDEO-PLAYER-DESIGN.md
// Phase 2a) with FFmpeg's decoder, on real encoder output:
//   - the files given as arguments (tests/data/video-320x180-*.h264: x264 High and OpenH264
//     Constrained Baseline) and, when present, a console dump of real Discord video
//     (DCORD_VIDEO_REAL_H264=<path>, default /tmp/dg/video-1796107735-ssrc16902.h264; access
//     units from its .idx when there is one);
//   - per stream: pictures out > 0, their size equals the SPS's, no decoder errors, FNV-1a hashes
//     of the first 3 NV12 pictures equal over two runs and with 2 frame threads (and equal pinned
//     values for the committed vectors), a stream entered mid-GOP drops every unit until the next
//     keyframe and then gives the very picture the clean run gave, ms per frame printed;
//   - the decoder cap, the latest-wins ring, the decoded-frame dump (Y4M + PGM).
// Exit 0 only when every check passed.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "video_decode.h"
#include "video_dump.h"

static unsigned checks, failures;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(c)) {                                                                                \
            failures++;                                                                            \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                  \
        }                                                                                          \
    } while (0)

// ---- input -----------------------------------------------------------------------------------
typedef struct {
    uint8_t *b;
    size_t n;
} buf;
typedef struct {
    size_t off, len;
} unit;

static buf read_file(const char *path)
{
    buf o = {0};
    FILE *f = fopen(path, "rb");
    if (!f)
        return o;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0 && (o.b = malloc((size_t)sz)) && fread(o.b, 1, (size_t)sz, f) == (size_t)sz)
        o.n = (size_t)sz;
    fclose(f);
    return o;
}

// Access units from the dump's index (frame offset bytes keyframe rtp_ts), if there is one.
static unsigned units_from_idx(const char *h264, size_t total, unit *u, unsigned max)
{
    char path[512];
    snprintf(path, sizeof path, "%s", h264);
    char *dot = strrchr(path, '.');
    if (!dot || strcmp(dot, ".h264") != 0)
        return 0;
    strcpy(dot, ".idx");
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[256];
    unsigned k = 0;
    while (k < max && fgets(line, sizeof line, f)) {
        unsigned fr, key, ts;
        size_t off, len;
        if (line[0] == '#' || sscanf(line, "%u %zu %zu %u %u", &fr, &off, &len, &key, &ts) != 5)
            continue;
        if (off + len > total)
            break;
        u[k++] = (unit){off, len};
    }
    fclose(f);
    return k;
}

// Splits Annex-B into access units: a new unit at AUD/SPS/PPS/SEI after a slice, or at a slice
// with first_mb_in_slice 0 after a slice (as tests/dave_video.c does).
static unsigned split_units(const uint8_t *b, size_t n, unit *u, unsigned max)
{
    unsigned m = 0;
    int vcl_seen = 0;
    for (size_t i = 0; i + 3 < n;) {
        if (!(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)) {
            i++;
            continue;
        }
        const size_t sc = i > 0 && b[i - 1] == 0 ? i - 1 : i;
        const unsigned t = b[i + 3] & 0x1f;
        const int vcl = t == 1 || t == 5;
        const int first_mb0 = vcl && i + 4 < n && (b[i + 4] & 0x80);
        if (!m || (vcl_seen && (t == 9 || t == 7 || t == 8 || t == 6 || first_mb0))) {
            if (m == max)
                break;
            if (m)
                u[m - 1].len = sc - u[m - 1].off;
            u[m++] = (unit){sc, 0};
            vcl_seen = 0;
        }
        vcl_seen |= vcl;
        i += 3;
    }
    if (m)
        u[m - 1].len = n - u[m - 1].off;
    return m;
}

static uint64_t fnv1a(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

// ---- one decode run ------------------------------------------------------------------------
#define MAX_PICS 4096
typedef struct {
    unsigned pics, keypics, w, h, size_mismatch;
    uint64_t hash[MAX_PICS];
    int key[MAX_PICS];
    vdec_stats st;
    double wall_ms;
} run;

static void take(vdec *d, const vdec_picture *pic, uint8_t **nv12, size_t *cap, run *r, unsigned want_w, unsigned want_h)
{
    if (*cap < pic->size) {
        *nv12 = realloc(*nv12, pic->size);
        *cap = pic->size;
    }
    CHECK(vdec_output(d, *nv12, *cap) == 0);
    CHECK(vdec_output(d, *nv12, pic->size - 1) == -1); // too small: refused
    if (pic->width != want_w || pic->height != want_h)
        r->size_mismatch++;
    r->w = pic->width;
    r->h = pic->height;
    if (r->pics < MAX_PICS) {
        r->hash[r->pics] = fnv1a(*nv12, pic->size);
        r->key[r->pics] = pic->keyframe;
    }
    r->pics++;
    r->keypics += pic->keyframe;
}

// Decodes units[order[i]] for i < n; flushes at the end.
static void decode_run(const buf *f, const unit *u, const unsigned *order, unsigned n, int threads, unsigned want_w,
                       unsigned want_h, run *r)
{
    memset(r, 0, sizeof *r);
    vdec *d = vdec_open(threads);
    CHECK(d != NULL);
    if (!d)
        return;
    uint8_t *nv12 = NULL;
    size_t cap = 0;
    const double t0 = now_ms();
    for (unsigned i = 0; i < n; i++) {
        const unit *a = &u[order[i]];
        vdec_picture pic;
        if (vdec_decode(d, f->b + a->off, a->len, order[i], &pic) == VDEC_FRAME)
            take(d, &pic, &nv12, &cap, r, want_w, want_h);
    }
    vdec_picture pic;
    while (vdec_flush(d, &pic) == VDEC_FRAME)
        take(d, &pic, &nv12, &cap, r, want_w, want_h);
    r->wall_ms = now_ms() - t0;
    vdec_get_stats(d, &r->st);
    vdec_close(d);
    free(nv12);
}

// Pinned NV12 hashes of the first 3 pictures of the committed vectors (FFmpeg's H.264 decode is
// bit-exact by the standard; these change only if the vectors or the NV12 layout change).
static const struct {
    const char *name;
    uint64_t h[3];
} pinned[] = {
    {"video-320x180-high.h264", {0xff151ed776811cfeull, 0x4b41ff3083b594d5ull, 0x7856666a4f64687dull}},
    {"video-320x180-cbp.h264", {0x966c21baff2a3b86ull, 0xd4db3b3263963048ull, 0x03e471fd19a1f862ull}},
};

static int is_idr(const buf *f, const unit *a)
{
    return (vdec_nal_types(f->b + a->off, a->len) >> 5) & 1;
}

static void stream_checks(const char *path, int real)
{
    buf f = read_file(path);
    printf("%s: %s (%zu bytes)\n", real ? "real dump" : "vector", path, f.n);
    CHECK(f.n > 0);
    if (!f.n)
        return;
    static unit u[MAX_PICS];
    unsigned n = units_from_idx(path, f.n, u, MAX_PICS);
    const char *how = "index";
    if (!n) {
        n = split_units(f.b, f.n, u, MAX_PICS);
        how = "split";
    }
    unsigned idrs = 0, first_p = 0, next_idr = 0;
    for (unsigned i = 0; i < n; i++)
        if (is_idr(&f, &u[i]))
            idrs++;
    printf("  %u access units (%s), %u with an IDR\n", n, how, idrs);
    CHECK(n > 1 && idrs > 0 && is_idr(&f, &u[0]));

    vdec_sps sps;
    CHECK(vdec_sps_parse(f.b + u[0].off, u[0].len, &sps) == 0);
    printf("  SPS: profile_idc %u constraints 0x%02x level_idc %u, chroma %u, %u-bit, %ux%u\n", sps.profile,
           sps.constraints, sps.level, sps.chroma_format_idc, sps.bit_depth_luma, sps.width, sps.height);

    static unsigned order[2 * MAX_PICS];
    for (unsigned i = 0; i < n; i++)
        order[i] = i;
    static run a, b, t2, mid;
    decode_run(&f, u, order, n, 1, sps.width, sps.height, &a);
    decode_run(&f, u, order, n, 1, sps.width, sps.height, &b);
    decode_run(&f, u, order, n, 2, sps.width, sps.height, &t2);
    const double ms = a.st.timed ? (double)a.st.total_us / a.st.timed / 1000.0 : 0;
    printf("  decoded %u pictures (%u key) %ux%u, errors %u, before key %u; decode %.3f ms/frame avg, %.3f max "
           "(%u calls), wall %.3f ms/frame incl. NV12\n",
           a.pics, a.keypics, a.w, a.h, a.st.errors, a.st.dropped_before_key, ms, a.st.max_us / 1000.0, a.st.timed,
           a.pics ? a.wall_ms / a.pics : 0);
    printf("  2 frame threads: %u pictures, wall %.3f ms/frame\n", t2.pics, t2.pics ? t2.wall_ms / t2.pics : 0);
    CHECK(a.pics > 0);
    CHECK(a.pics == n); // every unit is a picture (no frame lost in the decoder)
    CHECK(a.w == sps.width && a.h == sps.height && a.size_mismatch == 0);
    CHECK(a.st.errors == 0);
    CHECK(a.st.dropped_before_key == 0);
    CHECK(a.keypics == idrs);
    CHECK(a.st.decoded == a.pics);
    for (unsigned i = 0; i < 3 && i < a.pics; i++) {
        printf("  picture %u hash %016llx%s\n", i, (unsigned long long)a.hash[i], a.key[i] ? " (key)" : "");
        CHECK(a.hash[i] == b.hash[i]);  // deterministic over runs
        CHECK(a.hash[i] == t2.hash[i]); // and with frame threading
    }
    CHECK(a.pics == b.pics && a.pics == t2.pics);
    const char *base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    for (size_t k = 0; !real && k < sizeof pinned / sizeof *pinned; k++)
        if (strcmp(base, pinned[k].name) == 0)
            for (unsigned i = 0; i < 3; i++) {
                if (a.hash[i] != pinned[k].h[i])
                    printf("  pinned hash %u: expected %016llx\n", i, (unsigned long long)pinned[k].h[i]);
                CHECK(a.hash[i] == pinned[k].h[i]);
            }

    // Mid-GOP: start at the first P unit after a few frames, then the whole stream again; every
    // unit up to the next IDR is dropped, and the first picture after is the clean run's IDR.
    first_p = n > 6 ? 5 : 1;
    while (first_p < n && is_idr(&f, &u[first_p]))
        first_p++;
    CHECK(first_p < n);
    unsigned m = 0;
    for (unsigned i = first_p; i < n; i++)
        order[m++] = i;
    for (unsigned i = 0; i < n; i++)
        order[m++] = i;
    next_idr = first_p;
    while (next_idr < n && !is_idr(&f, &u[next_idr]))
        next_idr++;
    const unsigned expect_drops = next_idr - first_p; // to a later IDR, or to the appended stream's first
    unsigned clean_pic = 0; // the clean run's picture of that IDR (the first one: picture 0)
    if (next_idr < n) { // the k-th keyframe picture of the clean run, k = IDRs before next_idr
        unsigned k = 0;
        for (unsigned i = 0; i < next_idr; i++)
            k += is_idr(&f, &u[i]);
        for (unsigned i = 0, keys = 0; i < a.pics && i < MAX_PICS; i++)
            if (a.key[i] && keys++ == k) {
                clean_pic = i;
                break;
            }
    }
    decode_run(&f, u, order, m, 1, sps.width, sps.height, &mid);
    printf("  mid-GOP from unit %u: %u dropped before key (expected %u), then %u pictures; first %016llx "
           "(clean picture %u %016llx)\n",
           first_p, mid.st.dropped_before_key, expect_drops, mid.pics, (unsigned long long)mid.hash[0], clean_pic,
           (unsigned long long)a.hash[clean_pic]);
    CHECK(mid.st.dropped_before_key == expect_drops);
    CHECK(mid.st.errors == 0);
    CHECK(mid.pics == m - expect_drops);
    CHECK(mid.key[0] && mid.hash[0] == a.hash[clean_pic]);
    free(f.b);
}

// ---- the cap, the ring, the dump ----------------------------------------------------------
static void cap_checks(void)
{
    vdec *d[VDEC_MAX_DECODERS + 1];
    for (int i = 0; i < VDEC_MAX_DECODERS; i++) {
        d[i] = vdec_open(1);
        CHECK(d[i] != NULL);
    }
    CHECK(vdec_open_count() == VDEC_MAX_DECODERS);
    d[VDEC_MAX_DECODERS] = vdec_open(1);
    CHECK(d[VDEC_MAX_DECODERS] == NULL); // over the cap: refused
    vdec_close(d[0]);
    d[0] = vdec_open(4);
    CHECK(d[0] != NULL); // a slot freed
    // A P unit first: dropped, counted, nothing allocated for the codec.
    static const uint8_t p_unit[] = {0, 0, 0, 1, 0x41, 0x9a, 0x02, 0x03, 0x04};
    vdec_picture pic;
    CHECK(vdec_decode(d[0], p_unit, sizeof p_unit, 0, &pic) == VDEC_DROPPED);
    CHECK(vdec_waiting_key(d[0]));
    vdec_stats st;
    vdec_get_stats(d[0], &st);
    CHECK(st.dropped_before_key == 1 && st.units == 1 && st.decoded == 0);
    for (int i = 0; i < VDEC_MAX_DECODERS; i++)
        vdec_close(d[i]);
    CHECK(vdec_open_count() == 0);
    printf("decoder cap: %d open, the next refused, a closed slot reused: ok\n", VDEC_MAX_DECODERS);
}

static void ring_checks(void)
{
    vdec_ring r;
    vdec_ring_init(&r);
    vdec_ring_reset(&r, 42);
    uint8_t out[64];
    vdec_ring_info info;
    CHECK(vdec_ring_read(&r, 0, 0, out, sizeof out, &info) == 0); // empty
    vdec_picture p = {4, 2, vdec_nv12_size(4, 2), 1, 1000};
    CHECK(p.size == 12);
    for (int k = 1; k <= 3; k++) { // three frames published: the newest wins
        uint8_t *w = vdec_ring_begin(&r, p.size);
        CHECK(w != NULL);
        memset(w, k, p.size);
        p.pts = 1000 * k;
        vdec_ring_publish(&r, &p, k);
    }
    CHECK(vdec_ring_read(&r, 42, 0, out, sizeof out, &info) == 1);
    CHECK(info.seq == 3 && info.pts == 3000 && out[0] == 3 && info.size == 12 && info.width == 4);
    CHECK(vdec_ring_read(&r, 42, 3, out, sizeof out, &info) == 0); // nothing newer
    CHECK(vdec_ring_read(&r, 7, 0, out, sizeof out, &info) == 0);  // another owner
    CHECK(vdec_ring_read(&r, 0, 0, out, 4, &info) == -1 && info.size == 12); // too small: size given
    // Two readers hold two slots, the third is newest: the producer has no slot and drops.
    int newest = r.newest, other = (newest + 1) % VDEC_RING_SLOTS, third = (newest + 2) % VDEC_RING_SLOTS;
    r.s[other].readers = 1;
    r.s[third].readers = 1;
    CHECK(vdec_ring_begin(&r, p.size) == NULL && r.dropped == 1);
    r.s[third].readers = 0;
    uint8_t *w = vdec_ring_begin(&r, p.size);
    CHECK(w == r.s[third].buf); // never the newest or a read one
    vdec_ring_abandon(&r);
    r.s[other].readers = 0;
    vdec_ring_reset(&r, 43);
    CHECK(vdec_ring_read(&r, 0, 0, out, sizeof out, &info) == 0); // forgotten
    vdec_ring_free(&r);
    printf("frame ring: latest wins, owner tag, size query, reader-held slots: ok\n");
}

static void dump_checks(const char *path)
{
    buf f = read_file(path);
    static unit u[MAX_PICS];
    unsigned n = f.n ? split_units(f.b, f.n, u, MAX_PICS) : 0;
    CHECK(n > 3);
    if (n <= 3) {
        free(f.b);
        return;
    }
    char dir[] = "/tmp/dcord-vdec-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    vdec *d = vdec_open(1);
    vdump_dec dd;
    uint8_t *nv12 = NULL;
    unsigned w = 0, h = 0, put = 0;
    for (unsigned i = 0; i < n && d; i++) {
        vdec_picture pic;
        if (vdec_decode(d, f.b + u[i].off, u[i].len, i, &pic) != VDEC_FRAME)
            continue;
        if (!nv12) {
            nv12 = malloc(pic.size);
            w = pic.width;
            h = pic.height;
            CHECK(vdump_dec_begin(&dd, dir, "t", 1, w, h, 5, VDUMP_DECODED_MAX_BYTES) == 0);
        }
        CHECK(vdec_output(d, nv12, pic.size) == 0);
        put += vdump_dec_add(&dd, nv12, pic.width, pic.height);
    }
    vdec_close(d);
    CHECK(put == 5 && !dd.active && dd.frames == 5);
    CHECK(vdump_wait_idle(5000));
    char p[600];
    struct stat st;
    snprintf(p, sizeof p, "%s/t.y4m", dir);
    char head[96];
    const int hn = snprintf(head, sizeof head, "YUV4MPEG2 W%u H%u F30:1 Ip A1:1 C420jpeg\n", w, h);
    const size_t want = (size_t)hn + 5 * (6 + vdec_nv12_size(w, h));
    CHECK(stat(p, &st) == 0 && (size_t)st.st_size == want);
    printf("decoded dump: %s %lld bytes (expected %zu)", p, (long long)st.st_size, want);
    for (unsigned i = 0; i < VDUMP_PGM_FRAMES; i++) {
        snprintf(p, sizeof p, "%s/t-%u.pgm", dir, i);
        char ph[48];
        const int pn = snprintf(ph, sizeof ph, "P5\n%u %u\n255\n", w, h);
        CHECK(stat(p, &st) == 0 && (size_t)st.st_size == (size_t)pn + (size_t)w * h);
        printf(", t-%u.pgm %lld", i, (long long)st.st_size);
    }
    printf("\n");
    // Leave the files when asked (DCORD_VIDEO_DECODE_KEEP=1), for a look in an image viewer.
    if (!getenv("DCORD_VIDEO_DECODE_KEEP")) {
        DIR *dh = opendir(dir);
        struct dirent *e;
        while (dh && (e = readdir(dh)))
            if (e->d_name[0] != '.') {
                snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
                unlink(p);
            }
        if (dh)
            closedir(dh);
        rmdir(dir);
    }
    free(nv12);
    free(f.b);
}

static void sps_checks(void)
{
    // x264's 1280x720 High SPS (cropped from 1280x720 MBs: no crop) and a 1920x1080 one (crop 8).
    static const uint8_t sps720[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10};
    vdec_sps s;
    CHECK(vdec_sps_parse(sps720, sizeof sps720, &s) == 0 && s.profile == 100 && s.level == 31);
    printf("SPS parse: tests/dave_video.c's synthetic SPS -> %ux%u profile %u\n", s.width, s.height, s.profile);
    CHECK(s.width == 1280 && s.height == 720);
    static const uint8_t none[] = {0, 0, 0, 1, 0x68, 0xeb, 0xe3, 0xcb};
    CHECK(vdec_sps_parse(none, sizeof none, &s) == -1);
    CHECK(vdec_nv12_size(1281, 721) == (size_t)1281 * 721 + 2 * 641 * 361);
    CHECK(vdec_nal_types(sps720, sizeof sps720) == 1u << 7);
}

int main(int argc, char **argv)
{
    printf("video-decode-test: FFmpeg H.264 %s\n", vdec_available() ? "available" : "MISSING");
    CHECK(vdec_available());
    if (!vdec_available())
        return 1;
    sps_checks();
    cap_checks();
    ring_checks();
    const char *real = getenv("DCORD_VIDEO_REAL_H264");
    if (!real || !*real)
        real = "/tmp/dg/video-1796107735-ssrc16902.h264";
    if (access(real, R_OK) == 0)
        stream_checks(real, 1);
    else
        printf("real dump: %s not present, the vectors only\n", real);
    for (int i = 1; i < argc; i++)
        stream_checks(argv[i], 0);
    if (argc > 1)
        dump_checks(argv[1]);
    printf("video-decode-test: %u checks, %u failed\n", checks, failures);
    return failures ? 1 : 0;
}
