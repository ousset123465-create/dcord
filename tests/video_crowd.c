// SPDX-License-Identifier: AGPL-3.0-or-later
// 10 and more cameras (deliverables 1360): per-frame work bounded, no tile starving another.
// Drives the pure policies the app and the core run (src/video_upload.h, ...) through a call of 4 to
// 16 cameras: page scrolling, a camera joining mid-call, a loss burst on one peer. Each scenario runs
// twice: "before" is the rule the code had (written out here, as it was), "after" the new one. The
// numbers printed are the ones in the report; the asserts hold the budgets.
//
// What is a model here (not the console): the cost of a glTexSubImage2D is linear in bytes and seeded
// from the one console figure (12.5 ms for an RGBA picture, read as 640x360: video_upload.h); the
// actual console rate must be measured ([HWDEC] cost / [VUP] lines).
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "video_live.h"
#include "video_policy.h"
#include "video_upload.h"
#include "video_keyreq.h"
#include "video_recover.h"

#define UI_FRAME_US 16667.0
#define MAX_CAMS 24

static int cmp_d(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static double pct(double *v, int n, int p)
{
    if (!n)
        return 0.0;
    qsort(v, (size_t)n, sizeof *v, cmp_d);
    int i = n * p / 100;
    return v[i >= n ? n - 1 : i];
}

// ---- (a) uploads on the UI thread ---------------------------------------------------------------
// The UI loop for 10 s. A UI frame lasts the longer of 16.7 ms (60 fps) and its own work: 5 ms of
// drawing plus the uploads it did, so a frame that uploads a lot is a long frame and more pictures
// are waiting at the next (what the console shows as stutter). The app shows at most VLIVE_BUDGET
// live tiles (the page in view, video_live.h); each gets a picture every tile_ms, the client thread
// fetching one at a time so arrivals are spread. Optionally a watched stream (the viewer, 640x360,
// 30 fps), uploaded first each frame it has a picture. scroll_ms: the page moves (4 new tiles: their
// first upload is a create_texture, same bytes). join_ms: a camera joins (a slot if the page has room).
typedef struct {
    int cams, watched, legacy;
    unsigned tile_w, tile_h, tile_ms;
    int scroll_ms, join_ms;
    double true_scale; // the real rate against the seed (the estimator must learn it)
} up_cfg;
typedef struct {
    double tile_max_us, tile_p99_us, ui_max_ms, ui_p99_ms, ui_fps, wait_max_ms;
    int frames, over_budget, single_over; // frames whose tile work passed the budget; of those, one picture
    double fps_min, fps_max;              // pictures shown per second, per tile in view (fairness)
    unsigned dropped;                     // pictures replaced before upload (coalesced)
} up_out;

#define DRAW_US 5000.0

static up_out run_uploads(up_cfg c)
{
    up_out o;
    memset(&o, 0, sizeof o);
    const double total_us = 10e6;
    enum { MAXF = 4000 };
    double *tile_us = calloc(MAXF, sizeof(double)), *ui_ms = calloc(MAXF, sizeof(double));
    vup_cost cost;
    vup_cost_init(&cost);
    vup_item items[VLIVE_BUDGET];
    memset(items, 0, sizeof items);
    double arrived_us[VLIVE_BUDGET], since_us[VLIVE_BUDGET];
    unsigned uploads[VLIVE_BUDGET];
    int cams = c.cams, page = 0, live_n = 0, f = 0;
    o.fps_min = 1e9;
    const uint32_t tile_bytes = c.tile_w * c.tile_h * 4, watch_bytes = 640 * 360 * 4;
    const double rate = VUP_SEED_NS_PER_BYTE * c.true_scale; // ns a byte, the "GPU"
    double now = 0.0, prev = -1.0;
    for (; now < total_us && f < MAXF; f++) {
        int repage = f == 0;
        if (c.join_ms && now >= c.join_ms * 1000.0 && cams == c.cams)
            cams++, repage = 1; // the new camera: a tile on the current page if there is room
        if (c.scroll_ms && f && (int)(prev / 1000.0) / c.scroll_ms != (int)(now / 1000.0) / c.scroll_ms)
            page++, repage = 1;
        if (repage) {
            for (int i = 0; i < live_n; i++) { // the old page's tiles: their rates close
                const double secs = (now - since_us[i]) / 1e6;
                if (secs >= 0.9) {
                    const double r = uploads[i] / secs;
                    o.fps_min = r < o.fps_min ? r : o.fps_min;
                    o.fps_max = r > o.fps_max ? r : o.fps_max;
                }
            }
            const int pages = (cams + VLIVE_BUDGET - 1) / VLIVE_BUDGET;
            const int first = (page % pages) * VLIVE_BUDGET;
            live_n = 0;
            for (int k = first; k < cams && live_n < VLIVE_BUDGET; k++) { // camera k takes a live slot
                memset(&items[live_n], 0, sizeof items[live_n]);
                uploads[live_n] = 0;
                arrived_us[live_n] = -1.0;
                since_us[live_n] = now;
                live_n++;
            }
        }
        // Arrivals since the last UI frame: tile i at (i * tile_ms / 4 + k * tile_ms).
        for (int i = 0; i < live_n; i++) {
            const double phase = i * c.tile_ms * 1000.0 / VLIVE_BUDGET, per = c.tile_ms * 1000.0;
            const long k_now = (long)floor((now - phase) / per), k_prev = (long)floor((prev - phase) / per);
            if (now >= phase && k_now != k_prev) {
                if (items[i].pending)
                    o.dropped++;
                else
                    arrived_us[i] = now;
                vup_arrive(&items[i], tile_bytes, i == 0 /* the first tile of the page: focused */);
            }
        }
        // The watched stream at 30 fps: a picture in every frame that crosses a 33.3 ms boundary.
        double watch_us = 0.0;
        if (c.watched && (long)floor(now / 33333.0) != (long)floor(prev / 33333.0)) {
            watch_us = rate * watch_bytes / 1000.0;
            vup_learn(&cost, watch_bytes, (uint64_t)watch_us);
        }
        double spent = 0.0;
        int n_up = 0;
        if (c.legacy) { // before: every picture that came, this frame
            for (int i = 0; i < live_n; i++)
                if (items[i].pending) {
                    spent += rate * items[i].bytes / 1000.0;
                    if (arrived_us[i] >= 0 && (now - arrived_us[i]) / 1000.0 > o.wait_max_ms)
                        o.wait_max_ms = (now - arrived_us[i]) / 1000.0;
                    arrived_us[i] = -1.0;
                    items[i].pending = 0;
                    uploads[i]++;
                    n_up++;
                }
        } else {
            int done[VLIVE_BUDGET];
            double planned;
            const double budget = watch_us >= VUP_BUDGET_US ? 0.0 : VUP_BUDGET_US - watch_us;
            const int k = vup_plan(items, live_n, &cost, budget, done, &planned);
            for (int j = 0; j < k; j++) {
                const int i = done[j];
                const double us = rate * items[i].bytes / 1000.0;
                vup_learn(&cost, items[i].bytes, (uint64_t)us);
                spent += us;
                if (arrived_us[i] >= 0 && (now - arrived_us[i]) / 1000.0 > o.wait_max_ms)
                    o.wait_max_ms = (now - arrived_us[i]) / 1000.0;
                arrived_us[i] = -1.0;
                uploads[i]++;
            }
            n_up = k;
            vup_frame_end(items, live_n, done, k);
        }
        tile_us[f] = spent;
        if (spent > o.tile_max_us)
            o.tile_max_us = spent;
        const double work = DRAW_US + watch_us + spent;
        const double frame = work > UI_FRAME_US ? work : UI_FRAME_US;
        ui_ms[f] = frame / 1000.0;
        if (ui_ms[f] > o.ui_max_ms)
            o.ui_max_ms = ui_ms[f];
        if (now >= 500000.0 && spent > VUP_BUDGET_US + 1.0) { // after a half-second warm-up of the estimator
            o.over_budget++;
            o.single_over += n_up == 1;
        }
        prev = now;
        now += frame;
    }
    for (int i = 0; i < live_n; i++) {
        const double secs = (now - since_us[i]) / 1e6;
        if (secs >= 0.9) {
            const double r = uploads[i] / secs;
            o.fps_min = r < o.fps_min ? r : o.fps_min;
            o.fps_max = r > o.fps_max ? r : o.fps_max;
        }
    }
    o.frames = f;
    o.ui_fps = f / (now / 1e6);
    o.tile_p99_us = pct(tile_us, f, 99);
    o.ui_p99_ms = pct(ui_ms, f, 99);
    free(tile_us);
    free(ui_ms);
    return o;
}

static void print_up(const char *label, up_cfg c, up_out o)
{
    printf("  %-6s cams=%2d watched=%d tiles %ux%u@%ufps: tile uploads/frame max %5.2f p99 %5.2f ms | UI frame max %5.2f "
           "p99 %5.2f ms, %4.1f fps | frames with tiles over %.0f ms: %d (one picture: %d) | tile fps min %4.1f max %4.1f, "
           "longest wait %3.0f ms, coalesced %u\n",
           label, c.cams, c.watched, c.tile_w, c.tile_h, 1000 / c.tile_ms, o.tile_max_us / 1000.0, o.tile_p99_us / 1000.0,
           o.ui_max_ms, o.ui_p99_ms, o.ui_fps, VUP_BUDGET_US / 1000.0, o.over_budget, o.single_over, o.fps_min, o.fps_max,
           o.wait_max_ms, o.dropped);
}

static void test_uploads(void)
{
    printf("(a) UI-thread texture uploads, budget %.1f ms of tiles per UI frame (60 fps), max wait %u frames\n",
           VUP_BUDGET_US / 1000.0, VUP_MAX_WAIT_FRAMES);
    // Unit: coalescing and order.
    {
        vup_cost cst;
        vup_cost_init(&cst);
        vup_item it[3];
        memset(it, 0, sizeof it);
        vup_arrive(&it[0], 1000, 0);
        vup_arrive(&it[0], 1000, 0); // replaced: still one pending
        vup_arrive(&it[1], 1000, 1);
        int done[3];
        double pl;
        int k = vup_plan(it, 3, &cst, VUP_BUDGET_US, done, &pl);
        assert(k == 2 && done[0] == 1 && done[1] == 0); // same wait: the focused first
        it[0].waited = 2;
        k = vup_plan(it, 3, &cst, VUP_BUDGET_US, done, &pl);
        assert(k == 2 && done[0] == 0 && done[1] == 1); // a longer wait goes before focus
        vup_frame_end(it, 3, done, k);
        assert(!it[0].pending && !it[1].pending);
        // A picture over the whole budget goes alone when the frame is free, waits when the watched took it.
        vup_arrive(&it[2], 640 * 360 * 4, 0);
        assert(vup_plan(it, 3, &cst, VUP_BUDGET_US - 3000, done, &pl) == 0);
        it[2].waited = VUP_MAX_WAIT_FRAMES;
        assert(vup_plan(it, 3, &cst, VUP_BUDGET_US - 3000, done, &pl) == 1 && done[0] == 2);
        // The estimator learns a faster GPU.
        for (int i = 0; i < 40; i++)
            vup_learn(&cst, 100000, 100);
        assert(fabs(cst.ns_per_byte - 1.0) < 0.2);
    }
    // Before (b): tiles as large as the ladder lets a 2x2 page's tiles get (Full mode T3 640x360 at
    // 15 fps; the default mode T1 320x180 at 10 fps), the watched stream on, the page scrolling every
    // 2 s from 8 cameras, a camera joining at 5 s.
    const int cams[] = {4, 8, 12, 16};
    const unsigned sizes[2][3] = {{640, 360, 66}, {320, 180, 100}};
    for (int z = 0; z < 2; z++)
        for (size_t ci = 0; ci < sizeof cams / sizeof cams[0]; ci++) {
            up_cfg c = {cams[ci], 1, 1, sizes[z][0], sizes[z][1], sizes[z][2], cams[ci] > VLIVE_BUDGET ? 2000 : 0,
                        5000, 1.0};
            const up_out before = run_uploads(c);
            c.legacy = 0;
            const up_out after = run_uploads(c);
            print_up("before", c, before);
            print_up("after", c, after);
            // The budget: past the warm-up, tile work over 4 ms only ever as one single picture.
            assert(after.over_budget == after.single_over);
            assert(after.ui_p99_ms <= before.ui_p99_ms + 0.01 && after.ui_max_ms <= before.ui_max_ms + 0.01);
            // No tile starves: every tile in view gets pictures, the least served within 1/3 of the most,
            // and none waits longer than VUP_MAX_WAIT_FRAMES of the slowest frames plus one.
            assert(after.fps_min > 0.0 && after.fps_min * 3.0 >= after.fps_max);
            assert(after.wait_max_ms <= (VUP_MAX_WAIT_FRAMES + 1) * after.ui_max_ms);
        }
    // The estimator: the real rate 1.3x the seed, learned within the warm-up.
    {
        up_cfg c = {12, 1, 0, 320, 180, 100, 2000, 5000, 1.3};
        const up_out o = run_uploads(c);
        print_up("after", c, o);
        assert(o.over_budget == o.single_over);
    }
    // With (b), a crowded call's tiles are T0 (160x90, 5 fps): every tile picture fits beside the watched.
    up_cfg c = {12, 1, 1, 160, 90, 200, 2000, 5000, 1.0};
    const up_out before = run_uploads(c);
    c.legacy = 0;
    const up_out after = run_uploads(c);
    print_up("before", c, before);
    print_up("after", c, after);
    assert(after.over_budget == 0 && after.fps_min * 1.2 >= after.fps_max);
}

// ---- (b) what each camera costs: layer, decode, upload --------------------------------------------
// The call's N cameras on a 2x2 page (large tiles: role FULL) plus one watched stream. Each sender
// offers three simulcast layers (quality 25/50/100, about 150/500/1500 kbit/s). Before: the ladder's
// cap per role (vmode_role_cap); after: vmode_role_cap_crowd. A tile's ladder is assumed to have
// climbed to its cap (the stable case). Decode cost: 2.5 ms per 640x360 frame (the console's
// hardware figure), scaled by pixels; upload: (a)'s model. Off-page cameras: op 15 quality 0.
static const int layer_q[3] = {25, 50, 100};
static const int layer_kbps[3] = {150, 500, 1500};

typedef struct {
    int tile_tier, layer, decoders, off_page_zero;
    double kbps, decode_ms_s, upload_ms_s;
} cost_out;

static cost_out camera_costs(int mode, int cams, int crowd_rule)
{
    cost_out o;
    memset(&o, 0, sizeof o);
    const int live = cams < VLIVE_BUDGET ? cams : VLIVE_BUDGET;
    const int cap = crowd_rule ? vmode_role_cap_crowd(mode, VROLE_FULL, cams) : vmode_role_cap(mode, VROLE_FULL);
    const int start = crowd_rule ? vmode_start_tier_crowd(mode, VROLE_FULL, cams) : vmode_start_tier(mode, VROLE_FULL);
    assert(start <= cap);
    o.tile_tier = cap;
    int single = 0;
    o.layer = vq_pick_layer(layer_q, NULL, 3, cap, &single);
    const vq_tier *t = &vq_tier_table[cap];
    const double px = (double)t->w * t->h;
    o.decoders = live;
    o.kbps = live * layer_kbps[o.layer];
    o.decode_ms_s = live * t->fps * 2.5 * px / (640.0 * 360.0);
    o.upload_ms_s = live * t->fps * VUP_SEED_NS_PER_BYTE * px * 4 / 1e6;
    // The watched stream is the same before and after (its own ladder): not counted.
    o.off_page_zero = cams - live; // voice.c video_wants_tick stops every camera off the list by name
    return o;
}

static void test_layers(void)
{
    printf("(b) crowded call (>= %d cameras): tiles held at T0, the lowest simulcast layer\n", VCROWD_CAMERAS);
    const int cams[] = {2, 4, 6, 8, 10, 12, 16};
    for (int mode = VMODE_THUMBS; mode <= VMODE_FULL; mode++)
        for (size_t i = 0; i < sizeof cams / sizeof cams[0]; i++) {
            const cost_out b = camera_costs(mode, cams[i], 0), a = camera_costs(mode, cams[i], 1);
            printf("  mode %-15s cams=%2d decoders %d, off-page at q0 %2d | before T%d layer q%-3d %5.0f kbit/s decode %5.1f ms/s "
                   "upload %6.1f ms/s | after T%d layer q%-3d %5.0f kbit/s decode %5.1f ms/s upload %6.1f ms/s\n",
                   vmode_name(mode), cams[i], a.decoders, a.off_page_zero, b.tile_tier, layer_q[b.layer], b.kbps,
                   b.decode_ms_s, b.upload_ms_s, a.tile_tier, layer_q[a.layer], a.kbps, a.decode_ms_s, a.upload_ms_s);
            assert(a.decoders <= VLIVE_BUDGET && a.off_page_zero == cams[i] - a.decoders);
            if (cams[i] >= VCROWD_CAMERAS) // the lowest layer, never more work than before
                assert(a.tile_tier == 0 && a.layer == 0 && a.decode_ms_s <= b.decode_ms_s && a.upload_ms_s <= b.upload_ms_s);
            else // a small call is unchanged
                assert(a.tile_tier == b.tile_tier && a.layer == b.layer);
        }
    // The watched stream keeps its ladder in a crowd; Off stays off.
    assert(vmode_role_cap_crowd(VMODE_FULL, VROLE_WATCH, 16) == VQ_TIERS - 1);
    assert(vmode_role_cap_crowd(VMODE_OFF, VROLE_FULL, 16) < 0);
    assert(vmode_role_cap_crowd(VMODE_FULL, VROLE_THUMB, 16) == 0);
    // A ladder in a crowd never climbs past T0, however long it is good.
    vq_ladder l;
    vq_ladder_start(&l, vmode_start_tier_crowd(VMODE_FULL, VROLE_FULL, 12), vmode_role_cap_crowd(VMODE_FULL, VROLE_FULL, 12));
    vq_sample smp = {0, 0, 0, 0, 0, 0, 0};
    for (int s = 0; s < 30; s++) {
        smp.decrypted += 5, smp.decode_timed += 5, smp.decode_us_total += 5000, smp.app_consumed += 5;
        vq_ladder_step(&l, &smp, s * 1000);
    }
    assert(l.tier == 0);
    // Per UI frame, a/b together: 12 cameras, tiles at T0 with the budget, against T3 tiles without.
    up_cfg before = {12, 1, 1, 640, 360, 66, 2000, 5000, 1.0}, after = {12, 1, 0, 160, 90, 200, 2000, 5000, 1.0};
    const up_out ob = run_uploads(before), oa = run_uploads(after);
    printf("  12 cameras, Full mode, per UI frame: before (T3 tiles, no budget) tiles max %.2f ms, UI frame p99 %.2f ms, "
           "%.1f fps | after (a)+(b) tiles max %.2f ms, UI frame p99 %.2f ms, %.1f fps\n",
           ob.tile_max_us / 1000.0, ob.ui_p99_ms, ob.ui_fps, oa.tile_max_us / 1000.0, oa.ui_p99_ms, oa.ui_fps);
    assert(oa.tile_max_us <= VUP_BUDGET_US);
}

// ---- the core's receive path, millisecond by millisecond (c, d) ------------------------------------
// The video thread of voice_audio.c as a model: the cameras on the live list (VLIVE_BUDGET, the page in
// view) and the watched stream send 30 fps; a P frame is 6 packets (watched 20), a keyframe 120 (watched
// 250), sent over 10 ms. Datagrams queue (VQ_SLOTS 1024; overflow loses them) for one thread that has
// 1 ms of time per ms: 5 us a datagram, 1 ms to decode a P frame, 5 ms a keyframe. A broken or missing
// frame makes the stream wait for a keyframe and want a PLI; a PLI is answered by a keyframe 50 ms later.
// Rules compared: PLI pacing (before: per stream only; after: video_keyreq.h), the backlog skip (before:
// every stream when the queue passes VDEC_BACKLOG; after: video_recover.h), the stall watch (before:
// none; after: video_recover.h).
#define SIM_STREAMS (VLIVE_BUDGET + 1) // slot VLIVE_BUDGET: the watched stream
#define SIM_Q 1024
#define SIM_BACKLOG (SIM_Q / 2)
#define SIM_RTT 50
#define SIM_MS 12000

typedef struct {
    int cams, scroll_ms, join_ms;
    int loss_peer, loss_from, loss_to;   // camera index, 30 % of its frames lost in [from, to)
    int slow_peer, slow_from, slow_to;   // its decode takes 80 ms a frame
    int wedge_peer, wedge_at;            // its decoder gives no picture until closed
    int pacer, recover;                  // the new rules
} sim_cfg;
typedef struct {
    int max_pli_100ms, max_key_pkts_50ms, q_peak;
    unsigned overflow, plis, innocent_skips;
    double innocent_gap_ms, first_pic_ms, culprit_back_ms;
    unsigned resyncs, reopens;
} sim_out;

typedef struct {
    int on, cam, have_key_ever, need_key, skip, want, wedged, unwedged;
    int64_t since, last_pli, key_at, last_pic, view_at, first_pic;
    unsigned frame;
    int frame_broken;
    vrec_load load;
    vrec_stream watch;
} sim_st;
typedef struct {
    short s;
    unsigned frame;
    unsigned char last, key;
} sim_pkt;

#define WANT(x) do { if (!(x)->want) (x)->want = 1, (x)->since = t; } while (0)
static unsigned lcg = 12345;
static unsigned rnd(void) { return lcg = lcg * 1103515245u + 12345u, (lcg >> 16) & 0x7fff; }

static sim_out run_core(sim_cfg c)
{
    sim_out o;
    memset(&o, 0, sizeof o);
    lcg = 12345;
    static sim_pkt q[SIM_Q];
    int qh = 0, qn = 0;
    sim_st st[SIM_STREAMS];
    memset(st, 0, sizeof st);
    vkr_pacer pacer;
    vkr_init(&pacer);
    vrec_load total;
    memset(&total, 0, sizeof total);
    static int pli_at[SIM_MS], key_pkts_at[SIM_MS];
    memset(pli_at, 0, sizeof pli_at);
    memset(key_pkts_at, 0, sizeof key_pkts_at);
    int cams = c.cams, page = 0;
    double busy = 0.0; // thread time owed (ms)
    // A stream's outgoing frame: packets queued over the next ms (key: 12 a ms over 10 ms).
    int sending[SIM_STREAMS], send_key[SIM_STREAMS];
    unsigned send_frame[SIM_STREAMS];
    memset(sending, 0, sizeof sending);
    const int64_t culprit_end = c.loss_peer >= 0 ? c.loss_to : c.slow_peer >= 0 ? c.slow_to : c.wedge_peer >= 0 ? c.wedge_at : -1;
    const int culprit = c.loss_peer >= 0 ? c.loss_peer : c.slow_peer >= 0 ? c.slow_peer : c.wedge_peer;
    o.culprit_back_ms = -1.0;
    for (int t = 0; t < SIM_MS; t++) {
        // The live list: the page in view (scroll, join), the watched stream always.
        int repage = t == 0;
        if (c.join_ms && t == c.join_ms)
            cams++, repage = 1;
        if (c.scroll_ms && t && t % c.scroll_ms == 0)
            page++, repage = 1;
        if (repage) {
            const int pages = (cams + VLIVE_BUDGET - 1) / VLIVE_BUDGET, first = (page % pages) * VLIVE_BUDGET;
            int want_cam[VLIVE_BUDGET], nw = 0;
            for (int k = first; k < cams && nw < VLIVE_BUDGET; k++)
                want_cam[nw++] = k;
            for (int i = 0; i < VLIVE_BUDGET; i++) { // who left: memory and decoder go (video_live_apply)
                int keep = 0;
                for (int k = 0; k < nw; k++)
                    keep |= st[i].on && st[i].cam == want_cam[k];
                if (!keep)
                    memset(&st[i], 0, sizeof st[i]);
            }
            for (int k = 0; k < nw; k++) {
                int have = 0;
                for (int i = 0; i < VLIVE_BUDGET; i++)
                    have |= st[i].on && st[i].cam == want_cam[k];
                for (int i = 0; !have && i < VLIVE_BUDGET; i++)
                    if (!st[i].on) {
                        memset(&st[i], 0, sizeof st[i]);
                        st[i].on = 1, st[i].cam = want_cam[k], st[i].need_key = 1, st[i].want = 1, st[i].since = t;
                        st[i].last_pli = -1, st[i].key_at = -1, st[i].view_at = t, st[i].first_pic = -1;
                        vrec_init(&st[i].watch);
                        have = 1;
                    }
            }
            if (t == 0) {
                sim_st *w = &st[VLIVE_BUDGET];
                w->on = 1, w->cam = 1000, w->need_key = 1, w->want = 1, w->since = 0, w->last_pli = -1, w->key_at = -1;
                w->first_pic = -1;
                vrec_init(&w->watch);
            }
        }
        // Senders: a frame every 33 ms (phase per camera); a keyframe if one was asked for.
        for (int i = 0; i < SIM_STREAMS; i++) {
            sim_st *x = &st[i];
            if (!x->on)
                continue;
            const int big = i == VLIVE_BUDGET;
            if ((t + x->cam * 7) % 33 == 0) {
                const int key = x->key_at >= 0 && t >= x->key_at;
                if (key)
                    x->key_at = -1;
                sending[i] = key ? (big ? 250 : 120) : (big ? 20 : 6);
                send_key[i] = key;
                send_frame[i] = ++x->frame;
                const int lost = c.loss_peer == x->cam && t >= c.loss_from && t < c.loss_to && rnd() % 100 < 30;
                if (lost)
                    sending[i] = 0, x->frame_broken = 1; // the whole frame (and the stream's sequence) broken
            }
            const int now_pkts = send_key[i] ? (sending[i] < 25 ? sending[i] : 25) : sending[i];
            for (int k = 0; k < now_pkts; k++) {
                sending[i]--;
                if (send_key[i])
                    key_pkts_at[t]++;
                if (qn == SIM_Q) { // the queue is full: the datagram is lost (st_vq_full)
                    o.overflow++;
                    x->frame_broken = 1;
                    continue;
                }
                sim_pkt *p = &q[(qh + qn++) % SIM_Q];
                p->s = (short)i, p->frame = send_frame[i], p->last = sending[i] == 0, p->key = (unsigned char)send_key[i];
            }
        }
        if (qn > o.q_peak)
            o.q_peak = qn;
        // The video thread: 1 ms of work a ms.
        busy -= 1.0;
        if (busy < 0.0)
            busy = 0.0;
        int active = 0;
        for (int i = 0; i < SIM_STREAMS; i++)
            active += st[i].on && !st[i].need_key;
        while (qn && busy < 1.0) {
            const sim_pkt p = q[qh];
            qh = (qh + 1) % SIM_Q, qn--;
            busy += 0.005;
            sim_st *x = &st[p.s];
            if (!x->on || !p.last)
                continue;
            // A whole frame: decode it, or skip it.
            if (x->frame_broken) {
                x->frame_broken = 0;
                if (!p.key) {
                    x->need_key = 1;
                    WANT(x);
                    continue;
                }
            }
            if (p.key)
                x->need_key = 0, x->skip = 0, x->have_key_ever = 1;
            if (x->need_key) {
                WANT(x);
                continue;
            }
            if (!p.key && !x->skip) {
                int skip = 0;
                if (c.recover) {
                    skip = vrec_should_skip((unsigned)qn, SIM_BACKLOG, vrec_load_now(&x->load, t), vrec_load_now(&total, t), active);
                } else
                    skip = qn > SIM_BACKLOG; // every stream, whatever its share
                if (skip) {
                    x->skip = 1;
                    WANT(x);
                    if (x->cam != culprit)
                        o.innocent_skips++;
                }
            }
            if (x->skip) {
                if (x->cam != culprit)
                    o.innocent_skips++;
                continue;
            }
            double cost = p.key ? 5.0 : 1.0;
            if (x->cam == c.slow_peer && t >= c.slow_from && t < c.slow_to)
                cost = 80.0;
            busy += cost;
            vrec_load_add(&x->load, t, cost * 1000.0);
            vrec_load_add(&total, t, cost * 1000.0);
            if (x->cam == c.wedge_peer && t >= c.wedge_at && !x->wedged && !x->unwedged)
                x->wedged = 1;
            if (x->wedged) { // no picture comes out
                if (c.recover) {
                    const int act = vrec_unit(&x->watch, t);
                    if (act == VREC_RESYNC) // a resync alone does not clear this wedge (the worst case)
                        x->need_key = 1, o.resyncs++;
                    else if (act == VREC_REOPEN)
                        x->wedged = 0, x->need_key = 1, o.reopens++, x->unwedged = 1;
                    if (act != VREC_OK)
                        WANT(x);
                }
                continue;
            }
            vrec_picture(&x->watch, t);
            if (x->first_pic < 0) {
                x->first_pic = t;
                if (p.s < VLIVE_BUDGET && x->view_at > 0 && t - x->view_at > o.first_pic_ms)
                    o.first_pic_ms = t - x->view_at;
            }
            if (x->last_pic && x->cam != culprit && t > 1500 && t - x->last_pic > o.innocent_gap_ms)
                o.innocent_gap_ms = t - x->last_pic;
            if (culprit >= 0 && x->cam == culprit && t >= culprit_end && o.culprit_back_ms < 0 && x->last_pic < culprit_end)
                o.culprit_back_ms = t - culprit_end;
            x->last_pic = t;
        }
        // Keyframe requests.
        vkr_cand cand[SIM_STREAMS];
        for (int i = 0; i < SIM_STREAMS; i++) {
            cand[i].want = st[i].on && st[i].want;
            cand[i].urgent = !st[i].have_key_ever || i == VLIVE_BUDGET;
            cand[i].since_ms = st[i].since;
            cand[i].last_ms = st[i].last_pli;
        }
        for (;;) {
            int pick = -1;
            if (c.pacer)
                pick = vkr_pick(&pacer, cand, SIM_STREAMS, t);
            else
                for (int i = 0; i < SIM_STREAMS && pick < 0; i++)
                    if (cand[i].want && (cand[i].last_ms < 0 || t - cand[i].last_ms >= VRTP_PLI_MIN_MS))
                        pick = i;
            if (pick < 0)
                break;
            cand[pick].want = 0;
            st[pick].want = 0, st[pick].last_pli = t, st[pick].key_at = t + SIM_RTT;
            pli_at[t]++;
            o.plis++;
        }
    }
    for (int t = 0; t < SIM_MS; t++) {
        int a = 0, b = 0;
        for (int k = t; k < t + 100 && k < SIM_MS; k++)
            a += pli_at[k];
        for (int k = t; k < t + 50 && k < SIM_MS; k++)
            b += key_pkts_at[k];
        o.max_pli_100ms = a > o.max_pli_100ms ? a : o.max_pli_100ms;
        o.max_key_pkts_50ms = b > o.max_key_pkts_50ms ? b : o.max_key_pkts_50ms;
    }
    return o;
}

static void print_core(const char *label, sim_out o)
{
    printf("  %-6s PLIs %3u (max %d in 100 ms) | keyframe packets max %4d in 50 ms | queue peak %4d, lost to overflow %4u | "
           "other tiles: skipped frames %4u, longest freeze %5.0f ms | new tile first picture max %4.0f ms | "
           "troubled peer back %5.0f ms after | resyncs %u reopens %u\n",
           label, o.plis, o.max_pli_100ms, o.max_key_pkts_50ms, o.q_peak, o.overflow, o.innocent_skips,
           o.innocent_gap_ms, o.first_pic_ms, o.culprit_back_ms, o.resyncs, o.reopens);
}

static void test_keyreq(void)
{
    printf("(c) keyframe requests: urgent one per %d ms, others one per %d ms, per stream one per %d ms\n",
           VKR_URGENT_SPACING_MS, VKR_SPACING_MS, VRTP_PLI_MIN_MS);
    {   // Unit: urgent first, spacing, per-stream limit.
        vkr_pacer p;
        vkr_init(&p);
        vkr_cand c[3] = {{1, 0, 0, -1}, {1, 1, 5, -1}, {1, 1, 3, -1}};
        assert(vkr_pick(&p, c, 3, 10) == 2); // the oldest urgent
        c[2].want = 0;
        assert(vkr_pick(&p, c, 3, 20) == -1); // spacing
        assert(vkr_pick(&p, c, 3, 35) == 1);
        c[1].want = 0;
        assert(vkr_pick(&p, c, 3, 100) == -1 && vkr_pick(&p, c, 3, 185) == 0);
        c[0].last_ms = 185;
        assert(vkr_pick(&p, c, 3, 1000) == -1); // its own limit
    }
    // 12 cameras on at once, the page scrolling every 2 s, a camera joining at 5 s (on the page in view
    // at that moment), the watched stream on. The backlog rule is the old one in both: this is (c) alone.
    sim_cfg c = {12, 2000, 5000, -1, 0, 0, -1, 0, 0, -1, 0, 0, 0};
    const sim_out b = run_core(c);
    c.pacer = 1;
    const sim_out a = run_core(c);
    printf("  12 cameras, scroll every 2 s, a camera joins at 5 s:\n");
    print_core("before", b);
    print_core("after", a);
    assert(a.max_pli_100ms <= 100 / VKR_URGENT_SPACING_MS);
    assert(a.max_key_pkts_50ms <= b.max_key_pkts_50ms && a.q_peak <= b.q_peak && a.overflow <= b.overflow);
    // A tile scrolled into view still gets its keyframe quickly: its first picture within 300 ms.
    assert(a.first_pic_ms > 0 && a.first_pic_ms <= 300);
}

static void test_recover(void)
{
    printf("(d) one peer's trouble: skip only streams over their share of decode time; stall watch %d ms, reopen on "
           "the %dnd stall in %d s\n", VREC_STALL_MS, VREC_REOPEN_AFTER, VREC_WINDOW_MS / 1000);
    {   // Unit: the share rule and the watch.
        assert(!vrec_should_skip(100, 512, 900, 1000, 4));
        assert(vrec_should_skip(0, 512, VREC_HOG_US, VREC_HOG_US * 1.2, 4) && !vrec_should_skip(0, 512, VREC_HOG_US, VREC_HOG_US, 1));
        assert(vrec_should_skip(600, 512, 900, 1000, 4) && !vrec_should_skip(600, 512, 30, 1000, 4));
        assert(vrec_should_skip(600, 512, 250, 1000, 4)); // even load: everyone, as before
        vrec_load l = {0, 0};
        vrec_load_add(&l, 0, 1000);
        assert(fabs(vrec_load_now(&l, VREC_HALF_LIFE_MS) - 500) < 1);
        vrec_stream w;
        vrec_init(&w);
        int acts[3] = {0}, n = 0;
        for (int t = 0; t < 6000 && n < 2; t += 33) {
            const int a = vrec_unit(&w, t);
            if (a)
                acts[n++] = a;
        }
        assert(acts[0] == VREC_RESYNC && acts[1] == VREC_REOPEN && w.resyncs == 1 && w.reopens == 1);
        vrec_picture(&w, 7000);
        assert(vrec_unit(&w, 7033) == VREC_OK);
    }
    // 12 cameras (the page with camera 1 in view, the watched stream on), keyframe pacing on in both.
    struct {
        const char *what;
        sim_cfg c;
    } sc[] = {
        {"loss burst: camera 1 loses 30 % of its frames from 4 s to 6 s", {12, 0, 5000, 1, 4000, 6000, -1, 0, 0, -1, 0, 0, 0}},
        {"slow decoder: camera 1 takes 80 ms a frame from 4 s to 7 s", {12, 0, 5000, -1, 0, 0, 1, 4000, 7000, -1, 0, 0, 0}},
        {"stalled decoder: camera 1 gives no picture from 4 s", {12, 0, 5000, -1, 0, 0, -1, 0, 0, 1, 4000, 0, 0}},
    };
    for (size_t i = 0; i < sizeof sc / sizeof sc[0]; i++) {
        sim_cfg c = sc[i].c;
        const sim_out b = run_core(c); // the old code: no pacing, the global backlog rule, no watch
        c.pacer = c.recover = 1;
        const sim_out a = run_core(c);
        printf("  12 cameras, %s:\n", sc[i].what);
        print_core("before", b);
        print_core("after", a);
        // The other tiles never starve: no skipped frame, no freeze past 3 frame times. A slow decoder
        // holds the one video thread while it decodes (80 ms a call here): until the hog rule sees it
        // (two calls) the others wait on it, so that case is bounded at 200 ms and below the old one.
        assert(a.innocent_skips == 0);
        assert(c.slow_peer >= 0 ? a.innocent_gap_ms <= 200.0 && a.innocent_gap_ms < b.innocent_gap_ms
                                : a.innocent_gap_ms <= 100.0);
        // The troubled camera comes back without a rejoin, within 2 s of its trouble ending
        // (the stall: two watches of VREC_STALL_MS and their keyframe round trips).
        assert(a.culprit_back_ms >= 0.0 && a.culprit_back_ms <= (c.wedge_peer >= 0 ? 2.0 * VREC_STALL_MS + 1000 : 2000.0));
        assert(a.q_peak <= SIM_Q && a.overflow <= b.overflow);
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_uploads();
    test_layers();
    test_keyreq();
    test_recover();
    printf("video crowd: all passed\n");
    return 0;
}
