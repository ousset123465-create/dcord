// SPDX-License-Identifier: AGPL-3.0-or-later
// Host test for the access-unit forwarder (src/video_au.h, src/video_au_queue.h): the record
// framing, the reader over partial reads, the consumer's sequencing (gaps, restarts, duplicates,
// end of stream), the core's queue (subscription, eviction, whole-record batches, long poll), and
// the Annex-B splitter. Optional argument: a real one-slice-per-picture .h264 to split.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "video_au.h"
#include "video_au_queue.h"

static int cases;
#define CASE(name) (printf("ok %s\n", name), cases++)

static size_t make_record(uint8_t *out, uint64_t seq, unsigned flags, uint32_t gen, const uint8_t *au, size_t n)
{
    vfwd_hdr h = {.au_len = (uint32_t)n, .seq = seq, .at_us = 1000 + seq, .rtp_ts = (uint32_t)(seq * 3000),
                  .flags = flags, .gen = gen, .width = flags & VFWD_FLAG_KEY ? 1280 : 0,
                  .height = flags & VFWD_FLAG_KEY ? 720 : 0};
    vfwd_put_header(out, &h);
    if (n)
        memcpy(out + VFWD_HEADER, au, n);
    return VFWD_HEADER + n;
}

static void test_header(void)
{
    uint8_t b[VFWD_HEADER + 8];
    const uint8_t au[5] = {0, 0, 1, 0x65, 0x88};
    make_record(b, 0x0102030405060708ull, VFWD_FLAG_KEY | VFWD_FLAG_GAP, 77, au, 5);
    vfwd_hdr h;
    assert(vfwd_get_header(b, 1024, &h) == VFWD_OK);
    assert(h.au_len == 5 && h.seq == 0x0102030405060708ull && h.at_us == 1000 + 0x0102030405060708ull);
    assert(h.flags == (VFWD_FLAG_KEY | VFWD_FLAG_GAP) && h.gen == 77 && h.width == 1280 && h.height == 720);
    assert(memcmp(b, "DVA1", 4) == 0 && b[4] == 5 && b[8] == 8 && b[15] == 1); // little-endian on the wire
    assert(vfwd_get_header(b, 4, &h) == VFWD_E_TOO_BIG); // over the reader's buffer
    uint8_t c[VFWD_HEADER];
    memcpy(c, b, sizeof c);
    c[0] = 'X';
    assert(vfwd_get_header(c, 1024, &h) == VFWD_E_MAGIC);
    memcpy(c, b, sizeof c);
    c[28] = 0x10; // unknown flag
    assert(vfwd_get_header(c, 1024, &h) == VFWD_E_FLAGS);
    memcpy(c, b, sizeof c);
    c[30] = 1; // reserved
    assert(vfwd_get_header(c, 1024, &h) == VFWD_E_FLAGS);
    make_record(c, 1, 0, 1, NULL, 0); // empty without EOS
    assert(vfwd_get_header(c, 1024, &h) == VFWD_E_EMPTY);
    make_record(c, 1, VFWD_FLAG_EOS, 1, NULL, 0);
    assert(vfwd_get_header(c, 1024, &h) == VFWD_OK && h.au_len == 0);
    vfwd_w32(c + 4, VFWD_MAX_AU + 1);
    c[28] = 0;
    assert(vfwd_get_header(c, VFWD_MAX_AU * 2, &h) == VFWD_E_TOO_BIG);
    CASE("header: round trip, little-endian, magic/flags/reserved/size/empty refused");
}

// A batch of records fed in pieces of every size: the same records come out.
static void test_reader_pieces(void)
{
    uint8_t batch[4096], au[1500];
    size_t n = 0;
    const size_t sizes[] = {700, 1, 1499, 0, 33};
    const unsigned flags[] = {VFWD_FLAG_KEY, 0, 0, VFWD_FLAG_EOS, VFWD_FLAG_KEY | VFWD_FLAG_RESTART};
    for (int r = 0; r < 5; r++) {
        for (size_t k = 0; k < sizes[r]; k++)
            au[k] = (uint8_t)(r * 31 + k);
        n += make_record(batch + n, (uint64_t)r + 1, flags[r], 9, au, sizes[r]);
    }
    uint8_t buf[1500];
    for (size_t piece = 1; piece <= n; piece++) {
        vfwd_reader rd;
        vfwd_reader_init(&rd, buf, sizeof buf);
        int got = 0;
        for (size_t off = 0; off < n;) {
            const size_t len = off + piece > n ? n - off : piece;
            size_t pos = 0;
            while (pos < len) {
                size_t used;
                vfwd_hdr h;
                const int rc = vfwd_reader_feed(&rd, batch + off + pos, len - pos, &used, &h);
                assert(rc >= 0);
                pos += used;
                if (rc == 1) {
                    assert(h.seq == (uint64_t)got + 1 && h.au_len == sizes[got] && h.flags == flags[got]);
                    for (size_t k = 0; k < h.au_len; k++)
                        assert(buf[k] == (uint8_t)(got * 31 + k));
                    got++;
                } else
                    assert(pos == len);
            }
            off += len;
        }
        assert(got == 5 && vfwd_reader_idle(&rd));
    }
    CASE("reader: 5 records (incl. 1-byte, 0-byte EOS) fed in every piece size 1..all, byte-exact");
}

static void test_reader_errors(void)
{
    uint8_t batch[256], au[64] = {0}, buf[64];
    size_t n = make_record(batch, 1, VFWD_FLAG_KEY, 1, au, 10);
    vfwd_reader rd;
    vfwd_reader_init(&rd, buf, sizeof buf);
    size_t used;
    vfwd_hdr h;
    // A batch cut in the middle of a record: not idle, no record.
    assert(vfwd_reader_feed(&rd, batch, n - 3, &used, &h) == 0 && used == n - 3 && !vfwd_reader_idle(&rd));
    vfwd_reader_reset(&rd); // the next GET starts clean
    assert(vfwd_reader_idle(&rd));
    assert(vfwd_reader_feed(&rd, batch, n, &used, &h) == 1 && used == n);
    // Garbage after a good record: the error is sticky until reset.
    memcpy(batch + n, "JUNKJUNKJUNKJUNKJUNKJUNKJUNKJUNKJUNKJUNK", 40);
    assert(vfwd_reader_feed(&rd, batch + n, 40, &used, &h) == VFWD_E_MAGIC);
    assert(vfwd_reader_feed(&rd, batch, n, &used, &h) == VFWD_E_MAGIC && used == 0);
    vfwd_reader_reset(&rd);
    assert(vfwd_reader_feed(&rd, batch, n, &used, &h) == 1);
    // A record larger than the reader's buffer.
    uint8_t big[VFWD_HEADER + 100];
    make_record(big, 2, 0, 1, au, 0);
    vfwd_w32(big + 4, 100);
    assert(vfwd_reader_feed(&rd, big, sizeof big, &used, &h) == VFWD_E_TOO_BIG);
    CASE("reader: cut batch not idle, reset, sticky magic error, unit over the buffer refused");
}

static vfwd_hdr hd(uint64_t seq, unsigned flags, uint32_t gen)
{
    vfwd_hdr h = {.au_len = flags & VFWD_FLAG_EOS ? 0u : 100u, .seq = seq, .flags = flags, .gen = gen};
    return h;
}

static void test_follow(void)
{
    vfwd_follow f;
    vfwd_follow_init(&f);
    vfwd_hdr h = hd(5, 0, 1);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP && f.dropped == 1); // P before any keyframe
    h = hd(6, VFWD_FLAG_KEY | VFWD_FLAG_RESTART, 1);
    assert(vfwd_follow_next(&f, &h) == (VFWD_DO_RESET | VFWD_DO_DECODE)); // RESTART flag on the same gen
    assert(f.restarts == 1);
    h = hd(7, 0, 1);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DECODE);
    h = hd(7, 0, 1);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP && f.duplicates == 1); // duplicate
    h = hd(9, 0, 1); // seq 8 missing: gap, wait for a key
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP && f.gaps == 1 && f.need_key);
    h = hd(10, 0, 1);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP);
    h = hd(11, VFWD_FLAG_KEY, 1);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DECODE && !f.need_key);
    h = hd(12, VFWD_FLAG_GAP, 1); // in sequence, but the core dropped one before it
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP && f.gaps == 2);
    h = hd(13, VFWD_FLAG_KEY | VFWD_FLAG_GAP, 1); // a key with the gap flag decodes
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DECODE);
    h = hd(14, 0, 2); // new generation, not a key: reset, then wait
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_RESET && f.restarts == 2 && f.need_key);
    h = hd(15, VFWD_FLAG_KEY, 2);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DECODE);
    h = hd(16, VFWD_FLAG_EOS, 2);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_FLUSH && f.eos == 1 && f.need_key);
    h = hd(17, 0, 2);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP);
    h = hd(3, VFWD_FLAG_KEY, 3); // a restarted core: new gen, seq starts over
    assert(vfwd_follow_next(&f, &h) == (VFWD_DO_RESET | VFWD_DO_DECODE) && f.last_seq == 3);
    vfwd_follow g;
    vfwd_follow_init(&g);
    h = hd(1, VFWD_FLAG_KEY, 4);
    assert(vfwd_follow_next(&g, &h) == VFWD_DO_DECODE && g.restarts == 0); // the first: no reset
    CASE("follow: P before key, restart, duplicate, seq gap, GAP flag, new gen, EOS flush, core restart");
}

static uint8_t au_fill[VFWD_MAX_AU + 1];

static size_t read_all(vfwd_queue *q, const char *user, uint64_t after, uint8_t *dst, size_t cap, unsigned *recs,
                       uint64_t *seqs)
{
    const size_t n = vfwd_q_read(q, user, after, 0, 0, dst, cap, recs);
    size_t off = 0;
    for (unsigned k = 0; k < *recs; k++) {
        vfwd_hdr h;
        assert(vfwd_get_header(dst + off, VFWD_MAX_AU, &h) == VFWD_OK);
        seqs[k] = h.seq;
        off += VFWD_HEADER + h.au_len;
    }
    assert(off == n);
    return n;
}

static void test_queue_basic(void)
{
    static vfwd_queue q;
    vfwd_q_init(&q, 100);
    const int64_t t = vfwd_mono_ms();
    assert(vfwd_q_push(&q, "42", 7, au_fill, 10, 0, 1, 1280, 720, t, 1) == 0); // nobody subscribed: no copy
    assert(q.pushed == 0 && q.count == 0);
    static uint8_t dst[1 << 20];
    unsigned recs;
    uint64_t seqs[300];
    assert(read_all(&q, "42", 0, dst, sizeof dst, &recs, seqs) == 0 && recs == 0); // subscribes
    assert(vfwd_q_push(&q, "43", 8, au_fill, 10, 0, 1, 0, 0, t, 1) == 0); // another user: not forwarded
    for (int i = 0; i < 5; i++)
        assert(vfwd_q_push(&q, "42", 7, au_fill, 100 + i, (uint32_t)i, i == 0, 0, 0, vfwd_mono_ms(), 1) == 1);
    read_all(&q, "42", 0, dst, sizeof dst, &recs, seqs);
    assert(recs == 5 && seqs[0] == 1 && seqs[4] == 5);
    vfwd_hdr h;
    assert(vfwd_get_header(dst, VFWD_MAX_AU, &h) == VFWD_OK && (h.flags & VFWD_FLAG_RESTART) && (h.flags & VFWD_FLAG_KEY));
    const uint32_t gen = h.gen;
    read_all(&q, "42", 3, dst, sizeof dst, &recs, seqs);
    assert(recs == 2 && seqs[0] == 4);
    // cap: only whole records (each 40 + 100..104)
    assert(read_all(&q, "42", 0, dst, 2 * (VFWD_HEADER + 104), &recs, seqs) == 2 * VFWD_HEADER + 201 && recs == 2);
    assert(read_all(&q, "42", 0, dst, VFWD_HEADER + 99, &recs, seqs) == 0 && recs == 0);
    // after beyond the queue (the core restarted under the cursor): from the oldest
    read_all(&q, "42", 9999, dst, sizeof dst, &recs, seqs);
    assert(recs == 5 && seqs[0] == 1);
    // too big: refused, the next record carries GAP
    assert(vfwd_q_push(&q, "42", 7, au_fill, VFWD_MAX_AU + 1, 0, 0, 0, 0, vfwd_mono_ms(), 1) == -1);
    assert(vfwd_q_push(&q, "42", 7, au_fill, 10, 0, 0, 0, 0, vfwd_mono_ms(), 1) == 1);
    read_all(&q, "42", 5, dst, sizeof dst, &recs, seqs);
    assert(recs == 1 && seqs[0] == 6 && vfwd_get_header(dst, VFWD_MAX_AU, &h) == VFWD_OK && (h.flags & VFWD_FLAG_GAP));
    // a new source (SSRC) for the same user: a new generation with RESTART
    assert(vfwd_q_push(&q, "42", 99, au_fill, 10, 0, 1, 0, 0, vfwd_mono_ms(), 1) == 1);
    read_all(&q, "42", 6, dst, sizeof dst, &recs, seqs);
    assert(vfwd_get_header(dst, VFWD_MAX_AU, &h) == VFWD_OK && (h.flags & VFWD_FLAG_RESTART) && h.gen == gen + 1);
    // another subscriber: the queue empties and its stream is a new generation
    assert(read_all(&q, "50", 0, dst, sizeof dst, &recs, seqs) == 0 && q.count == 0);
    assert(vfwd_q_push(&q, "42", 99, au_fill, 10, 0, 1, 0, 0, vfwd_mono_ms(), 1) == 0);
    assert(vfwd_q_push(&q, "50", 5, au_fill, 10, 0, 1, 0, 0, vfwd_mono_ms(), 1) == 1);
    read_all(&q, "50", 0, dst, sizeof dst, &recs, seqs);
    assert(recs == 1 && seqs[0] == 8 && vfwd_get_header(dst, VFWD_MAX_AU, &h) == VFWD_OK && h.gen > gen + 1 &&
           (h.flags & VFWD_FLAG_RESTART));
    // the subscription lapses
    assert(!vfwd_q_wanted(&q, "50", vfwd_mono_ms() + VFWD_SUB_TIMEOUT_MS + 1));
    assert(vfwd_q_push(&q, "50", 5, au_fill, 10, 0, 0, 0, 0, vfwd_mono_ms() + VFWD_SUB_TIMEOUT_MS + 1, 1) == 0);
    // need_key reaches the producer once
    vfwd_q_read(&q, "50", 0, 0, 1, dst, sizeof dst, &recs);
    assert(vfwd_q_take_want_key(&q) == 1 && vfwd_q_take_want_key(&q) == 0);
    vfwd_q_free(&q);
    CASE("queue: no subscriber no copy, after cursor, whole records only, cursor past end, too big -> GAP, "
         "new SSRC -> RESTART, user switch, lapse, need_key");
}

static void test_queue_evict(void)
{
    static vfwd_queue q;
    vfwd_q_init(&q, 1);
    static uint8_t dst[VFWD_Q_BYTES + (1 << 20)];
    unsigned recs;
    static uint64_t seqs[VFWD_Q_SLOTS + 8];
    read_all(&q, "7", 0, dst, sizeof dst, &recs, seqs);
    for (int i = 0; i < VFWD_Q_SLOTS + 10; i++)
        assert(vfwd_q_push(&q, "7", 1, au_fill, 50, 0, i % 30 == 0, 0, 0, vfwd_mono_ms(), 1) == 1);
    assert(q.count == VFWD_Q_SLOTS && q.evicted == 10);
    read_all(&q, "7", 0, dst, sizeof dst, &recs, seqs);
    assert(recs == VFWD_Q_SLOTS && seqs[0] == 11); // the oldest went
    // A reader that had seq 5 sees 11 next: a sequence jump the follower turns into a gap.
    vfwd_follow f;
    vfwd_follow_init(&f);
    vfwd_hdr h = hd(5, VFWD_FLAG_KEY, q.gen);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DECODE);
    assert(vfwd_get_header(dst, VFWD_MAX_AU, &h) == VFWD_OK && h.seq == 11);
    assert(vfwd_follow_next(&f, &h) == VFWD_DO_DROP && f.gaps == 1);
    // by bytes: 3 MiB units, 12 MiB cap -> at most 3 (header bytes count too)
    vfwd_q_free(&q);
    vfwd_q_init(&q, 1);
    read_all(&q, "7", 0, dst, sizeof dst, &recs, seqs);
    for (int i = 0; i < 6; i++)
        assert(vfwd_q_push(&q, "7", 1, au_fill, 3u << 20, 0, 1, 0, 0, vfwd_mono_ms(), 1) == 1);
    assert(q.count == 3 && q.bytes <= VFWD_Q_BYTES && q.evicted == 3);
    vfwd_q_free(&q);
    CASE("queue: bounded by slots (oldest evicted, reader sees a gap) and by bytes");
}

struct producer {
    vfwd_queue *q;
    int delay_ms;
};
static void *produce(void *arg)
{
    struct producer *p = arg;
    usleep((useconds_t)p->delay_ms * 1000);
    vfwd_q_push(p->q, "9", 1, au_fill, 64, 0, 1, 0, 0, vfwd_mono_ms(), vfwd_mono_us());
    return NULL;
}

static void test_queue_long_poll(void)
{
    static vfwd_queue q;
    vfwd_q_init(&q, 1);
    static uint8_t dst[4096];
    unsigned recs;
    int64_t t0 = vfwd_mono_ms();
    assert(vfwd_q_read(&q, "9", 0, 60, 0, dst, sizeof dst, &recs) == 0 && recs == 0);
    const int64_t waited60 = vfwd_mono_ms() - t0;
    assert(waited60 >= 55 && waited60 < 1000);
    t0 = vfwd_mono_ms();
    assert(vfwd_q_read(&q, "9", 0, 100000, 0, dst, sizeof dst, &recs) == 0); // clamped to VFWD_WAIT_MAX_MS
    const int64_t waited = vfwd_mono_ms() - t0;
    assert(waited >= VFWD_WAIT_MAX_MS - 5 && waited < 1500);
    struct producer p = {&q, 30};
    pthread_t th;
    pthread_create(&th, NULL, produce, &p);
    t0 = vfwd_mono_ms();
    const size_t n = vfwd_q_read(&q, "9", 0, 150, 0, dst, sizeof dst, &recs);
    const int64_t woke = vfwd_mono_ms() - t0;
    pthread_join(th, NULL);
    assert(n == VFWD_HEADER + 64 && recs == 1 && woke >= 25 && woke < 140);
    printf("   long poll: empty wait 60 ms took %lld ms, wait 100000 ms clamped to %lld ms; a unit pushed after "
           "30 ms woke the reader after %lld ms\n",
           (long long)waited60, (long long)waited, (long long)woke);
    vfwd_q_free(&q);
    CASE("queue: long poll waits, clamps, and wakes on a push");
}

static void test_split_synthetic(void)
{
    // AUD? no: SPS PPS IDR | P | SEI P | P   (4-byte and 3-byte start codes mixed)
    const uint8_t s[] = {0, 0, 0, 1, 0x67, 1, 2, 0, 0, 0, 1, 0x68, 3, 0, 0, 1, 0x65, 4, 5,       // unit 0: 19
                         0, 0, 0, 1, 0x41, 6, 7, 8,                                                // unit 1: 8
                         0, 0, 1, 0x06, 9, 0, 0, 1, 0x41, 10,                                      // unit 2: 10
                         0, 0, 1, 0x41, 11};                                                       // unit 3: 5
    size_t off = 0, lens[8];
    int k = 0;
    while (off < sizeof s) {
        const size_t n = vfwd_split_next(s + off, sizeof s - off);
        assert(n > 0);
        lens[k++] = n;
        off += n;
    }
    assert(k == 4 && lens[0] == 19 && lens[1] == 8 && lens[2] == 10 && lens[3] == 5);
    assert(vfwd_split_next(s, 0) == 0);
    CASE("split: SPS+PPS+IDR | P | SEI+P | P with mixed start codes");
}

static void test_split_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    static uint8_t data[8 << 20];
    const size_t n = fread(data, 1, sizeof data, f);
    fclose(f);
    size_t off = 0;
    unsigned k = 0, keys = 0;
    printf("   %s: %zu bytes, units:", path, n);
    while (off < n) {
        const size_t len = vfwd_split_next(data + off, n - off);
        assert(len > 0);
        const int idr = len > 4 && ((data[off + 4] & 0x1f) == 7 || (data[off + 3] & 0x1f) == 7);
        keys += (unsigned)idr;
        if (k < 12)
            printf(" %zu%s", len, idr ? "(key)" : "");
        off += len;
        k++;
    }
    printf("%s; %u units, %u keyframes\n", k > 12 ? " ..." : "", k, keys);
    assert(off == n && k > 0 && keys > 0);
    CASE("split: real stream covers the file exactly");
}

int main(int argc, char **argv)
{
    memset(au_fill, 0x5a, sizeof au_fill);
    test_header();
    test_reader_pieces();
    test_reader_errors();
    test_follow();
    test_queue_basic();
    test_queue_evict();
    test_queue_long_poll();
    test_split_synthetic();
    for (int i = 1; i < argc; i++)
        test_split_file(argv[i]);
    printf("video-au-test: all %d cases passed\n", cases);
    return 0;
}
