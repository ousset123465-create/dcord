// SPDX-License-Identifier: AGPL-3.0-or-later
// Voice messages (src/voice_note.c): PCM -> Ogg Opus as Discord takes it (OpusHead/OpusTags
// pages, valid CRCs, final granule trims the padding), duration and waveform, and back to PCM
// with the same length and the loud and quiet parts where they were. Bad files are refused.
// Optional argument: a path to write the encoded file to (for an outside decoder to check).
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/voice_note.h"

static uint32_t crc(const uint8_t *p, size_t n)
{
    uint32_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint32_t)p[i] << 24;
        for (int k = 0; k < 8; k++)
            c = c & 0x80000000u ? (c << 1) ^ 0x04c11db7u : c << 1;
    }
    return c;
}

static double rms(const int16_t *p, size_t n)
{
    double s = 0;
    for (size_t i = 0; i < n; i++)
        s += (double)p[i] * p[i];
    return sqrt(s / (double)n);
}

int main(int argc, char **argv)
{
    // 1.5 s: a second of a 440 Hz tone, then half a second of near silence; 1001 samples over
    // whole frames so the last one is padded.
    const size_t n = 72000 + 1001;
    int16_t *pcm = malloc(n * sizeof *pcm);
    for (size_t i = 0; i < n; i++)
        pcm[i] = i < 48000 ? (int16_t)(12000 * sin(2 * M_PI * 440 * (double)i / 48000)) : (int16_t)(i % 7 - 3);
    vn_file f;
    assert(vn_encode(pcm, n, &f) == 0);
    assert(f.ogg && f.ogg_len > 200 && f.ogg_len < 20000); // ~32 kbit/s
    assert(fabs(f.duration_s - (double)n / 48000) < 1e-9);
    assert(strlen(f.waveform_b64) == ((256 + 2) / 3) * 4); // 256 values
    // Every page: OggS, version 0, a CRC that checks; the first BOS with OpusHead, the last EOS
    // with the granule at pre-skip + n.
    size_t at = 0;
    int pages = 0, eos = 0;
    unsigned pre_skip = 0;
    unsigned long long granule = 0;
    while (at < f.ogg_len) {
        uint8_t *h = f.ogg + at;
        assert(memcmp(h, "OggS", 4) == 0 && h[4] == 0);
        size_t body = 0;
        for (int i = 0; i < h[26]; i++)
            body += h[27 + i];
        const size_t size = 27 + h[26] + body;
        uint32_t stored = h[22] | h[23] << 8 | h[24] << 16 | (uint32_t)h[25] << 24;
        uint8_t copy[70000];
        assert(size <= sizeof copy);
        memcpy(copy, h, size);
        memset(copy + 22, 0, 4);
        assert(crc(copy, size) == stored);
        if (pages == 0) {
            assert(h[5] == 0x02 && memcmp(h + 28, "OpusHead", 8) == 0 && h[28 + 9] == 1);
            pre_skip = h[28 + 10] | h[28 + 11] << 8;
        }
        if (pages == 1)
            assert(memcmp(h + 28, "OpusTags", 8) == 0);
        granule = 0;
        for (int i = 7; i >= 0; i--)
            granule = granule << 8 | h[6 + i];
        eos = (h[5] & 0x04) != 0;
        at += size;
        pages++;
    }
    assert(at == f.ogg_len && eos && pages >= 4);
    assert(granule == pre_skip + n);

    // Back: the same length, the tone loud and the tail quiet.
    int16_t *back = NULL;
    size_t m = 0;
    assert(vn_decode(f.ogg, f.ogg_len, &back, &m) == 0);
    assert(m == n);
    const double loud = rms(back + 4800, 38400), quiet = rms(back + 52000, 19000);
    assert(loud > 5000 && loud < 12000 && quiet < 200);
    // The waveform: high over the tone, low over the tail.
    uint8_t wave[256];
    vn_waveform(pcm, n, wave, 256);
    assert(wave[10] > 80 && wave[250] < 3);

    if (argc > 1) {
        FILE *out = fopen(argv[1], "wb");
        assert(out && fwrite(f.ogg, 1, f.ogg_len, out) == f.ogg_len);
        fclose(out);
    }

    // An outside encoder's file (argv[2], e.g. ffmpeg's libopus): decodes to its length.
    if (argc > 2) {
        FILE *in = fopen(argv[2], "rb");
        assert(in);
        static uint8_t file[1 << 20];
        size_t got = fread(file, 1, sizeof file, in);
        fclose(in);
        int16_t *ext = NULL;
        size_t en = 0;
        assert(vn_decode(file, got, &ext, &en) == 0);
        printf("voice note: %s decodes to %zu samples\n", argv[2], en);
        free(ext);
    }

    // Refused: nothing, too long, not Ogg, a cut file.
    vn_file g;
    assert(vn_encode(pcm, 0, &g) != 0);
    assert(vn_encode(pcm, (size_t)VN_MAX_SECONDS * 48000 + 1, &g) != 0);
    int16_t *x = NULL;
    size_t xn = 0;
    assert(vn_decode((const uint8_t *)"not an ogg file at all, really not", 34, &x, &xn) != 0 && !x);
    assert(vn_decode(f.ogg, 60, &x, &xn) != 0 && !x);
    free(back);
    vn_free(&f);
    free(pcm);
    printf("voice note: Ogg Opus pages and CRCs, OpusHead/OpusTags, granule trims padding (%u pre-skip), "
           "%.3f s, 256-value waveform, decode back to %zu samples, bad files refused passed\n",
           pre_skip, (double)n / 48000, m);
    return 0;
}
