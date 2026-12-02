// SPDX-License-Identifier: AGPL-3.0-or-later
// See video_rtp.h. RFC 3550 (RTP), RFC 4588 (RTX), RFC 6184 (H.264 payload, mode 1),
// RFC 4585 / RFC 5104 (PLI / FIR).
#include "video_rtp.h"

#include <stdlib.h>
#include <string.h>

#define NAL_FU_A 28
#define NAL_STAP_A 24
#define NAL_IDR 5

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

int vrtp_parse(const uint8_t *p, size_t n, vrtp_hdr *h)
{
    if (n < 12 || (p[0] >> 6) != 2)
        return -1;
    size_t off = 12 + 4 * (size_t)(p[0] & 0x0f);
    h->ext = h->ext_len = 0;
    h->orient = -1;
    if (p[0] & 0x10) { // extension: profile, length in 32-bit words, then the words
        if (n < off + 4)
            return -1;
        const size_t words = (size_t)(p[off + 2] << 8 | p[off + 3]);
        if (p[off] == 0xbe && p[off + 1] == 0xde && off + 4 + 4 * words <= n) {
            h->ext = off + 4;
            h->ext_len = 4 * words;
            h->orient = (int8_t)vorient_from_rtp_ext(p + h->ext, h->ext_len, NULL, 0);
        }
        off += 4 + 4 * words;
    }
    size_t end = n;
    if (p[0] & 0x20) { // padding: the last octet counts it, itself included
        size_t pad = p[n - 1];
        if (pad == 0 || pad > n)
            return -1;
        end = n - pad;
    }
    if (off > end)
        return -1;
    h->pt = p[1] & 0x7f;
    h->marker = (p[1] & 0x80) != 0;
    h->seq = (uint16_t)(p[2] << 8 | p[3]);
    h->ts = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    h->ssrc = (uint32_t)p[8] << 24 | (uint32_t)p[9] << 16 | (uint32_t)p[10] << 8 | p[11];
    h->off = off;
    h->len = end - off;
    return 0;
}

int vrtp_rtx_unwrap(const uint8_t *p, vrtp_hdr *h)
{
    if (h->len < 2)
        return -1;
    h->seq = (uint16_t)(p[h->off] << 8 | p[h->off + 1]);
    h->off += 2;
    h->len -= 2;
    return 0;
}

// ---- depacketizer ----------------------------------------------------------------

static void au_append(vrtp_rx *r, const uint8_t *d, size_t n)
{
    if (r->au_broken)
        return;
    if (r->au_len + n > r->au_cap) {
        size_t cap = r->au_cap ? r->au_cap : 64 * 1024;
        while (cap < r->au_len + n)
            cap *= 2;
        if (cap > VRTP_MAX_AU || r->au_len + n > VRTP_MAX_AU) {
            r->au_broken = 1;
            return;
        }
        uint8_t *b = realloc(r->au, cap);
        if (!b) {
            r->au_broken = 1;
            return;
        }
        r->au = b;
        r->au_cap = cap;
    }
    memcpy(r->au + r->au_len, d, n);
    r->au_len += n;
}

// A NAL starts: the 4-byte start code, then its header byte (never rewritten past it).
static void au_nal_start(vrtp_rx *r, uint8_t header)
{
    static const uint8_t sc[4] = {0, 0, 0, 1};
    au_append(r, sc, 4);
    au_append(r, &header, 1);
    r->au_nals++;
    if ((header & 0x1f) == NAL_IDR)
        r->au_key = 1;
}

static void au_nal(vrtp_rx *r, const uint8_t *nal, size_t n)
{
    au_nal_start(r, nal[0]);
    au_append(r, nal + 1, n - 1);
}

static void broken(vrtp_rx *r)
{
    r->st.malformed++;
    r->au_broken = 1;
}

// The access unit in progress ends (marker, a new timestamp, or a gap).
static void au_finish(vrtp_rx *r)
{
    if (!r->au_open)
        return;
    r->au_open = 0;
    if (r->in_fu) // an FU-A without its end
        r->au_broken = 1;
    r->in_fu = 0;
    if (r->au_broken || !r->au_len || !r->au_nals) {
        r->st.dropped_frames++;
        r->need_key = 1; // what follows references what was lost
        r->want_pli = 1;
        return;
    }
    if (r->need_key && !r->au_key) {
        r->st.dropped_frames++;
        r->want_pli = 1;
        return;
    }
    r->need_key = 0;
    r->st.frames++;
    r->st.keyframes += r->au_key != 0;
    if (r->on_frame) {
        vrtp_frame f = {r->au, r->au_len, r->au_ts, r->ssrc, r->au_first, r->au_last, r->au_key, r->au_nals,
                        r->orient_said ? (int)r->orient : -1};
        r->on_frame(r->user, &f);
    }
}

static void depacketize(vrtp_rx *r, const vrtp_hdr *h, const uint8_t *p)
{
    if (r->au_open && h->ts != r->au_ts)
        au_finish(r); // the marker packet was lost or never sent: the timestamp ends the unit
    if (!r->au_open) {
        r->au_open = 1;
        r->au_ts = h->ts;
        r->au_first = h->seq;
        r->au_len = 0;
        r->au_broken = r->gap_next;
        r->gap_next = 0;
        r->au_key = 0;
        r->au_nals = 0;
        r->in_fu = 0;
    }
    r->au_last = h->seq;
    if (h->orient >= 0) { // the unit's last packet carries it; it holds until the sender says otherwise
        r->orient = (unsigned)h->orient;
        r->orient_said = 1;
    }
    const size_t n = h->len;
    if (!n || (p[0] & 0x80)) { // empty, or the forbidden bit
        broken(r);
    } else {
        const unsigned type = p[0] & 0x1f;
        if (type >= 1 && type <= 23) { // a single NAL unit
            if (r->in_fu)
                broken(r);
            au_nal(r, p, n);
        } else if (type == NAL_STAP_A) { // [size u16][NAL] ...
            if (r->in_fu)
                broken(r);
            size_t i = 1;
            unsigned got = 0;
            int bad = 0;
            while (i < n && !bad) {
                size_t sz = i + 2 <= n ? (size_t)(p[i] << 8 | p[i + 1]) : 0;
                i += 2;
                if (!sz || i + sz > n) {
                    bad = 1;
                    break;
                }
                au_nal(r, p + i, sz);
                i += sz;
                got++;
            }
            if (bad || !got)
                broken(r);
        } else if (type == NAL_FU_A) { // [indicator][S E R type][fragment]
            const int s = n >= 2 && (p[1] & 0x80), e = n >= 2 && (p[1] & 0x40);
            if (n < 2 || (s && e)) {
                broken(r);
            } else if (s) {
                if (r->in_fu)
                    broken(r);
                au_nal_start(r, (uint8_t)((p[0] & 0xe0) | (p[1] & 0x1f)));
                au_append(r, p + 2, n - 2);
                r->in_fu = 1;
            } else if (!r->in_fu) { // a middle or end without its start
                broken(r);
            } else {
                au_append(r, p + 2, n - 2);
            }
            if (e)
                r->in_fu = 0;
        } else { // STAP-B, MTAP16/24, FU-B (not in mode 1) and the reserved 0, 30, 31
            broken(r);
        }
    }
    if (h->marker)
        au_finish(r);
}

// ---- reorder buffer ----------------------------------------------------------------

int vrtp_init(vrtp_rx *r, uint32_t ssrc, vrtp_frame_fn on_frame, void *user)
{
    memset(r, 0, sizeof *r);
    r->slots = calloc(VRTP_SLOTS, sizeof *r->slots);
    if (!r->slots)
        return -1;
    r->ssrc = ssrc;
    r->on_frame = on_frame;
    r->user = user;
    r->need_key = 1;
    r->last_pli_ms = -1;
    return 0;
}

void vrtp_free(vrtp_rx *r)
{
    free(r->slots);
    free(r->au);
    memset(r, 0, sizeof *r);
}

static void clear_slots(vrtp_rx *r)
{
    for (unsigned i = 0; i < VRTP_SLOTS; i++)
        r->slots[i].used = 0;
    r->buffered = 0;
}

void vrtp_reset(vrtp_rx *r)
{
    clear_slots(r);
    r->started = 0;
    r->au_open = r->in_fu = r->gap_next = 0;
    r->au_len = 0;
    r->need_key = 1;
    r->want_pli = 0;
}

// Hands every packet that is next in sequence to the depacketizer.
static void drain(vrtp_rx *r)
{
    for (;;) {
        vrtp_slot *s = &r->slots[r->next_seq & (VRTP_SLOTS - 1)];
        if (!s->used || s->seq != r->next_seq)
            return;
        vrtp_hdr h = {.pt = 0, .marker = s->marker, .seq = s->seq, .ts = s->ts, .ssrc = r->ssrc,
                      .off = 0, .len = s->len, .orient = s->orient};
        s->used = 0;
        r->buffered--;
        r->next_seq++;
        depacketize(r, &h, s->payload);
    }
}

// next_seq is lost for good: the unit it belonged to, and the next one to begin, are broken.
static void give_up(vrtp_rx *r, unsigned count)
{
    r->st.lost += count;
    r->next_seq = (uint16_t)(r->next_seq + count);
    if (r->au_open)
        r->au_broken = 1;
    r->gap_next = 1; // the lost packets may have been the start of the next unit
    r->need_key = 1;
    r->want_pli = 1;
}

void vrtp_push(vrtp_rx *r, const vrtp_hdr *h, const uint8_t *payload, int64_t now_ms)
{
    r->st.packets++;
    if (h->len > VRTP_MAX_PAYLOAD) {
        r->st.too_big++; // left as a gap: poll gives up on it
        return;
    }
    if (!r->started) {
        r->started = 1;
        r->next_seq = h->seq;
    }
    int d = (int16_t)(uint16_t)(h->seq - r->next_seq);
    if (d < 0) { // already handed on or given up: a late copy or a duplicate
        r->st.late++;
        return;
    }
    if (d >= VRTP_SLOTS) { // too far ahead to wait for what is between: start over from here
        r->st.resets++;
        clear_slots(r);
        give_up(r, (unsigned)d);
        r->next_seq = h->seq;
        d = 0;
    }
    vrtp_slot *s = &r->slots[h->seq & (VRTP_SLOTS - 1)];
    if (s->used) { // d < VRTP_SLOTS, so the slot can only hold this same sequence number
        r->st.duplicates++;
        return;
    }
    s->used = 1;
    s->seq = h->seq;
    s->ts = h->ts;
    s->marker = h->marker != 0;
    s->len = (uint16_t)h->len;
    s->orient = h->orient;
    s->at_ms = now_ms;
    memcpy(s->payload, payload, h->len);
    r->buffered++;
    drain(r);
}

void vrtp_poll(vrtp_rx *r, int64_t now_ms)
{
    while (r->buffered) {
        unsigned i = 1;
        vrtp_slot *s = NULL;
        for (; i < VRTP_SLOTS; i++) {
            vrtp_slot *c = &r->slots[(uint16_t)(r->next_seq + i) & (VRTP_SLOTS - 1)];
            if (c->used && c->seq == (uint16_t)(r->next_seq + i)) {
                s = c;
                break;
            }
        }
        if (!s || now_ms - s->at_ms < VRTP_GAP_MS)
            return; // the first packet behind the gap has not waited long enough yet
        give_up(r, i);
        drain(r);
    }
}

int vrtp_take_keyframe_request(vrtp_rx *r, int64_t now_ms)
{
    if (!r->want_pli || (r->last_pli_ms >= 0 && now_ms - r->last_pli_ms < VRTP_PLI_MIN_MS))
        return 0;
    r->want_pli = 0;
    r->last_pli_ms = now_ms;
    r->st.pli_requests++;
    return 1;
}

size_t vrtp_build_pli(uint8_t out[12], uint32_t sender_ssrc, uint32_t media_ssrc)
{
    out[0] = 0x81; // V=2, P=0, FMT=1 (PLI)
    out[1] = 206;  // PSFB
    out[2] = 0, out[3] = 2; // length in 32-bit words minus one
    put32(out + 4, sender_ssrc);
    put32(out + 8, media_ssrc);
    return 12;
}

size_t vrtp_build_fir(uint8_t out[20], uint32_t sender_ssrc, uint32_t media_ssrc, uint8_t fir_seq)
{
    out[0] = 0x84; // V=2, P=0, FMT=4 (FIR)
    out[1] = 206;
    out[2] = 0, out[3] = 4;
    put32(out + 4, sender_ssrc);
    put32(out + 8, 0); // media source SSRC: unused for FIR, the FCI names it
    put32(out + 12, media_ssrc);
    out[16] = fir_seq;
    out[17] = out[18] = out[19] = 0;
    return 20;
}
