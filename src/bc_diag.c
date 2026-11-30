// SPDX-License-Identifier: AGPL-3.0-or-later
// Owner diagnostics in /data/ps5-discord/broadcast.log (TEST-PLAN-3.md): one line per fact,
// appended, so a failed test can be read back from the console without the app.
//   core start   : version, keep_pad default, MAIN probe, USB audio devices (smoke check)
//   call join    : speaker/mic route, which port type the route plays through, USB devices
//   Go Live start: the same snapshot (broadcast.c adds frames/keyframes/first IDR)
#include "bc_diag.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "build_config.h"
#include "controller_voice.h"
#include "prefs.h"
#include "usb_headset.h"
#include "voice_audio.h"

#define BC_DIAG_DIR "/data/ps5-discord"
#define BC_DIAG_FILE BC_DIAG_DIR "/broadcast.log"

#ifdef __PROSPERO__
int sceAudioOutInit(void);
int sceAudioOutOpen(int user, int type, int index, unsigned grain, unsigned rate, unsigned param);
int sceAudioOutClose(int handle);
int sceAudioOutGetPortState(int handle, void *state);
#endif

void bc_diag_line(const char *fmt, ...)
{
#ifdef __PROSPERO__
    (void)mkdir(BC_DIAG_DIR, 0755);
    FILE *f = fopen(BC_DIAG_FILE, "a");
#else
    FILE *f = fopen("broadcast.log", "a");
#endif
    if (!f)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(f, "[%lld.%03ld] %s\n", (long long)ts.tv_sec, ts.tv_nsec / 1000000, line);
    fclose(f);
}

static const char *choice_name(int c)
{
    static const char *names[] = {"Automatic", "Console/App", "USB controller", "Bluetooth", "USB audio"};
    return c >= 0 && c < 5 ? names[c] : "?";
}

// What a speaker route plays through. "app" = the app/overlay relay, which only ever opens
// sceAudioOutOpen(type 0 = MAIN); MAIN follows Settings > Sound > Output Device.
static const char *port_of(const char *route)
{
    if (!strcmp(route, "app"))
        return "MAIN(type0, follows Settings>Sound>Output Device)";
    if (!strcmp(route, "usb_headset"))
        return "direct USB lease by the core (not a sceAudioOut port)";
    if (!strcmp(route, "bluetooth"))
        return "Bluetooth adapter (not a sceAudioOut port)";
    return "CONTROLLER/REMOTE-PLAY (unexpected in this build)";
}

static void main_probe(void)
{
#ifdef __PROSPERO__
    int init = sceAudioOutInit();
    int h = sceAudioOutOpen(0xff, 0 /* MAIN */, 0, 256, 48000, 1);
    unsigned char st[256];
    memset(st, 0, sizeof st);
    int rc = h >= 0 ? sceAudioOutGetPortState(h, st) : -1;
    // Layout as in the public SceAudioOutPortState: u16 output, u8 channel, u8 pad, i16 volume, u16 reroute.
    unsigned output = (unsigned)(st[0] | st[1] << 8);
    char raw[3 * 16 + 1] = "";
    for (int i = 0; i < 16; i++)
        snprintf(raw + 3 * i, 4, "%02x ", st[i]);
    bc_diag_line("main-probe: init=0x%x open(MAIN)=0x%x getstate=0x%x output=0x%x%s%s%s channels=%u raw16=%s",
                 (unsigned)init, (unsigned)h, (unsigned)rc, output,
                 output & 0x01 ? " [PRIMARY]" : "", output & 0x40 ? " [HEADPHONE]" : "",
                 output & 0x80 ? " [EXTERNAL/USB]" : "", (unsigned)st[2], raw);
    if (h >= 0)
        sceAudioOutClose(h);
#else
    bc_diag_line("main-probe: host build (no sceAudioOut)");
#endif
}

static void usb_list(void)
{
    usb_headset_device d[8];
    size_t n = usb_headset_devices(d, 8);
    bc_diag_line("usb-audio: %zu device(s) seen by the core", n);
    for (size_t i = 0; i < n && i < 8; i++)
        bc_diag_line("usb-audio[%zu]: %04x:%04x \"%s\" uac=%u play=%d rec=%d kernel_attached=%d eligible=%d "
                     "active_out=%d active_in=%d reason=\"%s\"",
                     i, d[i].vid, d[i].pid, d[i].name, d[i].uac_version, d[i].can_play, d[i].can_record,
                     d[i].kernel_driver_attached, d[i].eligible, d[i].active_out, d[i].active_in, d[i].reason);
}

void bc_diag_start(void)
{
    bc_diag_line("===== core start: version %s =====", CORE_VERSION);
    bc_diag_line("prefs: golive_keep_pad=%d golive_method=%d golive_codec=%d golive_quality=%d speaker=%s microphone=%s "
                 "usb_controller_audio=%s",
                 prefs_get("golive_keep_pad"), prefs_get("golive_method"), prefs_get("golive_codec"),
                 prefs_get("golive_quality"), choice_name(prefs_get("speaker")), choice_name(prefs_get("microphone")),
                 cv_usb_audio_enabled() ? "ENABLED" : "disabled (never routes to the DualSense)");
    main_probe();
}

void bc_diag_audio(const char *when)
{
    vau_route_status sp, mic;
    vau_routes(&sp, &mic);
    bc_diag_line("===== %s (core %s) =====", when, CORE_VERSION);
    bc_diag_line("route: output choice=%s effective=%s fallback=%d port=%s", choice_name(sp.choice),
                 sp.effective ? sp.effective : "?", sp.fallback, port_of(sp.effective ? sp.effective : "?"));
    bc_diag_line("route: mic choice=%s effective=%s fallback=%d%s", choice_name(mic.choice),
                 mic.effective ? mic.effective : "?", mic.fallback,
                 mic.effective && !strcmp(mic.effective, "app")
                     ? " (sceAudioInOpen on the foreground user: Settings>Sound>Microphone)" : "");
    bc_diag_line("route: is_main=%s personal_or_pad_speaker_opened=no usb_controller_audio=%s",
                 sp.effective && !strcmp(sp.effective, "app") ? "YES" : "NO",
                 cv_usb_audio_enabled() ? "ENABLED" : "disabled");
    main_probe();
    usb_list();
}
