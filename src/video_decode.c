// SPDX-License-Identifier: AGPL-3.0-or-later
// H.264 decode of received video (video_decode.h).
#include "video_decode.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef HAVE_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#endif

#define NAL_IDR 5
#define NAL_SPS 7
#define NAL_PPS 8

// ---- Annex-B and SPS (pure) --------------------------------------------------------------

// Calls fn for each NAL unit (header offset, end) of an Annex-B unit. Stops when fn returns 1.
typedef int (*nal_fn)(void *user, const uint8_t *au, size_t hdr, size_t end);
static void each_nal(const uint8_t *au, size_t n, nal_fn fn, void *user)
{
    size_t hdr = 0;
    int have = 0;
    for (size_t i = 0; i + 3 <= n;) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            size_t sc = i;
            while (sc > (have ? hdr : 0) && au[sc - 1] == 0) // a 4-byte code, or trailing zeros
                sc--;
            if (have && sc > hdr && fn(user, au, hdr, sc))
                return;
            hdr = i + 3;
            have = 1;
            i += 3;
        } else {
            i++;
        }
    }
    if (have && hdr < n)
        fn(user, au, hdr, n);
}

static int nal_type_bit(void *user, const uint8_t *au, size_t hdr, size_t end)
{
    (void)end;
    *(uint32_t *)user |= 1u << (au[hdr] & 0x1f);
    return 0;
}

uint32_t vdec_nal_types(const uint8_t *au, size_t n)
{
    uint32_t m = 0;
    if (au)
        each_nal(au, n, nal_type_bit, &m);
    return m;
}

typedef struct {
    const uint8_t *p; // RBSP, emulation prevention removed
    size_t n, bit;
    int bad;
} bits;

static unsigned u1(bits *b)
{
    if (b->bit >= b->n * 8) {
        b->bad = 1;
        return 0;
    }
    unsigned v = (b->p[b->bit / 8] >> (7 - b->bit % 8)) & 1;
    b->bit++;
    return v;
}

static unsigned un(bits *b, int k)
{
    unsigned v = 0;
    while (k-- > 0)
        v = v << 1 | u1(b);
    return v;
}

static unsigned ue(bits *b)
{
    int zeros = 0;
    while (!u1(b) && !b->bad)
        if (++zeros > 31) {
            b->bad = 1;
            return 0;
        }
    return zeros ? ((1u << zeros) - 1 + un(b, zeros)) : 0;
}

static int se(bits *b)
{
    unsigned k = ue(b);
    return (k & 1) ? (int)((k + 1) / 2) : -(int)(k / 2);
}

static void skip_scaling_list(bits *b, int size)
{
    int last = 8, next = 8;
    for (int j = 0; j < size && !b->bad; j++) {
        if (next)
            next = (last + se(b) + 256) % 256;
        last = next ? next : last;
    }
}

typedef struct {
    size_t hdr, end;
    int found;
} sps_pos;

static int find_sps(void *user, const uint8_t *au, size_t hdr, size_t end)
{
    sps_pos *s = user;
    if ((au[hdr] & 0x1f) == NAL_SPS) {
        s->hdr = hdr;
        s->end = end;
        s->found = 1;
        return 1;
    }
    return 0;
}

int vdec_sps_parse(const uint8_t *au, size_t n, vdec_sps *o)
{
    memset(o, 0, sizeof *o);
    sps_pos at = {0};
    if (!au)
        return -1;
    each_nal(au, n, find_sps, &at);
    if (!at.found || at.end - at.hdr < 4)
        return -1;
    uint8_t rbsp[256]; // an SPS is far shorter; the fields we need come first
    size_t m = 0;
    for (size_t i = at.hdr + 1, zeros = 0; i < at.end && m < sizeof rbsp; i++) {
        if (zeros >= 2 && au[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = au[i] ? 0 : zeros + 1;
        rbsp[m++] = au[i];
    }
    bits b = {rbsp, m, 0, 0};
    o->profile = un(&b, 8);
    o->constraints = un(&b, 8);
    o->level = un(&b, 8);
    ue(&b); // seq_parameter_set_id
    o->chroma_format_idc = 1;
    o->bit_depth_luma = o->bit_depth_chroma = 8;
    unsigned separate_planes = 0;
    switch (o->profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138:
    case 139: case 134: case 135:
        o->chroma_format_idc = ue(&b);
        if (o->chroma_format_idc == 3)
            separate_planes = u1(&b);
        o->bit_depth_luma = 8 + ue(&b);
        o->bit_depth_chroma = 8 + ue(&b);
        u1(&b); // qpprime_y_zero_transform_bypass_flag
        if (u1(&b)) { // seq_scaling_matrix_present_flag
            const int lists = o->chroma_format_idc != 3 ? 8 : 12;
            for (int i = 0; i < lists && !b.bad; i++)
                if (u1(&b))
                    skip_scaling_list(&b, i < 6 ? 16 : 64);
        }
        break;
    default:
        break;
    }
    ue(&b); // log2_max_frame_num_minus4
    const unsigned poc_type = ue(&b);
    if (poc_type == 0) {
        ue(&b);
    } else if (poc_type == 1) {
        u1(&b);
        se(&b);
        se(&b);
        const unsigned cycle = ue(&b);
        if (cycle > 255)
            return -1;
        for (unsigned i = 0; i < cycle && !b.bad; i++)
            se(&b);
    }
    ue(&b); // max_num_ref_frames
    u1(&b); // gaps_in_frame_num_value_allowed_flag
    const unsigned w_mbs = ue(&b) + 1, h_units = ue(&b) + 1;
    const unsigned frame_mbs_only = u1(&b);
    if (!frame_mbs_only)
        u1(&b); // mb_adaptive_frame_field_flag
    u1(&b);     // direct_8x8_inference_flag
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (u1(&b)) {
        cl = ue(&b);
        cr = ue(&b);
        ct = ue(&b);
        cb = ue(&b);
    }
    if (b.bad || w_mbs > 1024 || h_units > 1024)
        return -1;
    const unsigned chroma = separate_planes ? 0 : o->chroma_format_idc;
    const unsigned sub_w = chroma == 1 || chroma == 2 ? 2 : 1, sub_h = chroma == 1 ? 2 : 1;
    const unsigned crop_x = chroma ? sub_w : 1, crop_y = (chroma ? sub_h : 1) * (2 - frame_mbs_only);
    const unsigned w = w_mbs * 16, h = h_units * 16 * (2 - frame_mbs_only);
    if (crop_x * (cl + cr) >= w || crop_y * (ct + cb) >= h)
        return -1;
    o->width = w - crop_x * (cl + cr);
    o->height = h - crop_y * (ct + cb);
    return 0;
}

size_t vdec_nv12_size(unsigned w, unsigned h)
{
    if (!w || !h || w > 8192 || h > 8192)
        return 0;
    return (size_t)w * h + (size_t)2 * ((w + 1) / 2) * ((h + 1) / 2);
}

// ---- the decoder -------------------------------------------------------------------------

static atomic_int open_decoders;

int vdec_open_count(void)
{
    return atomic_load(&open_decoders);
}

struct vdec {
    int threads;
    int need_key;
    int held; // d->keep is a picture vdec_output may copy
    vdec_stats st;
#ifdef HAVE_FFMPEG
    const AVCodec *codec;
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame, *keep;
    uint8_t *in; // the unit, padded with AV_INPUT_BUFFER_PADDING_SIZE zeros
    size_t in_cap;
#endif
};

#ifdef HAVE_FFMPEG
static void set_error(vdec *d, const char *why)
{
    snprintf(d->st.last_error, sizeof d->st.last_error, "%s", why);
}
#endif

int vdec_waiting_key(const vdec *d)
{
    return d ? d->need_key : 1;
}

void vdec_get_stats(const vdec *d, vdec_stats *s)
{
    if (d)
        *s = d->st;
    else
        memset(s, 0, sizeof *s);
}

#ifdef HAVE_FFMPEG

int vdec_available(void)
{
    return avcodec_find_decoder(AV_CODEC_ID_H264) != NULL;
}

vdec *vdec_open(int threads)
{
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec)
        return NULL;
    int n = atomic_load(&open_decoders);
    do {
        if (n >= VDEC_MAX_DECODERS)
            return NULL;
    } while (!atomic_compare_exchange_weak(&open_decoders, &n, n + 1));
    vdec *d = calloc(1, sizeof *d);
    if (!d) {
        atomic_fetch_sub(&open_decoders, 1);
        return NULL;
    }
    // FFmpeg's own messages would flood the core's stderr on lossy calls; the counters and
    // last_error carry what matters. Only the library default is changed (AV_LOG_INFO).
    if (av_log_get_level() == AV_LOG_INFO)
        av_log_set_level(AV_LOG_FATAL);
    d->codec = codec;
    d->threads = threads < 1 ? 1 : threads > VDEC_MAX_THREADS ? VDEC_MAX_THREADS : threads;
    d->need_key = 1;
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    d->keep = av_frame_alloc();
    if (!d->pkt || !d->frame || !d->keep) {
        vdec_close(d);
        return NULL;
    }
    return d;
}

void vdec_close(vdec *d)
{
    if (!d)
        return;
    avcodec_free_context(&d->ctx);
    av_packet_free(&d->pkt);
    av_frame_free(&d->frame);
    av_frame_free(&d->keep);
    free(d->in);
    free(d);
    atomic_fetch_sub(&open_decoders, 1);
}

typedef struct {
    uint8_t *out;
    size_t n, cap;
} extra_buf;

static int collect_param_sets(void *user, const uint8_t *au, size_t hdr, size_t end)
{
    extra_buf *e = user;
    const unsigned t = au[hdr] & 0x1f;
    if ((t == NAL_SPS || t == NAL_PPS) && e->n + 4 + (end - hdr) <= e->cap) {
        static const uint8_t sc[4] = {0, 0, 0, 1};
        memcpy(e->out + e->n, sc, 4);
        memcpy(e->out + e->n + 4, au + hdr, end - hdr);
        e->n += 4 + (end - hdr);
    }
    return 0;
}

// The codec context, from the first keyframe's SPS and PPS (also given as extradata).
static int open_codec(vdec *d, const uint8_t *au, size_t n)
{
    AVCodecContext *c = avcodec_alloc_context3(d->codec);
    if (!c)
        return -1;
    c->thread_count = d->threads;
    c->thread_type = d->threads > 1 ? FF_THREAD_FRAME : 0;
    extra_buf e = {NULL, 0, n};
    e.out = av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!e.out) {
        avcodec_free_context(&c);
        return -1;
    }
    each_nal(au, n, collect_param_sets, &e);
    c->extradata = e.out; // freed by avcodec_free_context
    c->extradata_size = (int)e.n;
    if (avcodec_open2(c, d->codec, NULL) < 0) {
        avcodec_free_context(&c);
        return -1;
    }
    d->ctx = c;
    return 0;
}

static unsigned elapsed_us(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    int64_t us = (int64_t)(b.tv_sec - a->tv_sec) * 1000000 + (b.tv_nsec - a->tv_nsec) / 1000;
    return us < 0 ? 0 : us > 0xffffffffLL ? 0xffffffffu : (unsigned)us;
}

static void account(vdec *d, const struct timespec *t0)
{
    const unsigned us = elapsed_us(t0);
    d->st.last_us = us;
    d->st.total_us += us;
    d->st.timed++;
    if (us > d->st.max_us)
        d->st.max_us = us;
}

static void fail(vdec *d, const char *why)
{
    d->st.errors++;
    set_error(d, why);
    d->need_key = 1; // what follows references what the decoder lost
    if (d->ctx)
        avcodec_flush_buffers(d->ctx);
}

// Describes the newest picture (d->keep). VDEC_FRAME, or VDEC_ERROR for one we cannot show.
static int hold(vdec *d, vdec_picture *pic)
{
    const AVFrame *f = d->keep;
    d->held = 0;
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {
        fail(d, "unsupported pixel format");
        return VDEC_ERROR;
    }
    const unsigned w = (unsigned)f->width, h = (unsigned)f->height;
    if (!VDEC_SIZE_OK(w, h) || !vdec_nv12_size(w, h)) {
        fail(d, "picture too large");
        return VDEC_ERROR;
    }
    memset(pic, 0, sizeof *pic);
    pic->width = w;
    pic->height = h;
    pic->size = vdec_nv12_size(w, h);
    pic->keyframe = (f->flags & AV_FRAME_FLAG_KEY) != 0;
    pic->pts = f->pts;
    d->st.width = w;
    d->st.height = h;
    d->st.decoded++;
    d->st.keyframes_decoded += pic->keyframe;
    d->held = 1;
    return VDEC_FRAME;
}

int vdec_output(vdec *d, uint8_t *nv12, size_t cap)
{
    if (!d || !d->held || !nv12)
        return -1;
    const AVFrame *f = d->keep;
    const unsigned w = (unsigned)f->width, h = (unsigned)f->height;
    if (cap < vdec_nv12_size(w, h))
        return -1;
    for (unsigned y = 0; y < h; y++)
        memcpy(nv12 + (size_t)y * w, f->data[0] + (size_t)y * (size_t)f->linesize[0], w);
    const unsigned cw = (w + 1) / 2, ch = (h + 1) / 2;
    uint8_t *uv = nv12 + (size_t)w * h;
    for (unsigned y = 0; y < ch; y++) {
        const uint8_t *u = f->data[1] + (size_t)y * (size_t)f->linesize[1];
        const uint8_t *v = f->data[2] + (size_t)y * (size_t)f->linesize[2];
        uint8_t *o = uv + (size_t)y * 2 * cw;
        for (unsigned x = 0; x < cw; x++) {
            o[2 * x] = u[x];
            o[2 * x + 1] = v[x];
        }
    }
    return 0;
}

// Takes every picture the decoder has ready; the newest stays in d->keep. 1 when one came out,
// 0 none, -1 a decode error.
static int receive_all(vdec *d)
{
    int got = 0;
    for (;;) {
        int r = avcodec_receive_frame(d->ctx, d->frame);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
            return got;
        if (r < 0)
            return -1;
        if ((d->frame->flags & AV_FRAME_FLAG_CORRUPT) || d->frame->decode_error_flags) {
            d->st.errors++; // concealed: still shown, but counted
            set_error(d, "corrupt picture (concealed)");
        }
        if (got)
            d->st.decoded++; // a picture overtaken in the same call: decoded, never shown
        av_frame_unref(d->keep);
        av_frame_move_ref(d->keep, d->frame);
        got = 1;
    }
}

int vdec_decode(vdec *d, const uint8_t *au, size_t n, int64_t pts, vdec_picture *pic)
{
    if (d)
        d->held = 0;
    if (!d || !au || !n || n > (64u << 20) || !pic)
        return VDEC_ERROR;
    d->st.units++;
    const uint32_t types = vdec_nal_types(au, n);
    const int idr = (types >> NAL_IDR) & 1;
    if (d->need_key && !idr) {
        d->st.dropped_before_key++;
        return VDEC_DROPPED;
    }
    if (idr && (types >> NAL_SPS & 1)) { // limits from the SPS, before the decoder allocates
        vdec_sps s;
        if (vdec_sps_parse(au, n, &s) != 0) {
            fail(d, "unreadable SPS");
            return VDEC_ERROR;
        }
        if (!VDEC_SIZE_OK(s.width, s.height) || s.chroma_format_idc != 1 || s.bit_depth_luma != 8) {
            fail(d, "SPS outside limits (size/4:2:0/8-bit)");
            return VDEC_ERROR;
        }
    }
    if (!d->ctx) {
        if (!((types >> NAL_SPS) & 1) || !((types >> NAL_PPS) & 1)) {
            d->st.dropped_before_key++;
            set_error(d, "keyframe without SPS/PPS");
            return VDEC_DROPPED;
        }
        if (open_codec(d, au, n) != 0) {
            fail(d, "decoder init failed");
            return VDEC_ERROR;
        }
    }
    if (d->in_cap < n + AV_INPUT_BUFFER_PADDING_SIZE) {
        size_t want = (n + AV_INPUT_BUFFER_PADDING_SIZE + 0xffff) & ~(size_t)0xffff;
        uint8_t *b = realloc(d->in, want);
        if (!b) {
            fail(d, "no memory");
            return VDEC_ERROR;
        }
        d->in = b;
        d->in_cap = want;
    }
    memcpy(d->in, au, n);
    memset(d->in + n, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    d->need_key = 0;
    av_packet_unref(d->pkt);
    d->pkt->data = d->in;
    d->pkt->size = (int)n;
    d->pkt->pts = pts;
    d->pkt->flags = idr ? AV_PKT_FLAG_KEY : 0;
    int got = 0;
    int r = avcodec_send_packet(d->ctx, d->pkt);
    if (r == AVERROR(EAGAIN)) { // output is waiting (not expected: every call drains): take it, retry
        got = receive_all(d);
        r = got < 0 ? -1 : avcodec_send_packet(d->ctx, d->pkt);
    }
    d->pkt->data = NULL;
    d->pkt->size = 0;
    if (r < 0) {
        account(d, &t0);
        fail(d, "packet refused by the decoder");
        return VDEC_ERROR;
    }
    const int more = receive_all(d);
    if (more < 0) {
        account(d, &t0);
        fail(d, "decode error");
        return VDEC_ERROR;
    }
    got |= more;
    int rc = got ? hold(d, pic) : VDEC_NONE;
    account(d, &t0);
    return rc;
}

int vdec_flush(vdec *d, vdec_picture *pic)
{
    if (d)
        d->held = 0;
    if (!d || !d->ctx || !pic)
        return VDEC_NONE;
    avcodec_send_packet(d->ctx, NULL); // AVERROR_EOF after the first call: harmless
    int r = avcodec_receive_frame(d->ctx, d->frame);
    if (r < 0)
        return VDEC_NONE;
    av_frame_unref(d->keep);
    av_frame_move_ref(d->keep, d->frame);
    return hold(d, pic) == VDEC_FRAME ? VDEC_FRAME : VDEC_NONE;
}

void vdec_resync(vdec *d, const char *why)
{
    if (!d)
        return;
    d->need_key = 1;
    d->held = 0;
    if (why)
        set_error(d, why);
    if (d->ctx)
        avcodec_flush_buffers(d->ctx);
}

int vdec_aac_decode(const uint8_t *asc, size_t asc_len, vdec_packet_fn next, void *user, unsigned max_seconds,
                    float **out, size_t *samples, unsigned *rate)
{
    *out = NULL;
    *samples = 0;
    *rate = 0;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    float *pcm = NULL;
    size_t n = 0, cap = 0, in_cap = 0;
    uint8_t *in = NULL;
    const uint8_t *p;
    size_t len;
    if (av_log_get_level() == AV_LOG_INFO)
        av_log_set_level(AV_LOG_FATAL);
    if (!c || !pkt || !f || asc_len > 1024 || !(c->extradata = av_mallocz(asc_len + AV_INPUT_BUFFER_PADDING_SIZE)))
        goto done;
    memcpy(c->extradata, asc, asc_len);
    c->extradata_size = (int)asc_len;
    if (avcodec_open2(c, codec, NULL) < 0)
        goto done;
    while (next(user, &p, &len)) {
        if (!len || len > (1u << 20))
            continue;
        if (len + AV_INPUT_BUFFER_PADDING_SIZE > in_cap) { // the decoder reads past the end: padded copy
            uint8_t *b = realloc(in, len + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!b)
                break;
            in = b;
            in_cap = len + AV_INPUT_BUFFER_PADDING_SIZE;
        }
        memcpy(in, p, len);
        memset(in + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
        pkt->data = in;
        pkt->size = (int)len;
        const int sent = avcodec_send_packet(c, pkt);
        pkt->data = NULL;
        pkt->size = 0;
        if (sent < 0)
            continue; // one bad packet: the rest may be fine
        while (avcodec_receive_frame(c, f) == 0) {
            const int ch = f->ch_layout.nb_channels;
            if (f->format != AV_SAMPLE_FMT_FLTP || ch < 1 || f->sample_rate < 1 || (*rate && *rate != (unsigned)f->sample_rate))
                continue;
            *rate = (unsigned)f->sample_rate;
            const size_t add = (size_t)f->nb_samples;
            if (n + add > (size_t)max_seconds * *rate)
                goto done;
            if (n + add > cap) {
                cap = cap ? cap * 2 : (size_t)*rate * 8;
                while (cap < n + add)
                    cap *= 2;
                float *b = realloc(pcm, cap * sizeof *b);
                if (!b)
                    goto done;
                pcm = b;
            }
            for (size_t i = 0; i < add; i++) {
                float v = 0.0f;
                for (int k = 0; k < ch; k++)
                    v += ((const float *)(const void *)f->extended_data[k])[i];
                pcm[n + i] = v / (float)ch;
            }
            n += add;
        }
    }
done:
    avcodec_free_context(&c);
    av_packet_free(&pkt);
    av_frame_free(&f);
    free(in);
    if (!n) {
        free(pcm);
        return -1;
    }
    *out = pcm;
    *samples = n;
    return 0;
}

#else // no FFmpeg: nothing decodes, nothing is allocated

int vdec_aac_decode(const uint8_t *asc, size_t asc_len, vdec_packet_fn next, void *user, unsigned max_seconds,
                    float **out, size_t *samples, unsigned *rate)
{
    (void)asc, (void)asc_len, (void)next, (void)user, (void)max_seconds;
    *out = NULL;
    *samples = 0;
    *rate = 0;
    return -1;
}

int vdec_available(void)
{
    return 0;
}

vdec *vdec_open(int threads)
{
    (void)threads;
    return NULL;
}

void vdec_close(vdec *d)
{
    (void)d;
}

int vdec_decode(vdec *d, const uint8_t *au, size_t n, int64_t pts, vdec_picture *pic)
{
    (void)d, (void)au, (void)n, (void)pts, (void)pic;
    return VDEC_ERROR;
}

int vdec_output(vdec *d, uint8_t *nv12, size_t cap)
{
    (void)d, (void)nv12, (void)cap;
    return -1;
}

int vdec_flush(vdec *d, vdec_picture *pic)
{
    (void)d, (void)pic;
    return VDEC_NONE;
}

void vdec_resync(vdec *d, const char *why)
{
    (void)d, (void)why;
}

#endif

// ---- latest-wins frame ring --------------------------------------------------------------

void vdec_ring_init(vdec_ring *r)
{
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->mu, NULL);
    r->newest = r->writing = -1;
}

void vdec_ring_free(vdec_ring *r)
{
    for (int i = 0; i < VDEC_RING_SLOTS; i++)
        free(r->s[i].buf);
    pthread_mutex_destroy(&r->mu);
    memset(r, 0, sizeof *r);
    r->newest = r->writing = -1;
}

void vdec_ring_reset(vdec_ring *r, uint32_t tag)
{
    pthread_mutex_lock(&r->mu);
    r->newest = -1;
    r->tag = tag;
    pthread_mutex_unlock(&r->mu);
}

uint8_t *vdec_ring_begin(vdec_ring *r, size_t size)
{
    pthread_mutex_lock(&r->mu);
    int pick = -1;
    for (int i = 0; i < VDEC_RING_SLOTS && pick < 0; i++)
        if (i != r->newest && !r->s[i].readers)
            pick = i;
    if (pick < 0) {
        r->dropped++;
        pthread_mutex_unlock(&r->mu);
        return NULL;
    }
    r->writing = pick;
    vdec_ring_slot *s = &r->s[pick];
    pthread_mutex_unlock(&r->mu);
    // The slot is the producer's alone now (not newest, no reader): grow it outside the lock.
    if (s->cap < size) {
        uint8_t *b = realloc(s->buf, size);
        if (!b) {
            pthread_mutex_lock(&r->mu);
            r->writing = -1;
            r->dropped++;
            pthread_mutex_unlock(&r->mu);
            return NULL;
        }
        s->buf = b;
        s->cap = size;
    }
    return s->buf;
}

void vdec_ring_publish(vdec_ring *r, const vdec_picture *pic, int64_t at_ms)
{
    pthread_mutex_lock(&r->mu);
    if (r->writing >= 0) {
        vdec_ring_slot *s = &r->s[r->writing];
        s->size = pic->size;
        s->width = pic->width;
        s->height = pic->height;
        s->keyframe = pic->keyframe;
        s->pts = pic->pts;
        s->at_ms = at_ms;
        s->seq = ++r->seq;
        r->newest = r->writing;
        r->writing = -1;
    }
    pthread_mutex_unlock(&r->mu);
}

void vdec_ring_abandon(vdec_ring *r)
{
    pthread_mutex_lock(&r->mu);
    r->writing = -1;
    pthread_mutex_unlock(&r->mu);
}

int vdec_ring_read(vdec_ring *r, uint32_t tag, uint64_t after_seq, uint8_t *dst, size_t cap, vdec_ring_info *info)
{
    pthread_mutex_lock(&r->mu);
    if ((tag && r->tag != tag) || r->newest < 0 || r->s[r->newest].seq <= after_seq) {
        pthread_mutex_unlock(&r->mu);
        return 0;
    }
    const int i = r->newest;
    vdec_ring_slot *s = &r->s[i];
    info->width = s->width;
    info->height = s->height;
    info->size = s->size;
    info->keyframe = s->keyframe;
    info->pts = s->pts;
    info->seq = s->seq;
    info->at_ms = s->at_ms;
    if (!dst || cap < s->size) {
        pthread_mutex_unlock(&r->mu);
        return -1;
    }
    s->readers++; // the producer will not take this slot until the copy is done
    pthread_mutex_unlock(&r->mu);
    memcpy(dst, s->buf, info->size);
    pthread_mutex_lock(&r->mu);
    s->readers--;
    pthread_mutex_unlock(&r->mu);
    return 1;
}
