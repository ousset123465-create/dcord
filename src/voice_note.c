// Voice messages: Ogg Opus in and out (voice_note.h).
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "voice_note.h"

#include <opus.h>
#include <stdlib.h>
#include <string.h>

#define FRAME 960          // 20 ms at 48 kHz
#define PAGE_PACKETS 50    // about a second of audio per Ogg page
#define DECODE_MAX_SECONDS 1200
#define SERIAL 0x44636f72u // "Dcor"

// ---- Ogg pages (RFC 3533) ----
static uint32_t crc_table[256];

static void crc_init(void)
{
    if (crc_table[1])
        return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t r = i << 24;
        for (int k = 0; k < 8; k++)
            r = r & 0x80000000u ? (r << 1) ^ 0x04c11db7u : r << 1;
        crc_table[i] = r;
    }
}

static uint32_t ogg_crc(const uint8_t *p, size_t n)
{
    uint32_t crc = 0;
    for (size_t i = 0; i < n; i++)
        crc = (crc << 8) ^ crc_table[((crc >> 24) & 0xff) ^ p[i]];
    return crc;
}

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    int fail;
} sink;

static void put(sink *s, const void *p, size_t n)
{
    if (s->fail)
        return;
    if (s->len + n > s->cap) {
        size_t cap = s->cap ? s->cap : 4096;
        while (cap < s->len + n)
            cap *= 2;
        uint8_t *b = realloc(s->buf, cap);
        if (!b) {
            s->fail = 1;
            return;
        }
        s->buf = b;
        s->cap = cap;
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
}

static void le16(uint8_t *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (v >> (8 * i)) & 0xff; }
static void le64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (v >> (8 * i)) & 0xff; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

// One page holding whole packets (each under 255 * 255 bytes, so never split).
static void page(sink *s, int type, uint64_t granule, uint32_t seq, const uint8_t *const *pkts, const size_t *lens,
                 int count)
{
    uint8_t head[27 + 255];
    int segs = 0;
    size_t body = 0;
    for (int i = 0; i < count; i++) {
        size_t n = lens[i];
        while (n >= 255) {
            head[27 + segs++] = 255;
            n -= 255;
        }
        head[27 + segs++] = (uint8_t)n;
        body += lens[i];
    }
    memcpy(head, "OggS", 4);
    head[4] = 0;
    head[5] = (uint8_t)type;
    le64(head + 6, granule);
    le32(head + 14, SERIAL);
    le32(head + 18, seq);
    le32(head + 22, 0);
    head[26] = (uint8_t)segs;
    size_t start = s->len;
    put(s, head, 27 + (size_t)segs);
    for (int i = 0; i < count; i++)
        put(s, pkts[i], lens[i]);
    if (!s->fail)
        le32(s->buf + start + 22, ogg_crc(s->buf + start, 27 + (size_t)segs + body));
}

// Segments a packet of n bytes needs in the lacing table.
static int segments(size_t n)
{
    return (int)(n / 255) + 1;
}

// ---- the waveform ----
void vn_waveform(const int16_t *pcm, size_t n, uint8_t *out, int count)
{
    if (count < 1)
        return;
    for (int b = 0; b < count; b++) {
        size_t from = n * (size_t)b / (size_t)count, to = n * (size_t)(b + 1) / (size_t)count;
        int peak = 0;
        for (size_t i = from; i < to; i++) {
            int v = pcm[i] < 0 ? -(int)pcm[i] : pcm[i];
            if (v > peak)
                peak = v;
        }
        out[b] = (uint8_t)(peak * 255 / 32768);
    }
}

static void base64(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

// ---- encode ----
int vn_encode(const int16_t *pcm, size_t n, vn_file *out)
{
    if (!pcm || n == 0 || n > (size_t)VN_MAX_SECONDS * VN_RATE || !out)
        return -1;
    crc_init();
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(VN_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (!enc || err != OPUS_OK)
        return -1;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5)); // the fixed-point C build: spare the CPU
    opus_int32 lookahead = 312;
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&lookahead));
    const uint64_t pre_skip = (uint64_t)lookahead;

    sink s = {0};
    uint8_t head[19];
    memcpy(head, "OpusHead", 8);
    head[8] = 1;  // version
    head[9] = 1;  // mono
    le16(head + 10, (unsigned)pre_skip);
    le32(head + 12, VN_RATE);
    le16(head + 16, 0); // output gain
    head[18] = 0;       // mapping family 0
    const uint8_t *p0 = head;
    size_t l0 = sizeof head;
    page(&s, 0x02, 0, 0, &p0, &l0, 1);
    static const char vendor[] = "dcord";
    uint8_t tags[8 + 4 + sizeof vendor - 1 + 4];
    memcpy(tags, "OpusTags", 8);
    le32(tags + 8, sizeof vendor - 1);
    memcpy(tags + 12, vendor, sizeof vendor - 1);
    le32(tags + 12 + sizeof vendor - 1, 0);
    const uint8_t *p1 = tags;
    size_t l1 = sizeof tags;
    page(&s, 0, 0, 1, &p1, &l1, 1);

    // Audio: 20 ms packets, about a second a page; the last frame padded with silence and
    // trimmed again by the final granule position.
    uint8_t (*pkt)[1276] = malloc(sizeof *pkt * PAGE_PACKETS);
    const uint8_t *ptrs[PAGE_PACKETS];
    size_t lens[PAGE_PACKETS];
    int16_t frame[FRAME];
    uint32_t seq = 2;
    int in_page = 0, segs = 0, ok = pkt != NULL;
    // Enough frames that the decoder puts out pre-skip + n samples: the encoder's lookahead is
    // flushed with silence, so the end of the speech is not cut off.
    const size_t frames = (n + (size_t)pre_skip + FRAME - 1) / FRAME;
    for (size_t f = 0; ok && f < frames; f++) {
        size_t at = f * FRAME, take = at >= n ? 0 : n - at < FRAME ? n - at : FRAME;
        if (take)
            memcpy(frame, pcm + at, take * sizeof *frame);
        memset(frame + take, 0, (FRAME - take) * sizeof *frame);
        int len = opus_encode(enc, frame, FRAME, pkt[in_page], sizeof pkt[0]);
        if (len <= 0) {
            ok = 0;
            break;
        }
        ptrs[in_page] = pkt[in_page];
        lens[in_page] = (size_t)len;
        segs += segments((size_t)len);
        in_page++;
        const int last = f + 1 == frames;
        if (last || in_page == PAGE_PACKETS || segs > 255 - 6) {
            // Samples decoded through this page, pre-skip included (RFC 7845); the last page's
            // says where playback ends: pre-skip + n, cutting the padding.
            uint64_t granule = (uint64_t)(f + 1) * FRAME;
            if (last)
                granule = pre_skip + n;
            page(&s, last ? 0x04 : 0, granule, seq++, ptrs, lens, in_page);
            in_page = segs = 0;
        }
    }
    free(pkt);
    opus_encoder_destroy(enc);
    if (!ok || s.fail) {
        free(s.buf);
        return -1;
    }
    memset(out, 0, sizeof *out);
    out->ogg = s.buf;
    out->ogg_len = s.len;
    out->duration_s = (double)n / VN_RATE;
    uint8_t wave[VN_WAVEFORM];
    const int count = n < VN_WAVEFORM ? (int)n : VN_WAVEFORM;
    vn_waveform(pcm, n, wave, count);
    base64(wave, (size_t)count, out->waveform_b64);
    return 0;
}

void vn_free(vn_file *f)
{
    if (!f)
        return;
    free(f->ogg);
    f->ogg = NULL;
    f->ogg_len = 0;
}

// ---- decode ----
int (*vn_other_decode)(const uint8_t *file, size_t len, int16_t **pcm, size_t *n);

int vn_decode(const uint8_t *ogg, size_t len, int16_t **pcm_out, size_t *n_out)
{
    if (!ogg || !pcm_out || !n_out)
        return -1;
    *pcm_out = NULL;
    *n_out = 0;
    const int other = vn_other_decode ? vn_other_decode(ogg, len, pcm_out, n_out) : 1;
    if (other != 1)
        return other;
    crc_init();
    OpusDecoder *dec = NULL;
    int channels = 0, packets = 0, ok = 1;
    unsigned pre_skip = 0;
    uint64_t last_granule = 0;
    const size_t cap_samples = (size_t)DECODE_MAX_SECONDS * VN_RATE;
    int16_t *pcm = NULL;
    size_t n = 0, cap = 0;
    uint8_t *packet = NULL; // a packet being assembled across lacing values (and pages)
    size_t plen = 0, pcap = 0;
    int16_t *buf = malloc(5760 * 2 * sizeof *buf); // 120 ms stereo, the most one packet holds
    size_t at = 0;
    if (!buf)
        ok = 0;
    while (ok && at + 27 <= len) {
        const uint8_t *h = ogg + at;
        if (memcmp(h, "OggS", 4) != 0 || h[4] != 0) {
            ok = 0;
            break;
        }
        const int segs = h[26];
        if (at + 27 + (size_t)segs > len) {
            ok = 0;
            break;
        }
        size_t body = 0;
        for (int i = 0; i < segs; i++)
            body += h[27 + i];
        if (at + 27 + (size_t)segs + body > len) {
            ok = 0;
            break;
        }
        const uint64_t granule = rd64(h + 6);
        if (granule != UINT64_MAX)
            last_granule = granule;
        const uint8_t *data = h + 27 + segs;
        for (int i = 0; ok && i < segs; i++) {
            const size_t lv = h[27 + i];
            if (plen + lv > pcap) {
                size_t c = pcap ? pcap * 2 : 2048;
                while (c < plen + lv)
                    c *= 2;
                uint8_t *p = realloc(packet, c);
                if (!p) {
                    ok = 0;
                    break;
                }
                packet = p;
                pcap = c;
            }
            memcpy(packet + plen, data, lv);
            plen += lv;
            data += lv;
            if (lv == 255)
                continue; // the packet goes on
            // A whole packet.
            if (packets == 0) {
                if (plen < 19 || memcmp(packet, "OpusHead", 8) != 0 || packet[9] < 1 || packet[9] > 2) {
                    ok = 0;
                    break;
                }
                channels = packet[9];
                pre_skip = packet[10] | packet[11] << 8;
                int err = 0;
                dec = opus_decoder_create(VN_RATE, channels, &err);
                if (!dec || err != OPUS_OK)
                    ok = 0;
            } else if (packets >= 2 && plen > 0) { // packet 1 is OpusTags
                int got = opus_decode(dec, packet, (opus_int32)plen, buf, 5760, 0);
                if (got < 0) {
                    ok = 0;
                    break;
                }
                if (n + (size_t)got > cap) {
                    size_t c = cap ? cap * 2 : VN_RATE * 4;
                    while (c < n + (size_t)got)
                        c *= 2;
                    int16_t *p = realloc(pcm, c * sizeof *p);
                    if (!p) {
                        ok = 0;
                        break;
                    }
                    pcm = p;
                    cap = c;
                }
                for (int k = 0; k < got; k++)
                    pcm[n + (size_t)k] =
                        channels == 2 ? (int16_t)(((int)buf[2 * k] + buf[2 * k + 1]) / 2) : buf[k];
                n += (size_t)got;
                if (n > cap_samples)
                    ok = 0;
            }
            packets++;
            plen = 0;
        }
        at += 27 + (size_t)segs + body;
    }
    free(packet);
    free(buf);
    if (dec)
        opus_decoder_destroy(dec);
    if (!ok || packets < 3 || n <= pre_skip) {
        free(pcm);
        return -1;
    }
    // Drop the encoder's lookahead, and the padding past the final granule position.
    size_t keep = n - pre_skip;
    if (last_granule > pre_skip && last_granule - pre_skip < keep)
        keep = (size_t)(last_granule - pre_skip);
    memmove(pcm, pcm + pre_skip, keep * sizeof *pcm);
    *pcm_out = pcm;
    *n_out = keep;
    return 0;
}
