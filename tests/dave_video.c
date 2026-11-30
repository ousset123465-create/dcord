// SPDX-License-Identifier: AGPL-3.0-or-later
// Host check of DAVE video receive (docs/INAPP-VIDEO-PLAYER-DESIGN.md, Phase 1) with the real
// libdave in a two-member MLS group, the engine's RTP depacketizer (video_rtp.c, compiled into
// voice_audio.o) and the engine's own decrypt step (vau_video_open_unit) and dump (video_dump).
//
//   1. Synthetic units: STAP-A (SPS+PPS) + an IDR in FU-A over 3 packets, a single-NAL P unit,
//      and a P unit whose two FU-A packets arrive swapped. Byte-exact decryption, clear ranges
//      (non-VCL NALs whole, slice header + exp-Golomb prefix), a 3-byte start-code rebuild
//      refused, a replay refused, an unencrypted unit refused, passthrough only without DAVE,
//      and the first-keyframe gate.
//   2. Real encoder output given as arguments (tests/data/video-320x180-*.h264: x264 High and
//      OpenH264 Constrained Baseline, 30 frames each): every access unit is encrypted by the
//      sender with audio frames between them on the same encryptor (one nonce counter), sent as
//      RTP, reassembled, decrypted by the receiver's audio decryptor, compared byte for byte
//      and dumped; the dump must equal the 4-byte-start-code source stream.
// Built only when libdave is present (see Makefile). Exit 0 only when every check passed.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <dave/dave.h>

#include "dave/external_sender_wrapper.h"
#include "video_dump.h"
#include "video_rtp.h"
#include "voice_audio.h"
#include "voice_proto.h"
#include "voice_video.h"

static unsigned checks, failures;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(c)) {                                                                                \
            failures++;                                                                            \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                  \
        }                                                                                          \
    } while (0)

// The engine logs through log_printf; this check keeps quiet.
void log_printf(const char *fmt, ...)
{
    (void)fmt;
}
// The engine's links to the rest of the core, not linked here (as tests/dave_session.c).
void voice_set_system_mute(int muted) { (void)muted; }
unsigned voice_call_id(void) { return 0; }
void notify_call_audio(void) {}
int overlay_reload(void) { return -1; }
const char *overlay_state(void) { return "off"; }

#define VSSRC 0x11223344u
#define ASSRC 0x55667788u
#define MTU 1200

// ---- buffers -------------------------------------------------------------------------------
typedef struct {
    uint8_t *b;
    size_t n, cap;
} buf;

static void put(buf *o, const void *p, size_t n)
{
    if (o->n + n > o->cap) {
        o->cap = (o->n + n) * 2 + 64;
        o->b = realloc(o->b, o->cap);
        if (!o->b)
            abort();
    }
    memcpy(o->b + o->n, p, n);
    o->n += n;
}

static void put_nal(buf *o, const uint8_t *nal, size_t n)
{
    static const uint8_t sc[4] = {0, 0, 0, 1};
    put(o, sc, 4);
    put(o, nal, n);
}

static unsigned rng = 12345;
static uint8_t rnd_nz(void) // never 0: no start code or emulation sequence in synthetic bodies
{
    rng = rng * 1103515245u + 12345u;
    return (uint8_t)(1 + (rng >> 16) % 255);
}

// ---- the sender: encrypt, packetize as RTP ------------------------------------------------
typedef struct {
    uint8_t b[1500];
    size_t n;
} rtp_pkt;
typedef struct {
    rtp_pkt p[512];
    unsigned n;
    uint16_t seq;
    uint32_t ts;
} pkts;

static void rtp_add(pkts *o, const uint8_t *payload, size_t len, int marker)
{
    if (o->n == 512 || len + 12 > sizeof o->p[0].b)
        abort();
    rtp_pkt *k = &o->p[o->n++];
    uint8_t *h = k->b;
    h[0] = 0x80;
    h[1] = (uint8_t)((marker ? 0x80 : 0) | VRTP_PT_H264);
    h[2] = (uint8_t)(o->seq >> 8), h[3] = (uint8_t)o->seq;
    h[4] = (uint8_t)(o->ts >> 24), h[5] = (uint8_t)(o->ts >> 16), h[6] = (uint8_t)(o->ts >> 8), h[7] = (uint8_t)o->ts;
    h[8] = (uint8_t)(VSSRC >> 24), h[9] = (uint8_t)(VSSRC >> 16), h[10] = (uint8_t)(VSSRC >> 8), h[11] = (uint8_t)VSSRC;
    memcpy(h + 12, payload, len);
    k->n = len + 12;
    o->seq++;
}

static void emit_rtp(void *user, const uint8_t *payload, size_t len, int marker)
{
    rtp_add(user, payload, len, marker);
}

static int encrypt_video(DAVEEncryptorHandle enc, const buf *plain, buf *out)
{
    size_t room = daveEncryptorGetMaxCiphertextByteSize(enc, DAVE_MEDIA_TYPE_VIDEO, plain->n);
    out->n = 0;
    if (out->cap < room) {
        out->b = realloc(out->b, room);
        out->cap = room;
    }
    size_t got = 0;
    int rc = daveEncryptorEncrypt(enc, DAVE_MEDIA_TYPE_VIDEO, VSSRC, plain->b, plain->n, out->b, room, &got);
    out->n = got;
    return rc;
}

// ---- the receiver: depacketize into captured units -----------------------------------------
typedef struct {
    buf au;
    int got, key;
    unsigned nals;
} capture;

static void on_frame(void *user, const vrtp_frame *f)
{
    capture *c = user;
    c->au.n = 0;
    put(&c->au, f->data, f->len);
    c->got++;
    c->key = f->keyframe;
    c->nals = f->nals;
}

static void push_all(vrtp_rx *rx, const pkts *o, const unsigned *order, int64_t now)
{
    for (unsigned i = 0; i < o->n; i++) {
        const rtp_pkt *k = &o->p[order ? order[i] : i];
        vrtp_hdr h;
        CHECK(vrtp_parse(k->b, k->n, &h) == 0);
        vrtp_push(rx, &h, k->b + h.off, now);
    }
}

// ---- Annex-B helpers -----------------------------------------------------------------------
typedef struct {
    size_t sc, hdr, end; // start code offset, NAL header offset, end
    unsigned type;
} nal_pos;

static unsigned nals_of(const uint8_t *b, size_t n, nal_pos *out, unsigned max)
{
    unsigned k = 0;
    for (size_t i = 0; i + 3 <= n;) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            size_t sc = i > 0 && b[i - 1] == 0 ? i - 1 : i;
            if (k && k <= max)
                out[k - 1].end = sc;
            if (k < max)
                out[k] = (nal_pos){sc, i + 3, n, i + 3 < n ? (b[i + 3] & 0x1fu) : 0};
            k++;
            i += 3;
        } else {
            i++;
        }
    }
    return k < max ? k : max;
}

// Every start code made 3 bytes long (what a 3-byte depacketizer would rebuild).
static void to_3byte(const buf *in, buf *out)
{
    out->n = 0;
    for (size_t i = 0; i < in->n; i++) {
        if (i + 4 <= in->n && !in->b[i] && !in->b[i + 1] && !in->b[i + 2] && in->b[i + 3] == 1)
            continue; // drop the leading 0 of a 4-byte code
        put(out, &in->b[i], 1);
    }
}

// Bits used by the first three ue(v) of a slice (first_mb_in_slice, slice_type, pps_id).
static unsigned slice_prefix_bits(const uint8_t *p, size_t n)
{
    unsigned bit = 0;
    for (int k = 0; k < 3; k++) {
        unsigned zeros = 0;
        while (bit / 8 < n && !(p[bit / 8] & (0x80 >> (bit % 8))))
            zeros++, bit++;
        bit += 1 + zeros;
    }
    return bit;
}

static uint64_t uleb(const uint8_t *b, size_t end, size_t *p)
{
    uint64_t v = 0;
    for (unsigned s = 0; *p < end && s < 64; s += 7) {
        uint8_t c = b[(*p)++];
        v |= (uint64_t)(c & 0x7f) << s;
        if (!(c & 0x80))
            break;
    }
    return v;
}

// The DAVE trailer: [frame][8-byte tag][ULEB nonce][ULEB (offset, size)...][size][FA FA].
// Checks the clear ranges against plain: non-VCL NALs whole, slice NAL header + the bytes
// covering its first three ue(v), and the rest of each slice encrypted. Returns the nonce.
static uint64_t check_trailer(const buf *plain, const buf *enc, int verbose, unsigned *n_ranges_out)
{
    uint64_t nonce = 0;
    const size_t n = enc->n;
    CHECK(n > plain->n + 11 && enc->b[n - 1] == 0xfa && enc->b[n - 2] == 0xfa);
    if (n <= plain->n + 11)
        return 0;
    const size_t supp = enc->b[n - 3];
    CHECK(n - supp == plain->n); // the frame part keeps the plaintext's length and layout
    uint8_t *clear = calloc(plain->n, 1);
    size_t p = n - supp + 8;
    nonce = uleb(enc->b, n - 3, &p);
    unsigned ranges = 0;
    while (p < n - 3) {
        uint64_t off = uleb(enc->b, n - 3, &p), sz = uleb(enc->b, n - 3, &p);
        CHECK(off + sz <= plain->n);
        for (uint64_t i = off; i < off + sz && i < plain->n; i++)
            clear[i] = 1;
        ranges++;
    }
    *n_ranges_out = ranges;
    nal_pos nals[64];
    unsigned k = nals_of(plain->b, plain->n, nals, 64);
    unsigned nonvcl_ok = 1, slice_ok = 1, body_enc = 1;
    for (unsigned i = 0; i < k; i++) {
        const nal_pos *a = &nals[i];
        // clear bytes are byte-identical in the protocol frame
        for (size_t j = a->sc; j < a->end; j++)
            if (clear[j] && enc->b[j] != plain->b[j])
                nonvcl_ok = slice_ok = 0;
        if (a->type == 1 || a->type == 5) {
            unsigned bits = 8 + slice_prefix_bits(plain->b + a->hdr + 1, a->end - a->hdr - 1);
            size_t need = (bits + 7) / 8; // NAL header + the ue(v) prefix
            for (size_t j = a->hdr; j < a->hdr + need && j < a->end; j++)
                if (!clear[j])
                    slice_ok = 0;
            size_t enc_bytes = 0, differ = 0;
            for (size_t j = a->hdr + need; j < a->end; j++)
                if (!clear[j]) {
                    enc_bytes++;
                    differ += enc->b[j] != plain->b[j];
                }
            if (a->end - a->hdr > 32 && (enc_bytes < (a->end - a->hdr) / 2 || differ * 10 < enc_bytes * 9))
                body_enc = 0;
            if (verbose)
                printf("    NAL %u (slice) %zu B: clear prefix %zu B needed, %zu B encrypted\n", a->type,
                       a->end - a->hdr, need, enc_bytes);
        } else {
            for (size_t j = a->hdr; j < a->end; j++)
                if (!clear[j])
                    nonvcl_ok = 0;
            if (verbose)
                printf("    NAL %u (non-VCL) %zu B: all clear %s\n", a->type, a->end - a->hdr,
                       nonvcl_ok ? "yes" : "NO");
        }
    }
    CHECK(nonvcl_ok);
    CHECK(slice_ok);
    CHECK(body_enc);
    free(clear);
    return nonce;
}

// ---- a synthetic H.264 unit ----------------------------------------------------------------
static void synth_slice(buf *au, int idr, size_t len)
{
    uint8_t *s = malloc(len);
    s[0] = idr ? 0x65 : 0x41;
    // first_mb_in_slice ue(0) "1", slice_type ue(7) "0001000" (I) or ue(5) "00110" (P), pps_id ue(0) "1"
    if (idr) {
        s[1] = 0x88;
        s[2] = (uint8_t)(0x80 | (rnd_nz() & 0x7f));
    } else {
        s[1] = (uint8_t)(0x9a | (rnd_nz() & 1));
        s[2] = rnd_nz();
    }
    for (size_t i = 3; i < len; i++)
        s[i] = rnd_nz();
    put_nal(au, s, len);
    free(s);
}

static const uint8_t SPS[] = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10};
static const uint8_t PPS[] = {0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0};

// One DAVE-protected audio frame through the engine's own packet path (vau_build_packet /
// vau_open_packet), on the same encryptor and decryptor as the video.
static void audio_round(DAVEEncryptorHandle enc, DAVEDecryptorHandle dec, const uint8_t key[32], unsigned i, int *ok)
{
    uint8_t opus[60], pkt[VAU_MAX_PKT], back[VAU_MAX_PKT];
    for (size_t j = 0; j < sizeof opus; j++)
        opus[j] = (uint8_t)(j * 7 + i);
    size_t len = vau_build_packet(enc, key, ASSRC, (uint16_t)i, i * VAU_FRAME, i + 1, opus, sizeof opus, pkt, sizeof pkt);
    size_t got = len ? vau_open_packet(dec, key, pkt, len, back, sizeof back, NULL) : 0;
    if (got != sizeof opus || memcmp(back, opus, got) != 0)
        *ok = 0;
}

// ---- real access units from a file ---------------------------------------------------------
// Splits Annex-B into access units (a new unit at AUD/SPS/PPS/SEI after a slice, or at a slice
// with first_mb_in_slice 0 after a slice) and rewrites every start code as 4 bytes.
static unsigned split_aus(const uint8_t *b, size_t n, buf *aus, unsigned max)
{
    nal_pos *nals = malloc(sizeof *nals * 4096);
    unsigned k = nals_of(b, n, nals, 4096), m = 0;
    int vcl_seen = 0;
    for (unsigned i = 0; i < k; i++) {
        const nal_pos *a = &nals[i];
        const int vcl = a->type == 1 || a->type == 5;
        const int first_mb0 = vcl && a->hdr + 1 < a->end && (b[a->hdr + 1] & 0x80);
        if (!m || (vcl_seen && (!vcl || first_mb0) && (a->type == 9 || a->type == 7 || a->type == 8 ||
                                                       a->type == 6 || first_mb0))) {
            if (m == max)
                break;
            aus[m++].n = 0;
            vcl_seen = 0;
        }
        put_nal(&aus[m - 1], b + a->hdr, a->end - a->hdr);
        vcl_seen |= vcl;
    }
    free(nals);
    return m;
}

static buf read_file(const char *path)
{
    buf o = {0};
    FILE *f = fopen(path, "rb");
    if (!f)
        return o;
    uint8_t tmp[65536];
    size_t r;
    while ((r = fread(tmp, 1, sizeof tmp, f)) > 0)
        put(&o, tmp, r);
    fclose(f);
    return o;
}

// ---- the group (as tests/dave_session.c) ---------------------------------------------------
typedef struct {
    DAVEExternalSenderHandle ext;
    DAVESessionHandle a, b;
    DAVECommitResultHandle cr;
    DAVEWelcomeResultHandle wr;
} group;

static const char *user_a = "1234123412341234", *user_b = "5678567856785678";

static void on_failure(const char *source, const char *reason, void *user)
{
    (void)user;
    printf("  libdave reported (%s): %s\n", source, reason);
}

static int group_make(group *g)
{
    const uint64_t id = 1234567890123ull;
    const char *ids[] = {user_a, user_b};
    g->ext = daveExternalSenderCreate(id);
    g->a = daveSessionCreate(NULL, "", on_failure, NULL);
    g->b = daveSessionCreate(NULL, "", on_failure, NULL);
    if (!g->ext || !g->a || !g->b)
        return -1;
    uint8_t *eb = NULL;
    size_t el = 0;
    daveExternalSenderGetMarshalledExternalSender(g->ext, &eb, &el);
    daveSessionSetExternalSender(g->a, eb, el);
    daveSessionSetExternalSender(g->b, eb, el);
    daveFree(eb);
    daveSessionInit(g->a, 1, id, user_a);
    daveSessionInit(g->b, 1, id, user_b);
    uint8_t *kp = NULL, *prop = NULL, *cw = NULL, *commit = NULL, *welcome = NULL;
    size_t kpl = 0, pl = 0, cwl = 0, cl = 0, wl = 0;
    daveSessionGetMarshalledKeyPackage(g->b, &kp, &kpl);
    daveExternalSenderProposeAdd(g->ext, 0, kp, kpl, &prop, &pl);
    daveFree(kp);
    daveSessionProcessProposals(g->a, prop, pl, ids, 2, &cw, &cwl);
    daveFree(prop);
    daveExternalSenderSplitCommitWelcome(g->ext, cw, cwl, &commit, &cl, &welcome, &wl);
    daveFree(cw);
    g->cr = daveSessionProcessCommit(g->a, commit, cl);
    g->wr = daveSessionProcessWelcome(g->b, welcome, wl, ids, 2);
    daveFree(commit);
    daveFree(welcome);
    return g->cr && !daveCommitResultIsFailed(g->cr) && g->wr ? 0 : -1;
}

static DAVEDecryptorHandle receiver_decryptor(group *g)
{
    DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(g->b, user_a);
    DAVEDecryptorHandle d = daveDecryptorCreate();
    daveDecryptorTransitionToPassthroughMode(d, false);
    daveDecryptorTransitionToKeyRatchet(d, r);
    daveKeyRatchetDestroy(r);
    return d;
}

// ---- part 1: synthetic units ---------------------------------------------------------------
static void synthetic(group *g, DAVEEncryptorHandle enc, DAVEDecryptorHandle dec, const uint8_t key[32])
{
    printf("synthetic units:\n");
    buf idr = {0}, p1 = {0}, p2 = {0}, p3 = {0}, e_idr = {0}, e_p1 = {0}, e_p2 = {0}, e_p3 = {0}, tmp = {0};
    put_nal(&idr, SPS, sizeof SPS);
    put_nal(&idr, PPS, sizeof PPS);
    synth_slice(&idr, 1, 3000);
    synth_slice(&p1, 0, 600);
    synth_slice(&p2, 0, 2000);
    synth_slice(&p3, 0, 400);

    // The sender: IDR, four audio frames, then three P units, all on one encryptor.
    CHECK(encrypt_video(enc, &idr, &e_idr) == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS);
    int audio_ok = 1;
    for (unsigned i = 0; i < 4; i++)
        audio_round(enc, dec, key, i, &audio_ok); // the receiver opens the newer audio first
    CHECK(audio_ok);
    CHECK(encrypt_video(enc, &p1, &e_p1) == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS);
    CHECK(encrypt_video(enc, &p2, &e_p2) == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS);
    CHECK(encrypt_video(enc, &p3, &e_p3) == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS);
    printf("  IDR %zu -> %zu B encrypted (trailer +%zu), P %zu -> %zu, audio before the video opened: %s\n", idr.n,
           e_idr.n, e_idr.n - idr.n, p1.n, e_p1.n, audio_ok ? "ok" : "FAILED");

    // Clear ranges, read from the trailer.
    unsigned ranges = 0;
    uint64_t n_idr = check_trailer(&idr, &e_idr, 1, &ranges);
    uint64_t n_p1 = check_trailer(&p1, &e_p1, 0, &ranges);
    printf("  IDR trailer: %u clear ranges, nonce %llu; P nonce %llu (audio took the ones between)\n", ranges,
           (unsigned long long)n_idr, (unsigned long long)n_p1);
    CHECK(n_p1 == n_idr + 5);

    // RTP: STAP-A (SPS+PPS), then the IDR slice in FU-A; then P1 whole; then P2 in two FU-A, swapped.
    pkts *o = calloc(1, sizeof *o);
    nal_pos nals[8];
    unsigned k = nals_of(e_idr.b, e_idr.n, nals, 8);
    CHECK(k == 3 && nals[0].type == 7 && nals[1].type == 8 && nals[2].type == 5);
    uint8_t stap[64];
    size_t sn = 0;
    stap[sn++] = 0x78; // F=0 NRI=3 type 24
    for (unsigned i = 0; i < 2; i++) {
        size_t l = nals[i].end - nals[i].hdr;
        stap[sn++] = (uint8_t)(l >> 8), stap[sn++] = (uint8_t)l;
        memcpy(stap + sn, e_idr.b + nals[i].hdr, l);
        sn += l;
    }
    o->ts = 3000;
    rtp_add(o, stap, sn, 0);
    tmp.n = 0;
    put(&tmp, e_idr.b + nals[2].sc, e_idr.n - nals[2].sc);
    unsigned before = o->n;
    h264_packetize(tmp.b, tmp.n, MTU, emit_rtp, o);
    const unsigned fu_packets = o->n - before;
    CHECK(fu_packets == 3);
    unsigned idr_packets = o->n;

    vrtp_rx rx;
    capture cap = {0};
    CHECK(vrtp_init(&rx, VSSRC, on_frame, &cap) == 0);
    push_all(&rx, o, NULL, 1000);
    CHECK(cap.got == 1 && cap.key && cap.nals == 3);
    CHECK(cap.au.n == e_idr.n && memcmp(cap.au.b, e_idr.b, e_idr.n) == 0);
    printf("  IDR: STAP-A + %u FU-A packets -> reassembled %zu B, equal to the protocol frame: %s\n", fu_packets,
           cap.au.n, cap.au.n == e_idr.n && !memcmp(cap.au.b, e_idr.b, e_idr.n) ? "yes" : "NO");
    buf r_idr = {0}, r_p1 = {0}, r_p2 = {0}, r_p3 = {0};
    put(&r_idr, cap.au.b, cap.au.n);

    o->n = 0;
    o->ts += 3000;
    h264_packetize(e_p1.b, e_p1.n, MTU, emit_rtp, o);
    CHECK(o->n == 1);
    push_all(&rx, o, NULL, 1033);
    CHECK(cap.got == 2 && !cap.key);
    put(&r_p1, cap.au.b, cap.au.n);

    o->n = 0;
    o->ts += 3000;
    h264_packetize(e_p2.b, e_p2.n, MTU, emit_rtp, o);
    CHECK(o->n == 2);
    const unsigned swapped[2] = {1, 0};
    push_all(&rx, o, swapped, 1066);
    CHECK(cap.got == 3 && rx.st.lost == 0);
    put(&r_p2, cap.au.b, cap.au.n);
    printf("  P single NAL: 1 packet; P in 2 FU-A packets pushed swapped -> reassembled %zu B (lost %u)\n",
           r_p2.n, rx.st.lost);

    o->n = 0;
    o->ts += 3000;
    h264_packetize(e_p3.b, e_p3.n, MTU, emit_rtp, o);
    push_all(&rx, o, NULL, 1100);
    CHECK(cap.got == 4);
    put(&r_p3, cap.au.b, cap.au.n);
    CHECK(r_p1.n == e_p1.n && !memcmp(r_p1.b, e_p1.b, e_p1.n));
    CHECK(r_p2.n == e_p2.n && !memcmp(r_p2.b, e_p2.b, e_p2.n));
    CHECK(r_p3.n == e_p3.n && !memcmp(r_p3.b, e_p3.b, e_p3.n));
    (void)idr_packets;

    // A 3-byte start-code rebuild is refused (a separate, equally keyed decryptor: no nonce spent).
    DAVEDecryptorHandle dec2 = receiver_decryptor(g);
    vau_video_rx st3 = {0};
    uint8_t *b = NULL;
    size_t bc = 0, ol = 0;
    const uint8_t *out = NULL;
    to_3byte(&r_idr, &tmp);
    int v = vau_video_open_unit(&st3, dec2, tmp.b, tmp.n, 1, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DROP && st3.failed == 1 && st3.last_rc != 0);
    printf("  3-byte start-code rebuild (%zu B): refused, result %d (%s)\n", tmp.n, st3.last_rc,
           st3.last_error ? st3.last_error : "-");

    // The engine's step with the receiver's audio decryptor: IDR after newer audio, then the Ps.
    vau_video_rx st = {0};
    v = vau_video_open_unit(&st, dec, r_idr.b, r_idr.n, 1, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DELIVER && ol == idr.n && !memcmp(out, idr.b, idr.n));
    printf("  shared (audio) decryptor, IDR after newer audio: %s, %zu B, byte-exact %s\n",
           v == VAU_VIDEO_DELIVER ? "delivered" : "DROPPED", ol, ol == idr.n && !memcmp(out, idr.b, idr.n) ? "yes" : "NO");
    unsigned prof = 0, cons = 0, lev = 0;
    CHECK(vau_h264_sps_info(r_idr.b, r_idr.n, &prof, &cons, &lev) == 0 && prof == 100 && lev == 31);
    v = vau_video_open_unit(&st, dec, r_p1.b, r_p1.n, 0, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DELIVER && ol == p1.n && !memcmp(out, p1.b, p1.n));
    v = vau_video_open_unit(&st, dec, r_p2.b, r_p2.n, 0, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DELIVER && ol == p2.n && !memcmp(out, p2.b, p2.n));
    printf("  P (single NAL) and P (reordered FU-A pair): byte-exact %s\n", st.delivered == 3 ? "yes" : "NO");

    // Replay of the IDR: refused with invalid nonce, and the gate closes.
    v = vau_video_open_unit(&st, dec, r_idr.b, r_idr.n, 1, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DROP && st.last_rc == DAVE_DECRYPTOR_RESULT_CODE_INVALID_NONCE && st.invalid_nonce == 1);
    CHECK(!st.have_key);
    printf("  replay of the IDR: refused, result %d (%s)\n", st.last_rc, st.last_error ? st.last_error : "-");
    // The next P after a failure waits for a keyframe (decrypted, not delivered).
    v = vau_video_open_unit(&st, dec, r_p3.b, r_p3.n, 0, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DROP && st.before_key == 1 && st.decrypted == 4);
    printf("  P after the failure: decrypted, held back until a keyframe (before key %u)\n", st.before_key);

    // An unencrypted unit to a keyed decryptor: refused (no passthrough).
    unsigned failed_before = st.failed;
    v = vau_video_open_unit(&st, dec, idr.b, idr.n, 1, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DROP && st.failed == failed_before + 1);
    printf("  unencrypted IDR to the keyed decryptor: refused, result %d (%s)\n", st.last_rc,
           st.last_error ? st.last_error : "-");

    // A call without DAVE: the unit is plain already and passes as it is.
    vau_video_rx sp = {0};
    v = vau_video_open_unit(&sp, NULL, idr.b, idr.n, 1, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DELIVER && out == idr.b && ol == idr.n);

    // The first-keyframe gate on a fresh stream: P before IDR dropped, then IDR, then P.
    DAVEDecryptorHandle dec3 = receiver_decryptor(g);
    vau_video_rx sg = {0};
    v = vau_video_open_unit(&sg, dec3, r_p1.b, r_p1.n, 0, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DROP && sg.before_key == 1 && sg.failed == 0);
    v = vau_video_open_unit(&sg, dec3, r_idr.b, r_idr.n, 1, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DELIVER && sg.keyframes == 1);
    v = vau_video_open_unit(&sg, dec3, r_p2.b, r_p2.n, 0, &b, &bc, &out, &ol);
    CHECK(v == VAU_VIDEO_DELIVER && sg.delivered == 2);
    // No peer / no key: counted as failures, and the gate closes.
    vau_video_rx_fail(&sg, "no key");
    CHECK(sg.failed == 1 && !sg.have_key && !strcmp(sg.last_error, "no key"));
    printf("  first-keyframe gate: P before IDR held back, IDR and P delivered, no-key counted\n");

    DAVEDecryptorStats ds;
    daveDecryptorGetStats(dec, DAVE_MEDIA_TYPE_VIDEO, &ds);
    printf("  shared decryptor VIDEO stats: ok %llu fail %llu invalid nonce %llu\n",
           (unsigned long long)ds.decryptSuccessCount, (unsigned long long)ds.decryptFailureCount,
           (unsigned long long)ds.decryptInvalidNonceCount);

    daveDecryptorDestroy(dec2);
    daveDecryptorDestroy(dec3);
    vrtp_free(&rx);
    free(o);
    free(b);
    buf *all[] = {&idr, &p1, &p2, &p3, &e_idr, &e_p1, &e_p2, &e_p3, &tmp, &r_idr, &r_p1, &r_p2, &r_p3, &cap.au};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++)
        free(all[i]->b);
}

// ---- part 2: real encoder output -----------------------------------------------------------
static void real_file(const char *path, DAVEEncryptorHandle enc, DAVEDecryptorHandle dec, const uint8_t key[32],
                      const char *dump_dir, unsigned *audio_counter)
{
    buf file = read_file(path);
    CHECK(file.n > 0);
    if (!file.n) {
        printf("  cannot read %s\n", path);
        return;
    }
    enum { MAXAU = 128 };
    buf *aus = calloc(MAXAU, sizeof *aus);
    const unsigned m = split_aus(file.b, file.n, aus, MAXAU);
    pkts *o = calloc(1, sizeof *o);
    vrtp_rx rx;
    capture cap = {0};
    CHECK(vrtp_init(&rx, VSSRC, on_frame, &cap) == 0);
    vau_video_rx st = {0};
    uint8_t *b = NULL;
    size_t bc = 0, ol = 0;
    const uint8_t *out = NULL;
    buf enc_au = {0}, expect = {0};
    unsigned exact = 0, keys = 0, packets = 0, fu_units = 0, ranges_total = 0;
    int audio_ok = 1;
    const char *base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    char stem[128];
    snprintf(stem, sizeof stem, "dump-%.*s", (int)(strlen(base) > 6 ? strlen(base) - 6 : strlen(base)), base);
    vdump d;
    CHECK(vdump_begin(&d, dump_dir, stem, VSSRC, VDUMP_MAX_FRAMES, VDUMP_MAX_BYTES) == 0);
    unsigned prof = 0, cons = 0, lev = 0;
    int sps = vau_h264_sps_info(aus[0].b, aus[0].n, &prof, &cons, &lev);
    for (unsigned i = 0; i < m; i++) {
        CHECK(encrypt_video(enc, &aus[i], &enc_au) == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS);
        unsigned r = 0;
        check_trailer(&aus[i], &enc_au, 0, &r);
        ranges_total += r;
        audio_round(enc, dec, key, (*audio_counter)++, &audio_ok); // audio between video units
        audio_round(enc, dec, key, (*audio_counter)++, &audio_ok);
        o->n = 0;
        o->ts += 3000;
        h264_packetize(enc_au.b, enc_au.n, MTU, emit_rtp, o);
        packets += o->n;
        fu_units += o->n > 1;
        unsigned order[512];
        for (unsigned j = 0; j < o->n; j++)
            order[j] = j;
        // Every third unit: its first two packets arrive swapped. Not the stream's very first
        // packet: the reorder buffer starts at the first sequence number it sees (video_rtp.c).
        if (o->n >= 2 && i % 3 == 1) {
            order[0] = 1;
            order[1] = 0;
        }
        const int got_before = cap.got;
        push_all(&rx, o, order, 2000 + 33 * (int64_t)i);
        CHECK(cap.got == got_before + 1);
        CHECK(cap.au.n == enc_au.n && !memcmp(cap.au.b, enc_au.b, enc_au.n));
        if (cap.au.n != enc_au.n || memcmp(cap.au.b, enc_au.b, enc_au.n)) {
            size_t at = 0;
            while (at < cap.au.n && at < enc_au.n && cap.au.b[at] == enc_au.b[at])
                at++;
            printf("    unit %u: reassembled %zu B vs protocol frame %zu B, first difference at %zu, %u packets\n", i,
                   cap.au.n, enc_au.n, at, o->n);
            for (size_t j = at > 8 ? at - 8 : 0; j < at + 8 && j < enc_au.n; j++)
                printf(" %02x", enc_au.b[j]);
            printf("  <- protocol frame around it\n");
        }
        int v = vau_video_open_unit(&st, dec, cap.au.b, cap.au.n, cap.key, &b, &bc, &out, &ol);
        const int same = v == VAU_VIDEO_DELIVER && ol == aus[i].n && !memcmp(out, aus[i].b, ol);
        CHECK(same);
        exact += same;
        keys += cap.key;
        if (v == VAU_VIDEO_DELIVER)
            CHECK(vdump_add(&d, out, ol, cap.key, o->ts) == 1);
        put(&expect, aus[i].b, aus[i].n);
    }
    CHECK(audio_ok);
    CHECK(m >= 30 && exact == m && st.failed == 0 && st.delivered == m);
    vdump_end(&d, "test done");
    CHECK(vdump_wait_idle(5000));
    buf dumped = read_file(d.h264);
    CHECK(dumped.n == expect.n && !memcmp(dumped.b, expect.b, expect.n));
    buf idx = read_file(d.idx);
    unsigned lines = 0;
    for (size_t i = 0; i < idx.n; i++)
        lines += idx.b[i] == '\n';
    CHECK(lines == m + 2); // two header lines
    unsigned werr = 0, qfull = 0;
    vdump_totals(&werr, &qfull);
    CHECK(werr == 0);
    printf("  %s: %u access units (%u keyframes), %u RTP packets (%u units in FU-A), %u clear ranges,\n"
           "    SPS profile_idc %u constraints 0x%02x level_idc %u (%s); audio between units: %s;\n"
           "    decrypted byte-exact %u/%u; dump %s = 4-byte source stream (%zu B): %s, index %u lines\n",
           base, m, keys, packets, fu_units, ranges_total, prof, cons, lev, sps == 0 ? "found" : "MISSING",
           audio_ok ? "ok" : "FAILED", exact, m, d.h264, dumped.n,
           dumped.n == expect.n && !memcmp(dumped.b, expect.b, expect.n) ? "equal" : "DIFFERENT", lines);
    vrtp_free(&rx);
    for (unsigned i = 0; i < MAXAU; i++)
        free(aus[i].b);
    free(aus);
    free(o);
    free(b);
    free(file.b);
    free(enc_au.b);
    free(expect.b);
    free(dumped.b);
    free(idx.b);
    free(cap.au.b);
}

// ---- part 3: the dump's limits ---------------------------------------------------------------
static void dump_limits(const char *dir)
{
    CHECK(vdump_frames_wanted(0) == 0 && vdump_frames_wanted(-3) == 0);
    CHECK(vdump_frames_wanted(1) == VDUMP_DEFAULT_FRAMES && vdump_frames_wanted(45) == 45);
    CHECK(vdump_frames_wanted(100000) == VDUMP_MAX_FRAMES);
    uint8_t unit[1000];
    memset(unit, 0x5a, sizeof unit);
    vdump d;
    CHECK(vdump_begin(&d, dir, "limit-frames", 1, 2, VDUMP_MAX_BYTES) == 0);
    CHECK(vdump_add(&d, unit, sizeof unit, 1, 0) == 1);
    CHECK(vdump_add(&d, unit, sizeof unit, 0, 1) == 1);
    CHECK(vdump_add(&d, unit, sizeof unit, 0, 2) == 0 && d.done && !strcmp(d.why, "frame limit"));
    vdump e;
    CHECK(vdump_begin(&e, dir, "limit-bytes", 1, 100, 2500) == 0);
    CHECK(vdump_add(&e, unit, sizeof unit, 1, 0) == 1 && vdump_add(&e, unit, sizeof unit, 0, 1) == 1);
    CHECK(vdump_add(&e, unit, sizeof unit, 0, 2) == 0 && !strcmp(e.why, "byte limit") && e.bytes == 2000);
    CHECK(vdump_wait_idle(5000));
    struct stat sa, sb;
    char p[300];
    snprintf(p, sizeof p, "%s/limit-frames.h264", dir);
    CHECK(stat(p, &sa) == 0 && sa.st_size == 2000);
    snprintf(p, sizeof p, "%s/limit-bytes.h264", dir);
    CHECK(stat(p, &sb) == 0 && sb.st_size == 2000);
    vdump x;
    CHECK(vdump_begin(&x, "/nonexistent-dir/deeper", "x", 1, 1, 10) == -1);
    printf("dump limits: frame cap, byte cap, unwritable directory refused: %s\n", failures ? "see FAIL lines" : "ok");
}

int main(int argc, char **argv)
{
    group g = {0};
    if (group_make(&g) != 0) {
        printf("FAIL: the MLS group could not be made\n");
        return 1;
    }
    // The sender (user A): one encryptor for its audio and video, as libdave and our Go Live do.
    DAVEKeyRatchetHandle ra = daveSessionGetKeyRatchet(g.a, user_a);
    DAVEEncryptorHandle enc = daveEncryptorCreate();
    daveEncryptorAssignSsrcToCodec(enc, VSSRC, DAVE_CODEC_H264);
    daveEncryptorAssignSsrcToCodec(enc, ASSRC, DAVE_CODEC_OPUS);
    daveEncryptorSetPassthroughMode(enc, false);
    daveEncryptorSetKeyRatchet(enc, ra);
    daveKeyRatchetDestroy(ra);
    // The receiver (user B): the one decryptor the engine keys for A (peer.dave), audio and video.
    DAVEDecryptorHandle dec = receiver_decryptor(&g);
    uint8_t key[32];
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)(i * 13 + 7);

    synthetic(&g, enc, dec, key);

    char tmpl[] = "/tmp/dave-video-XXXXXX";
    const char *keep = getenv("DAVE_VIDEO_DUMP_DIR"); // keep the dumps (for ffprobe)
    const char *dir = keep && *keep ? keep : mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (keep && *keep)
        mkdir(keep, 0755);
    printf("real encoder output (dumps in %s):\n", dir ? dir : "?");
    // A fresh encryptor/decryptor pair per sender, as a new participant would have.
    unsigned audio_counter = 100;
    for (int i = 1; i < argc && dir; i++)
        real_file(argv[i], enc, dec, key, dir, &audio_counter);
    if (argc < 2)
        printf("  (no Annex-B files given)\n");
    if (dir)
        dump_limits(dir);

    DAVEDecryptorStats ds;
    daveDecryptorGetStats(dec, DAVE_MEDIA_TYPE_VIDEO, &ds);
    printf("receiver decryptor totals: VIDEO ok %llu fail %llu (invalid nonce %llu)\n",
           (unsigned long long)ds.decryptSuccessCount, (unsigned long long)ds.decryptFailureCount,
           (unsigned long long)ds.decryptInvalidNonceCount);
    if (dir && !(keep && *keep)) { // the temporary dumps go
        char cmd[400];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        if (system(cmd) != 0)
            printf("  could not remove %s\n", dir);
    }
    daveDecryptorDestroy(dec);
    daveEncryptorDestroy(enc);
    daveCommitResultDestroy(g.cr);
    daveWelcomeResultDestroy(g.wr);
    daveSessionDestroy(g.a);
    daveSessionDestroy(g.b);
    daveExternalSenderDestroy(g.ext);
    printf("%s: %u checks, %u failed\n", failures ? "DAVE VIDEO FAIL" : "DAVE VIDEO PASS", checks, failures);
    return failures ? 1 : 0;
}
