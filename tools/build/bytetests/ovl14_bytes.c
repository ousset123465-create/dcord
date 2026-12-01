// deliverables-14 byte tests, updated for ovl19: video_mode (src/video_policy.h) is the one video
// switch, default 1 (Thumbnails only); video_receive and video_decode are read DERIVED from it, and
// a write through video_receive only moves video_mode (0 = Off, nonzero while Off = the default).
// The prefs are settable at runtime through prefs_set (the call POST /api/prefs makes, src/web.c
// api_prefs), range-checked and persisted; video_dump defaults to 0 and maps to a frame count as
// documented (src/video_dump.h). Linked against the host core objects like core-data-test; the
// repo is not touched.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "prefs.h"
#include "video_dump.h"

// main.c's, which this test does not link (as tests/core_data.c).
int core_sign_out(void) { return -1; }
void core_quit(int forget_token) { (void)forget_token; }
void core_end_calls(void) {}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    // Defaults before any load and after loading an empty data dir.
    assert(prefs_get("video_mode") == 1 && prefs_get("video_receive") == 1);
    assert(prefs_get("video_dump") == 0);
    char dir[] = "/tmp/ovl14-prefs-XXXXXX";
    assert(mkdtemp(dir));
    prefs_load(dir, 0x1bc54b44);
    assert(prefs_get("video_mode") == 1 && prefs_get("video_receive") == 1 && prefs_get("video_dump") == 0);
    puts("prefs_default ok: video_mode=1 (video_receive derived 1) video_dump=0 (before and after load of an empty dir)");

    // Runtime set (what api_prefs does for {"video_receive":0/1,"video_mode":2,"video_dump":1}).
    assert(prefs_set("video_receive", 0) == 0 && prefs_get("video_mode") == 0 && prefs_get("video_receive") == 0);
    assert(prefs_set("video_receive", 1) == 0 && prefs_get("video_mode") == 1 && prefs_get("video_receive") == 1);
    assert(prefs_set("video_mode", 2) == 0 && prefs_get("video_receive") == 1);
    assert(prefs_set("video_receive", 1) == 0 && prefs_get("video_mode") == 2); // nonzero keeps Full
    assert(prefs_set("video_dump", 1) == 0 && prefs_get("video_dump") == 1);
    assert(prefs_set("video_receive", 2) == -1 && prefs_set("video_mode", 3) == -1 && prefs_get("video_mode") == 2);
    assert(prefs_set("video_dump", 601) == -1 && prefs_set("video_dump", -1) == -1 && prefs_get("video_dump") == 1);
    assert(prefs_set("video_dump", 600) == 0 && prefs_get("video_dump") == 600);
    puts("prefs_set ok: video_receive moves video_mode, video_mode 0..2, video_dump 0..600, out-of-range refused");

    // Persisted: a fresh load reads the saved values back.
    assert(prefs_set("video_dump", 1) == 0);
    prefs_load(dir, 0x1bc54b44);
    assert(prefs_get("video_mode") == 2 && prefs_get("video_receive") == 1 && prefs_get("video_dump") == 1);
    char path[256], line[128];
    snprintf(path, sizeof path, "%s/prefs-1bc54b44", dir);
    FILE *f = fopen(path, "r");
    assert(f);
    int vm = 0, vd = 0;
    while (fgets(line, sizeof line, f)) {
        vm += strcmp(line, "video_mode 2\n") == 0;
        vd += strcmp(line, "video_dump 1\n") == 0;
    }
    fclose(f);
    assert(vm == 1 && vd == 1);
    // Video Off and dump 0: receive reads 0 after a reload.
    assert(prefs_set("video_mode", 0) == 0 && prefs_set("video_dump", 0) == 0);
    prefs_load(dir, 0x1bc54b44);
    assert(prefs_get("video_receive") == 0 && prefs_get("video_dump") == 0);
    puts("prefs_persist ok: saved file has 'video_mode 2' / 'video_dump 1', reload reads them, Off restores receive 0");

    // video_dump -> frames (video_dump.h).
    assert(vdump_frames_wanted(0) == 0 && vdump_frames_wanted(-5) == 0);
    assert(vdump_frames_wanted(1) == VDUMP_DEFAULT_FRAMES && VDUMP_DEFAULT_FRAMES == 30);
    assert(vdump_frames_wanted(2) == 2 && vdump_frames_wanted(600) == 600 && vdump_frames_wanted(9999) == VDUMP_MAX_FRAMES);
    assert(VDUMP_MAX_BYTES == 32u << 20 && VDUMP_QUEUE_BYTES == 8u << 20);
    puts("vdump_frames_wanted ok: 0->0, 1->30, 2->2, 600->600, 9999->600; caps 32 MB total, 8 MB queue");

    snprintf(path, sizeof path, "rm -rf '%s'", dir);
    if (system(path) != 0)
        puts("could not remove the temp dir");
    puts("ovl14 byte tests: all passed");
    return 0;
}
