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

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_uploads();
    test_layers();
    printf("video crowd: all passed\n");
    return 0;
}
