// SPDX-License-Identifier: AGPL-3.0-or-later
#include "overlay.h"

#include <cJSON.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __PROSPERO__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "broadcast.h"
#include "controller_voice.h"
#include "chat.h"
#include "elf_send.h"
#include "headset.h"
#include "prefs.h"
#include "audio_route.h"
#include "stream.h"
#include "user_audio.h"
#include "gateway.h"
#include "http.h"
#include "log.h"
#include "notify.h"
#include "overlay_lists.h"
#include "png_circle.h"
#include "utf8_safe.h"
#include "voice.h"
#include "voice_audio.h"

// The overlay engine's data folder (overlay/src/core/protocol.hpp parent_dir).
#define OVERLAY_DIR "/data/dcord/overlay"
#define APP_ASSETS "/data/homebrew/PPSA99072/assets" // the app's /app0/assets
#define IDLE_LINE "3|x|o|0||0||||||" // state x: the core quit (the overlay goes inert)
// overlay/src/core/protocol.hpp Command, written by the overlay (Builder::send).
typedef struct {
    uint64_t signature, seq;
    char text[48];
} overlay_command;
#define OVERLAY_MAGIC 0x31434f504c564f44ULL
#define OVERLAY_TEXT_MAX 8192
// protocol.hpp Outbox (send.bin), written by the overlay (Builder::send_text).
typedef struct {
    uint64_t signature, seq;
    uint32_t len, reserved;
    char channel[24];
    char text[OVERLAY_TEXT_MAX];
} overlay_outbox;
#define MAX_PEOPLE 8
#define AVATAR_PX 128 // round PNGs in OVERLAY_DIR/av, scaled down by the overlay

// Copies at most n bytes of src, whole UTF-8 characters only; the line's separators (| , ~ ^ ;)
// and control characters become spaces.
// ovl35: always well-formed UTF-8 (utf8_safe.h): a character cut in half upstream is dropped, any
// other ill-formed byte becomes '?'.
static int put(char *out, int cap, int at, const char *src, int n)
{
    int len = n;
    if (at + len >= cap)
        len = cap - 1 - at;
    if (len < 0 || at >= cap)
        return at;
    len = (int)utf8_copy(out + at, (size_t)(cap - at), src, (size_t)len, 1);
    for (int i = 0; i < len; i++) {
        const char c = out[at + i];
        if (c == '|' || c == ',' || c == '~' || c == '^' || c == ';')
            out[at + i] = ' ';
    }
    at += len;
    out[at] = 0;
    return at;
}

static int sep(char *out, int cap, int at, char c)
{
    if (at + 1 < cap) {
        out[at++] = c;
        out[at] = 0;
    }
    return at;
}

int overlay_glance_enabled(int mode, int talking)
{
    return mode == 2 || (mode == 1 && talking);
}

int overlay_line(char *line, int cap, char state, char me, int glance, const char *live, int viewers,
                 const char *call, const char *timer, const char *quality, const char *settings,
                 const overlay_headset *bt, const overlay_person *people, int count, const char *audio)
{
    if (cap <= 0)
        return 0;
    line[0] = 0;
    if (cap > 2048)
        cap = 2048; // the engine reads 2047 bytes at most
    const int audio_len = (int)strlen(audio);
    if (audio_len && audio_len + 1 >= cap)
        return 0;
    const int limit = cap - (audio_len ? audio_len + 1 : 0);
    // Build the fixed fields before checking space: never emit a partial field.
    char header[640];
    char *out = header;
    cap = sizeof header;
    int at = snprintf(out, (size_t)cap, "3|%c|%c|%d|", state, me, glance ? 1 : 0);
    at = put(out, cap, at, live, 16);
    at += snprintf(out + at, (size_t)(cap - at), "|%d|", viewers);
    at = put(out, cap, at, call, 40);
    at = sep(out, cap, at, '|');
    at = put(out, cap, at, timer, 12);
    at = sep(out, cap, at, '|');
    at = put(out, cap, at, quality, 24);
    at = sep(out, cap, at, '|');
    at = put(out, cap, at, settings, 80);
    at = sep(out, cap, at, '|');
    // The headset: on~connected address~address^name;... (paired ones, up to four)
    at += snprintf(out + at, (size_t)(cap - at), "%d~", bt->on);
    at = put(out, cap, at, bt->connected, 17);
    at = sep(out, cap, at, '~');
    for (int i = 0; i < bt->count && i < 4; i++) {
        if (i)
            at = sep(out, cap, at, ';');
        at = put(out, cap, at, bt->addr[i], 17);
        at = sep(out, cap, at, '^');
        at = put(out, cap, at, bt->name[i], 32);
    }
    at = sep(out, cap, at, '|');
    if (at >= limit)
        return 0;
    memcpy(line, header, (size_t)at + 1);
    out = line;
    cap = limit;
    int first = 1;
    // In the order given (the call's voice-state order, stable): who talks is only a flag here. A
    // "talking first" order moved rows under the panel's cursor while several people spoke (ovl35).
    for (int i = 0; i < count; i++) {
        const overlay_person *p = people + i;
        char one[160];
        int n = put(one, (int)sizeof one, 0, p->id, 23);
        n = sep(one, (int)sizeof one, n, '~');
        n = put(one, (int)sizeof one, n, p->avatar, 63);
        n = sep(one, (int)sizeof one, n, '~');
        n = put(one, (int)sizeof one, n, p->name, 32);
        n = sep(one, (int)sizeof one, n, '~');
        n = sep(one, (int)sizeof one, n, p->flag);
        // Media markers after the flag (discord_app.inc decode_person_flags): old panels read
        // flag[0] only. Nothing is added for audio-only people, so their bytes are unchanged.
        if (p->live)
            n = sep(one, (int)sizeof one, n, 'L');
        if (p->cam)
            n = sep(one, (int)sizeof one, n, 'C');
        if (at + !first + n >= cap)
            break; // full: the rest do not fit
        if (!first)
            out[at++] = ',';
        memcpy(out + at, one, (size_t)n + 1);
        at += n;
        first = 0;
    }
    if (audio_len) {
        out[at++] = '|';
        memcpy(out + at, audio, (size_t)audio_len + 1);
        at += audio_len;
    }
    return at;
}

int overlay_line_talk(char *line, int cap, int len, int has_audio, const char *talk)
{
    const int tn = talk ? (int)strlen(talk) : 0;
    const int need = (has_audio ? 1 : 2) + tn;
    if (len <= 0 || tn == 0 || len + need >= cap)
        return len;
    if (!has_audio)
        line[len++] = '|'; // an empty audio field
    line[len++] = '|';
    memcpy(line + len, talk, (size_t)tn + 1);
    return len + tn;
}

static const char *app_route_name[2] = {"TV / Controller", "TV / Controller"}; // [input]

void overlay_audio_app_names(const char *output, const char *input)
{
    app_route_name[0] = output ? output : "TV / Controller";
    app_route_name[1] = input ? input : "TV / Controller";
}

static int audio_usb_mode = -1, audio_usb_scanning;

void overlay_audio_usb_mode(int mode, int scanning)
{
    audio_usb_mode = mode;
    audio_usb_scanning = scanning;
}

// As the app's usb_selectable (call_devices.hpp): Automatic leaves PS5-held headsets alone, Off all.
static int audio_usb_usable(const usb_headset_device *d)
{
    return audio_usb_mode < 0 || (audio_usb_mode != 3 && !(d->kernel_driver_attached && audio_usb_mode == 0));
}

// Trailing audio field: out_vid.out_pid.in_vid.in_pid;in:selected:choice.vid.pid~name,...;out:selected:...
// Names are UTF-8 bytes percent-escaped into ASCII; six options per direction.
// Choice 0 includes the effective device, up to 39 bytes; other names use up to 28.
int overlay_audio_field(char *out, int cap, int controller, const char *bt_name, int bt_mic,
                        const usb_headset_device *usb, int count, int speaker, int microphone, int out_vid, int out_pid, int in_vid, int in_pid,
                        const char *output_owner, const char *input_owner)
{
    // parked: restore choice 2 and availability with core cv_usb_audio_enabled().
    controller = 0;
    if (speaker == 2) speaker = 1;
    if (microphone == 2) microphone = 1;
    if (cap < 32) { if (cap > 0) out[0] = 0; return 0; }
    int at = snprintf(out, (size_t)cap, "%d.%d.%d.%d", out_vid, out_pid, in_vid, in_pid);
    for (int input = 1; input >= 0; input--) {
        const int vid = input ? in_vid : out_vid, pid = input ? in_pid : out_pid;
        struct { int choice, vid, pid; const char *name; } options[6] = {{0, 0, 0, "Automatic"}};
        char automatic[40] = "Automatic", usb_name[32], held[6][40];
        const char *owner = input ? input_owner : output_owner;
        const char *active = NULL;
        if (owner && !strcmp(owner, "app")) active = app_route_name[input];
        else if (owner && (!strcmp(owner, "controller") || !strcmp(owner, "remote_play"))) active = app_route_name[input];
        else if (owner && !strcmp(owner, "bluetooth")) active = bt_name;
        else if (owner && !strcmp(owner, "usb_headset"))
            for (int i = 0; i < count; i++)
                if (input ? usb[i].active_in : usb[i].active_out) {
                    snprintf(usb_name, sizeof usb_name, "USB audio %04x:%04x", usb[i].vid, usb[i].pid);
                    active = usb[i].name[0] ? usb[i].name : usb_name;
                    break;
                }
        if (active && *active && (input ? microphone : speaker) == 0) { // only while Automatic is the choice
            int bytes = (int)strlen(active);
            if (bytes > 27) bytes = 27; // 39 bytes minus "Automatic (" and ')'.
            while (bytes && ((unsigned char)active[bytes] & 0xc0) == 0x80) bytes--;
            snprintf(automatic, sizeof automatic, "Automatic (%.*s)", bytes, active);
        }
        options[0].name = automatic;
        int n = 1, selected = 0;
        options[n].choice = 1; options[n++].name = app_route_name[input]; // the Call output / input device
        if (bt_name && *bt_name && (!input || bt_mic)) {
            options[n].choice = 3; options[n++].name = bt_name;
        }
        if (controller) { options[n].choice = 2; options[n++].name = "USB controller"; }
        for (int pass = 0; pass < 2; pass++) // Keep the saved device visible within the six-option limit.
            for (int i = 0; i < count && n < 6; i++)
                if ((usb[i].vid == vid && usb[i].pid == pid) == (pass == 0) && audio_usb_usable(&usb[i]) &&
                    (input ? usb[i].can_record : usb[i].can_play)) {
                    options[n].choice = 4; options[n].vid = usb[i].vid; options[n].pid = usb[i].pid;
                    options[n++].name = usb[i].name[0] ? usb[i].name : "USB audio";
                }
        for (int i = 0; i < count && n < 6; i++) // for information: the PS5 has it, or USB headset is Off
            if (!audio_usb_usable(&usb[i]) && (input ? usb[i].can_record : usb[i].can_play)) {
                snprintf(held[n], sizeof held[n], "%s%.30s", usb[i].kernel_driver_attached ? "PS5 uses " : "USB Off: ",
                         usb[i].name[0] ? usb[i].name : "USB audio");
                options[n].choice = 5; options[n].vid = usb[i].vid; options[n].pid = usb[i].pid;
                options[n].name = held[n]; n++;
            }
        if (audio_usb_scanning && !count && n < 6) {
            options[n].choice = 5; options[n++].name = "Scanning for devices...";
        }
        for (int i = 0; i < n; i++)
            if (options[i].choice == (input ? microphone : speaker) &&
                (options[i].choice != 4 || (options[i].vid == vid && options[i].pid == pid))) selected = i;
        char direction[720];
        int len = snprintf(direction, sizeof direction, ";%s:%d:", input ? "in" : "out", selected);
        for (int i = 0; i < n; i++) {
            len += snprintf(direction + len, sizeof direction - (size_t)len, "%s%d.%d.%d~",
                            i ? "," : "", options[i].choice, options[i].vid, options[i].pid);
            const unsigned char *name = (const unsigned char *)options[i].name;
            int bytes = (int)strlen(options[i].name);
            const int max_bytes = i == 0 ? 39 : 28;
            if (bytes > max_bytes) bytes = max_bytes;
            while (bytes && (name[bytes] & 0xc0) == 0x80) bytes--;
            for (int j = 0; j < bytes; j++) {
                const unsigned char c = name[j];
                if (c >= 0x20 && c < 0x7f && !strchr("%|;:,~", c)) direction[len++] = (char)c;
                else len += snprintf(direction + len, sizeof direction - (size_t)len, "%%%02X", c);
            }
            direction[len] = 0;
        }
        if (at + len >= cap) { out[0] = 0; return 0; }
        memcpy(out + at, direction, (size_t)len + 1);
        at += len;
    }
    return at;
}

// The typed message in the outbox file: its seq (0 when there is none, or it is not valid) and
// the text, NUL-terminated, into text (cap at least OVERLAY_TEXT_MAX + 1), and the chat's channel id
// into channel (digits, "" for the call's chat).
uint64_t overlay_read_outbox(const char *path, char *text, size_t cap, char *channel, size_t channel_cap)
{
    static overlay_outbox box; // the feed and tests only; 8 KB stays off the small thread stacks
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    const int ok = fread(&box, 1, sizeof box, f) == sizeof box && fgetc(f) == EOF;
    fclose(f);
    if (!ok || box.signature != OVERLAY_MAGIC || box.len == 0 || box.len > sizeof box.text || cap <= box.len)
        return 0;
    const size_t n = strnlen(box.channel, sizeof box.channel);
    if (n >= sizeof box.channel || n >= channel_cap || strspn(box.channel, "0123456789") != n)
        return 0; // an id is digits only: it goes into a URL
    memcpy(channel, box.channel, n + 1);
    memcpy(text, box.text, box.len);
    text[box.len] = 0;
    return box.seq;
}

// ---- the chat feed ----------------------------------------------------------------------------
// Whole characters, at most n bytes of src (and cap-1 in all) at out[at]; control characters (tab and
// newline separate the feed's fields and records) become spaces.
// ovl35: always well-formed UTF-8 (utf8_safe.h); a server name cut in half in a char[64] upstream
// reached the Chat tab's header as a broken character before.
static int put_text(char *out, int cap, int at, const char *src, int n)
{
    int len = n;
    if (at + len >= cap)
        len = cap - 1 - at;
    if (len < 0 || at >= cap)
        return at;
    return at + (int)utf8_copy(out + at, (size_t)(cap - at), src, (size_t)len, 1);
}

// A tab, then put_text.
static int tab_put(char *out, int cap, int at, const char *src, int n)
{
    if (at + 1 >= cap)
        return at;
    out[at++] = '\t';
    return put_text(out, cap, at, src, n);
}

// The feed with the messages from skip on and the first nmen mentions; -1 when it does not fit in cap.
static int chat_build(char *out, int cap, const overlay_chat *c, int skip, int nmen, time_t now)
{
    char one[1024];
    int at = 0, n;
#define APPEND_LINE()                                                                                                  \
    do {                                                                                                               \
        if (at + n + 1 >= cap)                                                                                         \
            return -1;                                                                                                 \
        memcpy(out + at, one, (size_t)n);                                                                              \
        out[at += n] = '\n';                                                                                           \
        out[++at] = 0;                                                                                                 \
    } while (0)
    n = snprintf(one, sizeof one, "H\t%c\t", c->kind == 'c' || c->kind == 'd' ? c->kind : '-');
    n = put_text(one, sizeof one, n, c->chan, 23);
    n = tab_put(one, sizeof one, n, c->title, 64);
    n = tab_put(one, sizeof one, n, c->sub, 64);
    n = tab_put(one, sizeof one, n, c->icon, 63);
    n += snprintf(one + n, sizeof one - (size_t)n, "\t%d\t", c->unseen < 0 ? 0 : c->unseen);
    n = put_text(one, sizeof one, n, c->focus, 23);
    n += snprintf(one + n, sizeof one - (size_t)n, "\t%d", c->rev < 0 ? 0 : c->rev);
    APPEND_LINE();
    for (int i = skip; i < c->nmsg; i++) {
        const overlay_msg *m = c->msgs + i;
        n = snprintf(one, sizeof one, "M\t");
        n = put_text(one, sizeof one, n, m->id, 23);
        n = tab_put(one, sizeof one, n, m->avatar, 63);
        n = tab_put(one, sizeof one, n, m->name, 32);
        n = tab_put(one, sizeof one, n, m->time, 11);
        n += snprintf(one + n, sizeof one - (size_t)n, "\t%d\t", m->mine ? 1 : 0);
        n = put_text(one, sizeof one, n, m->text, 120);
        APPEND_LINE();
    }
    for (int i = 0; i < nmen; i++) {
        const overlay_mention *m = c->men + i;
        char age[12];
        overlay_age(age, sizeof age, (long)(now - m->at));
        n = snprintf(one, sizeof one, "N\t");
        n = put_text(one, sizeof one, n, m->id, 23);
        n = tab_put(one, sizeof one, n, m->chan, 23);
        n = tab_put(one, sizeof one, n, m->place, 76);
        n = tab_put(one, sizeof one, n, m->avatar, 63);
        n = tab_put(one, sizeof one, n, m->name, 32);
        n = tab_put(one, sizeof one, n, age, 7);
        n = tab_put(one, sizeof one, n, m->text, 120);
        APPEND_LINE();
    }
#undef APPEND_LINE
    return at;
}

int overlay_chat_feed(char *out, int cap, const overlay_chat *c, time_t now)
{
    if (cap > OVERLAY_FEED_MAX)
        cap = OVERLAY_FEED_MAX;
    const int nmsg = c->nmsg < OVERLAY_MSGS ? c->nmsg : OVERLAY_MSGS;
    const int nmen = c->nmen < OVERLAY_MENTIONS ? c->nmen : OVERLAY_MENTIONS;
    int n = -1;
    for (int skip = 0; n < 0 && skip <= nmsg; skip++) // the oldest messages go first
        n = chat_build(out, cap, c, skip, nmen, now);
    for (int m = nmen - 1; n < 0 && m >= 0; m--) // then the oldest mentions
        n = chat_build(out, cap, c, nmsg, m, now);
    if (n < 0) { // not even the header fits
        if (cap > 0)
            out[0] = 0;
        n = 0;
    }
    return n;
}

void overlay_age(char *out, size_t cap, long s)
{
    if (s < 60)
        snprintf(out, cap, "now");
    else if (s < 3600)
        snprintf(out, cap, "%ldm", s / 60);
    else if (s < 86400)
        snprintf(out, cap, "%ldh", s / 3600);
    else
        snprintf(out, cap, "%ldd", s / 86400);
}

void overlay_clock(char *out, size_t cap, const struct tm *tm)
{
    snprintf(out, cap, "%d:%02d %s", tm->tm_hour % 12 ? tm->tm_hour % 12 : 12, tm->tm_min, tm->tm_hour < 12 ? "AM" : "PM");
}

int overlay_mention_add(overlay_chat *c, const overlay_mention *m)
{
    for (int i = 0; i < c->nmen; i++)
        if (strcmp(c->men[i].id, m->id) == 0)
            return 0;
    for (int i = 0; m->dm && i < c->nmen; i++) // a DM is one entry: its latest message
        if (c->men[i].dm && strcmp(c->men[i].chan, m->chan) == 0) {
            memmove(c->men + i, c->men + i + 1, (size_t)(c->nmen - i - 1) * sizeof *c->men);
            c->nmen--;
            break;
        }
    int pos = 0;
    while (pos < c->nmen && c->men[pos].at >= m->at)
        pos++;
    if (pos >= OVERLAY_MENTIONS)
        return 0; // older than the ten kept
    if (c->nmen < OVERLAY_MENTIONS)
        c->nmen++;
    memmove(c->men + pos + 1, c->men + pos, (size_t)(c->nmen - 1 - pos) * sizeof *c->men);
    c->men[pos] = *m;
    return 1;
}

int overlay_msg_add(overlay_chat *c, const overlay_msg *m)
{
    for (int i = 0; i < c->nmsg; i++)
        if (strcmp(c->msgs[i].id, m->id) == 0)
            return 0;
    if (c->nmsg == OVERLAY_MSGS) {
        memmove(c->msgs, c->msgs + 1, (size_t)(OVERLAY_MSGS - 1) * sizeof *c->msgs);
        c->nmsg--;
    }
    c->msgs[c->nmsg++] = *m;
    return 1;
}

int overlay_msg_edit(overlay_chat *c, const char *id, const char *text)
{
    for (int i = 0; i < c->nmsg; i++)
        if (strcmp(c->msgs[i].id, id) == 0) {
            snprintf(c->msgs[i].text, sizeof c->msgs[i].text, "%s", text);
            return 1;
        }
    return 0;
}

int overlay_msg_remove(overlay_chat *c, const char *id)
{
    for (int i = 0; i < c->nmsg; i++)
        if (strcmp(c->msgs[i].id, id) == 0) {
            memmove(c->msgs + i, c->msgs + i + 1, (size_t)(c->nmsg - i - 1) * sizeof *c->msgs);
            c->nmsg--;
            return 1;
        }
    return 0;
}

int overlay_write_file(const char *path, const char *data)
{
    char tmp[256];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
        return -1;
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return -1;
    const int ok = fputs(data, f) >= 0;
    if (fclose(f) != 0 || !ok || rename(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

int overlay_log_stamp(char *out, size_t cap, time_t sec, long ms, uint64_t mono)
{
    struct tm tm;
    if (!out || !cap)
        return -1;
    if (sec < 0)
        sec = 0;
    if (ms < 0 || ms > 999)
        ms = 0;
    if (!gmtime_r(&sec, &tm))
        return -1;
    const int n = snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03ldZ mono=%llu core: ", tm.tm_year + 1900,
                           tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms, (unsigned long long)mono);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

#ifdef __PROSPERO__
#define OVERLAY_LOG "/data/dcord/overlay.log" // the worker's /user/data/dcord/overlay.log
static pthread_mutex_t overlay_log_mu = PTHREAD_MUTEX_INITIALIZER;
// One line in overlay.log, appended in one write (the worker in ShellUI writes the same file).
static void overlay_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void overlay_log(const char *fmt, ...)
{
    char line[512];
    struct timespec wall = {0}, mono = {0};
    clock_gettime(CLOCK_REALTIME, &wall);
    clock_gettime(CLOCK_MONOTONIC, &mono);
    int n = overlay_log_stamp(line, sizeof line, wall.tv_sec, wall.tv_nsec / 1000000,
                              (uint64_t)mono.tv_sec * 1000 + (uint64_t)mono.tv_nsec / 1000000);
    if (n < 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    const int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m < 0)
        return;
    const size_t len = strlen(line);
    line[len] = '\n';
    line[len + 1] = 0;
    pthread_mutex_lock(&overlay_log_mu);
    struct stat sb;
    if (stat(OVERLAY_LOG, &sb) == 0 && sb.st_size > 1024 * 1024) // the worker's limit too (log_rotation.hpp)
        rename(OVERLAY_LOG, "/data/dcord/overlay.prev.log");
    FILE *f = fopen(OVERLAY_LOG, "a");
    if (f) {
        fputs(line, f);
        fclose(f);
    }
    pthread_mutex_unlock(&overlay_log_mu);
}

static int speaking(cJSON *ids, const char *id)
{
    cJSON *v;
    cJSON_ArrayForEach(v, ids)
        if (cJSON_IsString(v) && strcmp(v->valuestring, id) == 0)
            return 1;
    return 0;
}

static void clock_text(char *out, size_t cap, long s)
{
    if (s >= 3600)
        snprintf(out, cap, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else
        snprintf(out, cap, "%ld:%02ld", s / 60, s % 60);
}

// The avatar's file stem: <id>_<hash>, or <id>_e<n> for Discord's default picture.
static void avatar_key(const chat_person *p, char *out, size_t cap)
{
    if (p->avatar[0])
        snprintf(out, cap, "%s_%s", p->id, p->avatar);
    else
        snprintf(out, cap, "%s_e%llu", p->id, (strtoull(p->id, NULL, 10) >> 22) % 6);
}

static int discord_cdn(const char *host)
{
    return strcmp(host, "cdn.discordapp.com") == 0;
}

typedef struct {
    unsigned char *data;
    size_t n;
} grow_buffer;

static int to_memory(void *user, const void *data, size_t len)
{
    grow_buffer *b = user;
    unsigned char *more = realloc(b->data, b->n + len);
    if (!more)
        return 0;
    memcpy(more + b->n, data, len);
    b->data = more;
    b->n += len;
    return 1;
}

// One missing avatar per call (a download is a fraction of a second): fetched, cut round and
// kept under its key. A failed one waits a minute.
static void fetch_avatars(const chat_person *people, int count)
{
    static char failed[16][64];
    static time_t failed_at[16];
    for (int i = 0; i < count; i++) {
        char key[64], path[160], url[200];
        avatar_key(&people[i], key, sizeof key);
        snprintf(path, sizeof path, OVERLAY_DIR "/av/%s.png", key);
        struct stat st;
        if (stat(path, &st) == 0)
            continue;
        int skip = 0;
        for (int f = 0; f < 16; f++)
            skip |= strcmp(failed[f], key) == 0 && time(NULL) - failed_at[f] < 60;
        if (skip)
            continue;
        if (people[i].avatar[0])
            snprintf(url, sizeof url, "https://cdn.discordapp.com/avatars/%s/%s.png?size=%d", people[i].id,
                     people[i].avatar, AVATAR_PX);
        else
            snprintf(url, sizeof url, "https://cdn.discordapp.com/embed/avatars/%s.png", strrchr(key, 'e') + 1);
        grow_buffer b = {0};
        int ok = http_get_url(url, discord_cdn, 2u << 20, to_memory, &b) == 200;
        char tmp[176];
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE *out = ok ? fopen(tmp, "wb") : NULL;
        ok = out && png_circle(b.data, b.n, AVATAR_PX, out) == 0;
        if (out)
            ok = fclose(out) == 0 && ok;
        ok = ok && rename(tmp, path) == 0;
        free(b.data);
        if (!ok) {
            remove(tmp);
            static int next;
            snprintf(failed[next], sizeof failed[next], "%s", key);
            failed_at[next] = time(NULL);
            next = (next + 1) % 16;
            LOG("overlay: avatar %s not fetched", key);
        }
        return; // one per call
    }
}

// The avatars the call shows, for avatar_thread: downloads stay off the feed's loop, which
// writes the beat every second (a slow download made the overlay think the core was gone).
static pthread_mutex_t avatar_mu = PTHREAD_MUTEX_INITIALIZER;
static chat_person avatar_want[MAX_PEOPLE];
static int avatar_count;
// The chat's and the mentions' authors, and a DM's person (chat_tick).
#define EXTRA_PEOPLE (OVERLAY_MSGS + OVERLAY_MENTIONS + 2)
static chat_person extra_want[EXTRA_PEOPLE];
static int extra_count;
// The friends in voice and the top of the friends list (lists_tick): their avatars. The rest of the
// friends list shows the default picture (a few hundred downloads for one tab would crowd the queue).
#define ROSTER_AVATARS 24
#define LISTS_AVATARS (OVL_MAX_CALL + OVL_MAX_FRIENDS + ROSTER_AVATARS) // ovl37: our call's people first
static chat_person lists_want[LISTS_AVATARS];
static int lists_count;

static void *avatar_thread(void *arg)
{
    (void)arg;
    static chat_person people[MAX_PEOPLE], extra[EXTRA_PEOPLE], friends[LISTS_AVATARS];
    for (;;) {
        pthread_mutex_lock(&avatar_mu);
        const int count = avatar_count, more = extra_count, nfriends = lists_count;
        memcpy(people, avatar_want, sizeof people);
        memcpy(extra, extra_want, sizeof extra);
        memcpy(friends, lists_want, sizeof friends);
        pthread_mutex_unlock(&avatar_mu);
        fetch_avatars(people, count);
        fetch_avatars(extra, more);
        fetch_avatars(friends, nfriends);
        usleep(200000);
    }
    return NULL;
}

static uint64_t mono_ms(void);

static char cur_call[24]; // the call's channel while in one (the feed thread's)

static int outdated(void);

static void compose(char *line, int cap, time_t *live_since)
{
    char *text = voice_state_json();
    cJSON *v = text ? cJSON_Parse(text) : NULL;
    free(text);
    const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(v, "state"));
    const char *channel = cJSON_GetStringValue(cJSON_GetObjectItem(v, "channel"));
    const char state = !st ? '-' : strcmp(st, "connected") == 0 ? 'c'
                       : strcmp(st, "idle") == 0 || strcmp(st, "error") == 0 ? '-' : 'j';
    const char me = cJSON_IsTrue(cJSON_GetObjectItem(v, "deaf")) ? 'd'
                    : (cJSON_IsTrue(cJSON_GetObjectItem(v, "mute")) ||
                       cJSON_IsTrue(cJSON_GetObjectItem(v, "system_mute"))) ? 'm' : 'o';
    const double since = cJSON_GetNumberValue(cJSON_GetObjectItem(v, "since_ms"));
    chat_person people[MAX_PEOPLE];
    overlay_person shown[MAX_PEOPLE];
    char call[64] = "";
    int count = state != '-' && channel ? chat_call_people(channel, call, sizeof call, people, MAX_PEOPLE) : 0;
    int talking = 0;
    for (int i = 0; i < count; i++) {
        overlay_person *p = shown + i;
        snprintf(p->id, sizeof p->id, "%s", people[i].id);
        snprintf(p->name, sizeof p->name, "%s", people[i].name);
        char key[64], path[160];
        avatar_key(&people[i], key, sizeof key);
        snprintf(path, sizeof path, OVERLAY_DIR "/av/%s.png", key);
        struct stat sb;
        snprintf(p->avatar, sizeof p->avatar, "%s", stat(path, &sb) == 0 ? key : "");
        p->flag = speaking(cJSON_GetObjectItem(v, "speaking"), people[i].id) ? 't'
                  : people[i].deaf ? 'd' : people[i].muted ? 'm' : '-';
        p->live = people[i].live; // self_stream / self_video, read with the rest under chat's lock
        p->cam = people[i].cam;
        talking |= p->flag == 't';
    }
    snprintf(cur_call, sizeof cur_call, "%s", state != '-' && channel && strlen(channel) < sizeof cur_call ? channel : "");
    cJSON_Delete(v);
    pthread_mutex_lock(&avatar_mu);
    memcpy(avatar_want, people, sizeof(chat_person) * (size_t)count);
    avatar_count = count;
    pthread_mutex_unlock(&avatar_mu);

    char timer[16] = "";
    if (state == 'c' && since > 0)
        clock_text(timer, sizeof timer, (long)((double)time(NULL) - since / 1000.0));
    char live[16] = "";
    if (strcmp(stream_state(), "live") == 0) {
        const time_t now = time(NULL);
        if (!*live_since)
            *live_since = now;
        clock_text(live, sizeof live, (long)(now - *live_since));
    } else
        *live_since = 0;
    // Settings: 0 off, 1 while someone talks, 2 always (the UI still needs a talker).
    const int pref = prefs_get("overlay_glance");
    const int glance = overlay_glance_enabled(pref, talking);
    int w = 0, h = 0, fps = 0;
    bc_profile(&w, &h, &fps);
    char quality[24];
    snprintf(quality, sizeof quality, "%dp \xc2\xb7 %d fps", h, fps);
    // The mini settings' values, in the order discord_app.inc reads them.
    // No golive_method slot: hardware encoder only; retain all existing slot indexes.
    static const char *const keys[] = {"golive_quality", "mic_gain",     "call_volume",   "overlay_glance",
                                       "overlay_pos",    "overlay_hold", "notify_dm",     "notify_server",
                                       "notify_system",  "quiet_hours",  "bt_handsfree",
                                       "overlay_pill_corner", "overlay_card_corner", "headset_volume", "overlay_open", "overlay_combo",
                                       "overlay_mute_chord", "discord_volume", // 17: Discord volume (0..100)
                                       "overlay_video", // 18: read by the panel; no such pref yet, so 0 as before
                                       "video_mode"};   // 19: Video feeds Off / Thumbnails only / Full
    char settings[160];
    int n = 0;
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++)
        n += snprintf(settings + n, sizeof settings - (size_t)n, "%s%d", i ? "." : "", prefs_get(keys[i]));
    overlay_headset bt = {0};
    cJSON *hs = hs_state_json();
    bt.on = cJSON_IsTrue(cJSON_GetObjectItem(hs, "on"));
    if (bt.on && cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(hs, "headset"), "airpods")))
        bt.on = 2; // AirPods connected: Call mode can offer High quality
    const char *addr = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(hs, "headset"), "addr"));
    snprintf(bt.connected, sizeof bt.connected, "%s", addr ? addr : "");
    cJSON *d;
    cJSON_ArrayForEach(d, cJSON_GetObjectItem(hs, "devices"))
        if (bt.count < 4 && cJSON_IsTrue(cJSON_GetObjectItem(d, "paired"))) {
            const char *a = cJSON_GetStringValue(cJSON_GetObjectItem(d, "addr")),
                       *nm = cJSON_GetStringValue(cJSON_GetObjectItem(d, "name"));
            snprintf(bt.addr[bt.count], sizeof bt.addr[0], "%s", a ? a : "");
            snprintf(bt.name[bt.count], sizeof bt.name[0], "%s", nm && nm[0] ? nm : "Headset");
            bt.count++;
        }
    char audio[1440];
    usb_headset_device usb[32];
    const size_t usb_total = usb_headset_devices(usb, 32);
    const int usb_count = usb_total < 32 ? (int)usb_total : 32;
    cJSON *headset = cJSON_GetObjectItem(hs, "headset");
    const char *bt_name = cJSON_GetStringValue(cJSON_GetObjectItem(headset, "name"));
    const char *mic = cJSON_GetStringValue(cJSON_GetObjectItem(headset, "mic"));
    vau_route_status speaker, microphone;
    vau_routes(&speaker, &microphone);
    // Read-only in the overlay's Audio list: which device the app/relay route is (Call output /
    // Call input in the app's Settings). Up to 28 bytes, as the overlay's name buffer.
    audio_route route;
    audio_route_decide(prefs_get("audio_out_device"), prefs_get("audio_in_device"), prefs_get("speaker"),
                       prefs_get("discord_audio_target"), prefs_get("microphone"), &route);
    overlay_audio_app_names(route.out_port == AUDIO_PORT_PADSPK     ? "Controller speaker only"
                            : route.out_port == AUDIO_PORT_PERSONAL ? "Controller (phones/speaker)"
                                                                    : "Console (PS5 Settings)",
                            "Console mic (PS5 Settings)");
    overlay_audio_usb_mode(prefs_get("usb_headset"), usb_headset_scanning());
    overlay_audio_field(audio, sizeof audio, cv_available(), bt_name,
        mic && strcmp(mic, "failed") && strcmp(mic, "console"), usb, usb_count,
        prefs_get("speaker"), prefs_get("microphone"), prefs_get("usb_out_vid"), prefs_get("usb_out_pid"),
        prefs_get("usb_in_vid"), prefs_get("usb_in_pid"), speaker.effective, microphone.effective);
    cJSON_Delete(hs);
    overlay_line(line, cap - 1, state, me, glance, live, live[0] ? stream_viewers() : 0, call, timer, quality, settings,
                 &bt, shown, count, outdated() ? "" : audio);
    { // ovl38: who is speaking among everyone in the call, with a level (the call page's rows)
        char ids[OVL_TALK_MAX][VAU_ID];
        int peaks[OVL_TALK_MAX];
        ovl_talker talk[OVL_TALK_MAX];
        const int nt = state == 'c' ? vau_speaking_levels(ids, peaks, OVL_TALK_MAX) : 0;
        for (int i = 0; i < nt; i++) {
            snprintf(talk[i].user, sizeof talk[i].user, "%.23s", ids[i]);
            talk[i].level = ovl_talk_level(peaks[i]);
        }
        char field[OVL_TALK_MAX * 26];
        ovl_talk_encode(field, sizeof field, talk, nt);
        const int len = (int)strlen(line);
        overlay_line_talk(line, cap - 1, len, len && !outdated() && audio[0], field);
    }
    // The beat: a digit after the state ("3|c7|...") that changes every second, so the line is
    // rewritten while the core lives; the overlay goes inert when it stops (crash, kill).
    const size_t len = strlen(line);
    if (len >= 3 && len + 2 <= (size_t)cap) {
        memmove(line + 4, line + 3, len - 2);
        line[3] = (char)('0' + (mono_ms() / 1000) % 10);
    }
}

static int write_line(const char *line)
{
    FILE *f = fopen(OVERLAY_DIR "/text.tmp", "wb");
    if (!f)
        return -1;
    const int ok = fputs(line, f) >= 0;
    return fclose(f) == 0 && ok && rename(OVERLAY_DIR "/text.tmp", OVERLAY_DIR "/text.bin") == 0 ? 0 : -1;
}

static volatile int quitting; // overlay_shutdown: the feed writes no more lines (the beat would undo IDLE_LINE)

// ---- the Chat and Mentions tabs ------------------------------------------------------------
// One chat is shown: an Open chat's (until the call changes), else the call's own, else the channel the
// app showed last. Its latest messages are fetched on a thread when it changes, live ones come from the
// gateway (on_message); the mentions come from Discord's inbox once, then live. chat.bin has both.
static pthread_mutex_t chat_mu = PTHREAD_MUTEX_INITIALIZER;
static overlay_chat chat_state;              // chat_mu: msgs of chat_chan, and the mentions
static char chat_chan[24], loaded_focus[24]; // the channel the messages are of, the message they were fetched around
static char app_chan[24];                    // the channel the app showed last
static char open_chan[24], open_focus[24];   // Open chat's channel and message
static char last_call[24];
static int open_rev; // Open chat commands so far (in the feed: a repeat of the same one still changes it)
static int fetch_busy;
static char fail_chan[24];
static time_t fail_at;

void overlay_note_channel(const char *channel_id)
{
    if (!channel_id || strlen(channel_id) >= sizeof app_chan)
        return;
    pthread_mutex_lock(&chat_mu);
    if (strcmp(app_chan, channel_id) != 0) {
        snprintf(app_chan, sizeof app_chan, "%s", channel_id);
        open_chan[0] = open_focus[0] = 0; // the user opened another: that one holds now
    }
    pthread_mutex_unlock(&chat_mu);
}

// A message as the feed lists it. Not under chat_mu: it takes the chat's own lock.
static void to_msg(const chat_msg *m, overlay_msg *out)
{
    memset(out, 0, sizeof *out);
    snprintf(out->id, sizeof out->id, "%s", m->id);
    snprintf(out->author, sizeof out->author, "%s", m->author);
    snprintf(out->ahash, sizeof out->ahash, "%s", m->avatar);
    snprintf(out->name, sizeof out->name, "%s", m->name);
    snprintf(out->text, sizeof out->text, "%s", m->text);
    struct tm tm;
    time_t at = m->at;
    localtime_r(&at, &tm);
    overlay_clock(out->time, sizeof out->time, &tm);
    out->mine = m->mine;
}

static void to_mention(const chat_msg *m, overlay_mention *out)
{
    memset(out, 0, sizeof *out);
    chat_place p;
    snprintf(out->id, sizeof out->id, "%s", m->id);
    snprintf(out->chan, sizeof out->chan, "%s", m->channel);
    snprintf(out->author, sizeof out->author, "%s", m->author);
    snprintf(out->ahash, sizeof out->ahash, "%s", m->avatar);
    snprintf(out->name, sizeof out->name, "%s", m->name);
    snprintf(out->text, sizeof out->text, "%s", m->text);
    out->at = m->at ? m->at : time(NULL);
    if (!chat_place_of(m->channel, &p))
        snprintf(out->place, sizeof out->place, "Mention");
    else if (p.dm) {
        snprintf(out->place, sizeof out->place, "Direct message");
        out->dm = 1;
    } else
        snprintf(out->place, sizeof out->place, "%s \xc2\xb7 %s%s", p.server, p.voice ? "" : "#", p.name);
}

// A message event from the gateway (gateway thread).
static void on_message(const char *type, cJSON *d, int mention)
{
    const char *chan = cJSON_GetStringValue(cJSON_GetObjectItem(d, "channel_id")),
               *id = cJSON_GetStringValue(cJSON_GetObjectItem(d, "id"));
    if (!chan || !id || strlen(id) >= sizeof(((overlay_msg *)0)->id))
        return;
    if (strcmp(type, "MESSAGE_DELETE") == 0) {
        pthread_mutex_lock(&chat_mu);
        if (strcmp(chan, chat_chan) == 0)
            overlay_msg_remove(&chat_state, id);
        pthread_mutex_unlock(&chat_mu);
        return;
    }
    chat_msg m;
    if (!cJSON_GetObjectItem(d, "content") || !chat_msg_read(d, &m))
        return; // an update without text (an embed arriving) changes nothing here
    overlay_msg om;
    overlay_mention men;
    to_msg(&m, &om);
    const int edit = strcmp(type, "MESSAGE_UPDATE") == 0;
    if (!edit && mention)
        to_mention(&m, &men);
    pthread_mutex_lock(&chat_mu);
    if (strcmp(m.channel, chat_chan) == 0) {
        if (edit)
            overlay_msg_edit(&chat_state, om.id, om.text);
        else
            overlay_msg_add(&chat_state, &om);
    }
    if (!edit && mention && overlay_mention_add(&chat_state, &men))
        chat_state.unseen++;
    pthread_mutex_unlock(&chat_mu);
}

typedef struct {
    char chan[24], around[24];
} fetch_job;

// The latest messages of a channel (around a message, for Open chat), off the feed loop.
static void *fetch_thread(void *arg)
{
    fetch_job job = *(fetch_job *)arg;
    free(arg);
    char token[256], path[160];
    chat_token(token, sizeof token);
    if (job.around[0])
        snprintf(path, sizeof path, "/channels/%s/messages?limit=%d&around=%s", job.chan, OVERLAY_MSGS, job.around);
    else
        snprintf(path, sizeof path, "/channels/%s/messages?limit=%d", job.chan, OVERLAY_MSGS);
    http_response r = http_request("GET", path, NULL, token);
    cJSON *list = r.status == 200 && r.body ? cJSON_Parse(r.body) : NULL;
    free(r.body);
    static overlay_msg got[OVERLAY_MSGS]; // one fetch at a time (fetch_busy)
    int n = 0;
    cJSON *one;
    cJSON_ArrayForEach(one, list) // newest first
    {
        chat_msg m;
        if (n < OVERLAY_MSGS && chat_msg_read(one, &m))
            to_msg(&m, &got[n++]);
    }
    const int ok = cJSON_IsArray(list);
    cJSON_Delete(list);
    pthread_mutex_lock(&chat_mu);
    if (ok) {
        chat_state.nmsg = 0;
        for (int i = n - 1; i >= 0; i--) // oldest first, the ids that came live meanwhile kept once
            overlay_msg_add(&chat_state, &got[i]);
        snprintf(chat_chan, sizeof chat_chan, "%s", job.chan);
        snprintf(loaded_focus, sizeof loaded_focus, "%s", job.around);
    } else {
        snprintf(fail_chan, sizeof fail_chan, "%s", job.chan);
        fail_at = time(NULL);
        LOG("overlay: chat %s not fetched (%d)", job.chan, r.status);
    }
    fetch_busy = 0;
    pthread_mutex_unlock(&chat_mu);
    return NULL;
}

// The inbox, once (retried every 30 s until it comes): the mentions from before the core ran.
static void *mentions_thread(void *arg)
{
    (void)arg;
    char token[256], me[24];
    for (;;) {
        sleep(5);
        if (!chat_me_id(me, sizeof me))
            continue;
        chat_token(token, sizeof token);
        http_response r = http_request("GET", "/users/@me/mentions?limit=25&roles=true&everyone=true", NULL, token);
        cJSON *list = r.status == 200 && r.body ? cJSON_Parse(r.body) : NULL;
        free(r.body);
        if (cJSON_IsArray(list)) {
            cJSON *one;
            cJSON_ArrayForEach(one, list)
            {
                chat_msg m;
                overlay_mention men;
                if (!chat_msg_read(one, &m))
                    continue;
                to_mention(&m, &men);
                pthread_mutex_lock(&chat_mu);
                overlay_mention_add(&chat_state, &men); // not unseen: they were there before
                pthread_mutex_unlock(&chat_mu);
            }
            cJSON_Delete(list);
            return NULL;
        }
        cJSON_Delete(list);
        LOG("overlay: mentions not fetched (%d)", r.status);
        sleep(25);
    }
}

// Open chat (cmd.bin "chat <channel> <message>"): digits only, both.
static void open_chat(const char *what)
{
    char chan[32], msg[32];
    if (sscanf(what, "%31s %31s", chan, msg) != 2 || strspn(chan, "0123456789") != strlen(chan) ||
        strspn(msg, "0123456789") != strlen(msg) || strlen(chan) >= sizeof open_chan || strlen(msg) >= sizeof open_focus) {
        LOG("overlay: chat command not valid");
        return;
    }
    pthread_mutex_lock(&chat_mu);
    snprintf(open_chan, sizeof open_chan, "%s", chan);
    snprintf(open_focus, sizeof open_focus, "%s", msg);
    open_rev++;
    chat_state.unseen = 0; // Open chat is pressed on the Mentions tab: they were seen (a "seen" sent just before is overwritten in cmd.bin)
    fail_chan[0] = 0;
    pthread_mutex_unlock(&chat_mu);
}

// Square on the Chat tab: Open chat's choice ends; the call's chat, or the app's, shows again.
static void chat_back(void)
{
    pthread_mutex_lock(&chat_mu);
    open_chan[0] = open_focus[0] = 0;
    open_rev++;
    fail_chan[0] = 0;
    pthread_mutex_unlock(&chat_mu);
}

static void mentions_seen(void)
{
    pthread_mutex_lock(&chat_mu);
    chat_state.unseen = 0;
    pthread_mutex_unlock(&chat_mu);
}

// One pass of the Chat and Mentions feed (the feed thread): picks the chat, starts a fetch when it changed,
// and writes chat.bin when it did.
static void chat_tick(void)
{
    static overlay_chat snap; // 11 KB: off the stack
    static char feed[OVERLAY_FEED_MAX], last[OVERLAY_FEED_MAX];
    static chat_person extra[EXTRA_PEOPLE];
    const time_t now = time(NULL);
    fetch_job *job = NULL;
    pthread_mutex_lock(&chat_mu);
    if (strcmp(cur_call, last_call) != 0) { // the call changed: Open chat's choice is over
        snprintf(last_call, sizeof last_call, "%s", cur_call);
        open_chan[0] = open_focus[0] = 0;
    }
    const char *target = open_chan[0] ? open_chan : cur_call[0] ? cur_call : app_chan;
    const char *around = open_chan[0] ? open_focus : "";
    if (!target[0]) {
        chat_chan[0] = loaded_focus[0] = 0;
        chat_state.nmsg = 0;
    } else if (!fetch_busy && (strcmp(target, chat_chan) != 0 || strcmp(around, loaded_focus) != 0) &&
               !(strcmp(target, fail_chan) == 0 && now - fail_at < 10) && (job = malloc(sizeof *job))) {
        snprintf(job->chan, sizeof job->chan, "%s", target);
        snprintf(job->around, sizeof job->around, "%s", around);
        fetch_busy = 1;
    }
    memcpy(&snap, &chat_state, sizeof snap);
    const int focused = open_chan[0] && strcmp(open_chan, chat_chan) == 0;
    snprintf(snap.chan, sizeof snap.chan, "%s", chat_chan);
    // A chat opened without a message (ovl35: the Friends tab's DMs) still says it is not the default
    // one, so Square on the Chat tab goes back: its channel id stands in (it matches no message).
    snprintf(snap.focus, sizeof snap.focus, "%s", !focused ? "" : loaded_focus[0] ? loaded_focus : chat_chan);
    snap.rev = open_rev;
    pthread_mutex_unlock(&chat_mu);
    if (job) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t t;
        if (pthread_create(&t, &attr, fetch_thread, job) != 0) {
            free(job);
            pthread_mutex_lock(&chat_mu);
            fetch_busy = 0;
            pthread_mutex_unlock(&chat_mu);
        }
        pthread_attr_destroy(&attr);
    }
    // The header: where this chat is. Avatars as far as the core has fetched them; the rest are wanted.
    chat_place p;
    int more = 0;
    snap.kind = '-';
    if (snap.chan[0]) {
        const int known = chat_place_of(snap.chan, &p);
        snap.kind = known && p.dm ? 'd' : 'c';
        if (!known)
            snprintf(snap.title, sizeof snap.title, "Chat");
        else if (p.dm) {
            snprintf(snap.title, sizeof snap.title, "%s", p.name);
            snprintf(snap.sub, sizeof snap.sub, "Direct message");
        } else {
            snprintf(snap.title, sizeof snap.title, "%s%s", p.voice ? "" : "#", p.name);
            snprintf(snap.sub, sizeof snap.sub, "%s", p.server);
        }
        if (known && p.dm && p.user[0]) {
            chat_person who = {0};
            snprintf(who.id, sizeof who.id, "%s", p.user);
            snprintf(who.avatar, sizeof who.avatar, "%s", p.avatar);
            extra[more++] = who;
            char key[64], path[160];
            struct stat sb;
            avatar_key(&who, key, sizeof key);
            snprintf(path, sizeof path, OVERLAY_DIR "/av/%s.png", key);
            snprintf(snap.icon, sizeof snap.icon, "%s", stat(path, &sb) == 0 ? key : "");
        }
    }
    for (int i = 0; i < snap.nmsg + snap.nmen; i++) {
        const int msg = i < snap.nmsg;
        const char *author = msg ? snap.msgs[i].author : snap.men[i - snap.nmsg].author,
                   *hash = msg ? snap.msgs[i].ahash : snap.men[i - snap.nmsg].ahash;
        char *shown = msg ? snap.msgs[i].avatar : snap.men[i - snap.nmsg].avatar;
        chat_person who = {0};
        snprintf(who.id, sizeof who.id, "%s", author);
        snprintf(who.avatar, sizeof who.avatar, "%s", hash);
        char key[64], path[160];
        struct stat sb;
        avatar_key(&who, key, sizeof key);
        snprintf(path, sizeof path, OVERLAY_DIR "/av/%s.png", key);
        snprintf(shown, 64, "%s", stat(path, &sb) == 0 ? key : "");
        if (!shown[0] && more < EXTRA_PEOPLE)
            extra[more++] = who;
    }
    pthread_mutex_lock(&avatar_mu);
    memcpy(extra_want, extra, sizeof(chat_person) * (size_t)more);
    extra_count = more;
    pthread_mutex_unlock(&avatar_mu);
    overlay_chat_feed(feed, sizeof feed, &snap, now);
    if (!quitting && strcmp(feed, last) != 0 && overlay_write_file(OVERLAY_DIR "/chat.bin", feed) == 0)
        memcpy(last, feed, strlen(feed) + 1);
}

// ---- the Voice tab (lists.bin, overlay_lists.h; docs/OVERLAY-CHANNELS.md) ------------------------
// The feed thread only (run_command runs there too): no lock. lists.bin is rebuilt when the account
// tree changed (chat_tree_version), the panel asked for something, a join moved on, or every 5 s (an
// avatar arrived); and written only when its bytes changed.
static char lists_guild[24]; // the server the panel picked ("": the call's, else the first)
static int lists_force = 1;  // build it on the next pass
static int lists_rev;        // the panel's server picks so far: the feed changes with each
static ovl_join join_job;    // a switch of call asked by the panel
static char lists_error[64]; // the last failure, shown for a few seconds
// ovl37: the server of the last call we were in, so after leaving it the Voice tab still lists that
// server's channels (rejoin in two presses). Kept in a file so a restarted core remembers it too.
#define LAST_CALL_FILE OVERLAY_DIR "/last_call_guild"
static char last_call_guild[24];
static uint64_t lists_error_until;

static uint64_t mono_ms(void);

static void lists_failed(const char *why)
{
    snprintf(lists_error, sizeof lists_error, "%s", why);
    lists_error_until = mono_ms() + 8000;
    lists_force = 1;
}

// The call as voice_state_json describes it.
typedef struct {
    char state[16], channel[24], guild[24], error[96];
} call_now;

static void read_call(call_now *c)
{
    memset(c, 0, sizeof *c);
    char *text = voice_state_json();
    cJSON *v = text ? cJSON_Parse(text) : NULL;
    free(text);
    const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(v, "state")),
               *ch = cJSON_GetStringValue(cJSON_GetObjectItem(v, "channel")),
               *gd = cJSON_GetStringValue(cJSON_GetObjectItem(v, "guild")),
               *er = cJSON_GetStringValue(cJSON_GetObjectItem(v, "error"));
    snprintf(c->state, sizeof c->state, "%s", st ? st : "idle");
    snprintf(c->channel, sizeof c->channel, "%s", ch && strlen(ch) < sizeof c->channel ? ch : "");
    snprintf(c->guild, sizeof c->guild, "%s", gd && strlen(gd) < sizeof c->guild ? gd : "");
    snprintf(c->error, sizeof c->error, "%s", er ? er : "");
    cJSON_Delete(v);
}

static int in_call(const call_now *c)
{
    return c->channel[0] && strcmp(c->state, "idle") != 0 && strcmp(c->state, "error") != 0;
}

// "guild <id>": the Voice tab shows that server's channels (its live events asked for: op 37).
static int lists_pick_guild(const char *args, const char **why)
{
    char guild[24];
    if (!ovl_parse_guild(args, guild, sizeof guild)) {
        *why = "not valid";
        return -1;
    }
    snprintf(lists_guild, sizeof lists_guild, "%s", guild);
    gateway_subscribe(guild);
    lists_rev++;
    lists_force = 1;
    return 0;
}

// "join <guild|0> <channel>": leave the call we are in, join that one; lists_tick watches the outcome
// and goes back to the call we left when it fails.
static int lists_join(const char *args, const char **why)
{
    char guild[24], channel[24];
    if (!ovl_parse_join(args, guild, sizeof guild, channel, sizeof channel)) {
        *why = "not valid";
        return -1;
    }
    call_now c;
    read_call(&c);
    // A switch already under way keeps the call it started from: that is the one to go back to.
    char prev_guild[24], prev_channel[24];
    const int busy = join_job.phase != OVL_JOIN_IDLE;
    snprintf(prev_guild, sizeof prev_guild, "%s", busy ? join_job.prev_guild : in_call(&c) ? c.guild : "");
    snprintf(prev_channel, sizeof prev_channel, "%s", busy ? join_job.prev_channel : in_call(&c) ? c.channel : "");
    int r = ovl_join_begin(&join_job, prev_guild, prev_channel, guild, channel, mono_ms());
    if (r == 1 && !busy) {
        *why = "already in it";
        return 0;
    }
    if (r == 1) // back to where the switch started, while it is under way: a plain join, nothing to undo
        r = ovl_join_begin(&join_job, "", "", guild, channel, mono_ms());
    if (r != 0) {
        *why = "not valid";
        return -1;
    }
    if (in_call(&c))
        voice_leave();
    voice_join(guild[0] ? guild : NULL, channel);
    overlay_log("join %s %s: left %s, joining", guild[0] ? guild : "dm", channel,
                in_call(&c) ? c.channel : "no call");
    lists_error_until = 0;
    lists_force = 1;
    return 0;
}

// ---- the Friends tab's actions (ovl35) ------------------------------------------------------------
// "dm <user>": the chat with that friend in the Chat tab. "call <user>": a DM call with them (joins the
// one going on, else starts one and rings them once we are in it, as the official client does). A
// friend without a DM yet gets one first (POST /users/@me/channels) on a thread of its own; the call
// itself is always started from the feed thread (lists_join and its rollback live there).
static pthread_mutex_t dm_mu = PTHREAD_MUTEX_INITIALIZER;
static char dm_call_wanted[24]; // dm_mu: a DM channel whose call the feed thread starts next

static void open_dm_chat(const char *channel)
{
    pthread_mutex_lock(&chat_mu);
    snprintf(open_chan, sizeof open_chan, "%s", channel);
    open_focus[0] = 0; // the latest messages
    open_rev++;
    fail_chan[0] = 0;
    pthread_mutex_unlock(&chat_mu);
}

// Rings the others once we are in the call (as web.c's ring_when_joined): Discord rings only for a
// call its caller is in. arg: the channel, freed here.
static void *ring_thread(void *arg)
{
    char *channel = arg, g[32], ch[32], me[32], sess[64], token[256], path[96];
    for (int i = 0; i < 150 && voice_wanted(); i++) { // 15 s, while the call is still wanted
        if (voice_current(g, ch, me, sess) && strcmp(ch, channel) == 0) {
            chat_token(token, sizeof token);
            snprintf(path, sizeof path, "/channels/%s/call/ring", channel);
            http_response r = http_request("POST", path, "{\"recipients\":null}", token);
            overlay_log("call %s: ringing, Discord answered %d", channel, r.status);
            free(r.body);
            break;
        }
        usleep(100000);
    }
    free(channel);
    return NULL;
}

static void detached(void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    if (pthread_create(&t, &attr, fn, arg) != 0)
        free(arg);
    pthread_attr_destroy(&attr);
}

// The feed thread: a DM call in channel (join the one going on, else start it and ring).
static int start_dm_call(const char *channel, const char **why)
{
    const int ring = !chat_call_active(channel);
    char args[48];
    snprintf(args, sizeof args, "0 %s", channel);
    const int r = lists_join(args, why);
    overlay_log("call %s: %s%s", channel, ring ? "starting a call" : "joining the call going on", r ? " (refused)" : "");
    if (r == 0 && ring && strcmp(*why, "already in it") != 0) {
        char *arg = strdup(channel);
        if (arg)
            detached(ring_thread, arg);
    }
    return r;
}

typedef struct {
    char user[24];
    int call;
} dm_job;

// Opens the DM with a friend who has none yet, then the chat or the call.
static void *dm_thread(void *arg)
{
    dm_job job = *(dm_job *)arg;
    free(arg);
    char token[256], json[96];
    chat_token(token, sizeof token);
    snprintf(json, sizeof json, "{\"recipients\":[\"%s\"]}", job.user);
    http_response r = http_request("POST", "/users/@me/channels", json, token);
    cJSON *c = r.status == 200 && r.body ? cJSON_Parse(r.body) : NULL;
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(c, "id"));
    char channel[24] = "";
    if (id && strlen(id) < sizeof channel && strspn(id, "0123456789") == strlen(id))
        snprintf(channel, sizeof channel, "%s", id);
    overlay_log("dm %s: opened %s (%d)", job.user, channel[0] ? channel : "nothing", r.status);
    cJSON_Delete(c);
    free(r.body);
    if (channel[0] && job.call) {
        pthread_mutex_lock(&dm_mu);
        snprintf(dm_call_wanted, sizeof dm_call_wanted, "%s", channel);
        pthread_mutex_unlock(&dm_mu);
    } else if (channel[0])
        open_dm_chat(channel);
    return NULL;
}

// "dm <user>" (call 0) and "call <user>" (call 1), on the feed thread.
static int friend_action(const char *args, int call, const char **why)
{
    char user[24], channel[24];
    if (!ovl_parse_guild(args, user, sizeof user)) { // one id, digits only: the same rule as a server's
        *why = "not valid";
        return -1;
    }
    if (chat_dm_channel(user, channel, sizeof channel)) {
        if (call)
            return start_dm_call(channel, why);
        open_dm_chat(channel);
        return 0;
    }
    dm_job *job = malloc(sizeof *job);
    if (!job) {
        *why = "no memory";
        return -1;
    }
    snprintf(job->user, sizeof job->user, "%s", user);
    job->call = call;
    detached(dm_thread, job);
    *why = "opening the DM first";
    return 0;
}

// ovl37, the call page's per-person actions: "umute <user> <0|1>", "uvol <user> <0..200>". This
// console only (user_audio.h, as the app's call view and /api/voice/user): Discord is not told. lists.bin
// is rebuilt at once so the panel sees the value it set.
static int user_audio_command(const char *args, int mute, const char **why)
{
    char user[24];
    int value = 0;
    if (!ovl_parse_user_value(args, user, sizeof user, &value, mute ? 1 : UA_VOLUME_MAX)) {
        *why = "not valid";
        return -1;
    }
    if (ua_set(user, mute ? -1 : value, mute ? value : -1) != 0) {
        *why = "too many people with their own volume";
        return -1;
    }
    lists_force = 1;
    return 0;
}

// One pass (the feed thread): the join's outcome, then lists.bin when something changed.
static void lists_tick(void)
{
    static ovl_lists snap; // ~19 KB: off the stack
    static char feed[OVL_LISTS_MAX], last[OVL_LISTS_MAX];
    static long seen_version = -2;
    static uint64_t built_at;
    static char seen_head[200];
    const uint64_t now = mono_ms();
    { // a "call <user>" whose DM had to be opened first (dm_thread)
        char wanted[24];
        pthread_mutex_lock(&dm_mu);
        snprintf(wanted, sizeof wanted, "%s", dm_call_wanted);
        dm_call_wanted[0] = 0;
        pthread_mutex_unlock(&dm_mu);
        const char *why = "";
        if (wanted[0])
            start_dm_call(wanted, &why);
    }
    call_now c;
    read_call(&c);
    switch (ovl_join_step(&join_job, c.state, c.channel, c.error, now)) {
    case OVL_ACT_DONE:
        overlay_log("join %s ok", join_job.channel);
        break;
    case OVL_ACT_ROLLBACK:
        LOG("overlay: join %s failed (%s), back to %s", join_job.channel, join_job.why, join_job.prev_channel);
        overlay_log("join %s failed: %s; back to %s", join_job.channel, join_job.why, join_job.prev_channel);
        voice_join(join_job.prev_guild[0] ? join_job.prev_guild : NULL, join_job.prev_channel);
        lists_failed(join_job.why);
        break;
    case OVL_ACT_FAILED:
        LOG("overlay: join %s failed (%s)", join_job.channel, join_job.why);
        overlay_log("join %s failed: %s%s%s", join_job.channel, join_job.why,
                    join_job.prev_channel[0] ? "; could not get back to " : "", join_job.prev_channel);
        lists_failed(join_job.why);
        break;
    case OVL_ACT_RESTORED:
        overlay_log("join %s failed: %s; back in %s", join_job.channel, join_job.why, join_job.prev_channel);
        lists_failed(join_job.why);
        break;
    case OVL_ACT_CANCELLED:
        overlay_log("join %s: the call changed elsewhere (%s %s), not watched", join_job.channel, c.state, c.channel);
        break;
    case OVL_ACT_NONE:
        break;
    }
    // The header: what the panel marks and says.
    char status[72], current[24];
    if (lists_error_until && now < lists_error_until)
        snprintf(status, sizeof status, "error:%s", lists_error);
    else
        snprintf(status, sizeof status, "%s", join_job.phase != OVL_JOIN_IDLE ? "joining" : "ok");
    snprintf(current, sizeof current, "%s", strcmp(c.state, "connected") == 0 ? c.channel : "");
    char head[200];
    snprintf(head, sizeof head, "%d %s %s %s %s", lists_rev, lists_guild, current, status, c.guild);
    const long version = chat_tree_version();
    if (!lists_force && version == seen_version && !strcmp(head, seen_head) && now - built_at < 5000)
        return;
    lists_force = 0;
    seen_version = version;
    built_at = now;
    snprintf(seen_head, sizeof seen_head, "%s", head);
    { // ovl37: remember the call's server; a new call's server takes over from the panel's own pick
        static int loaded;
        if (!loaded) {
            loaded = 1;
            char saved[32] = "";
            FILE *f = fopen(LAST_CALL_FILE, "r");
            if (f) {
                if (!fgets(saved, sizeof saved, f))
                    saved[0] = 0;
                fclose(f);
            }
            saved[strcspn(saved, "\r\n")] = 0;
            if (ovl_last_call_update(last_call_guild, sizeof last_call_guild, saved) && !in_call(&c))
                gateway_subscribe(last_call_guild); // its voice states, as a pick of it would ask
        }
        if (in_call(&c) && ovl_last_call_update(last_call_guild, sizeof last_call_guild, c.guild)) {
            overlay_write_file(LAST_CALL_FILE, last_call_guild);
            lists_guild[0] = 0;
        }
    }
    const char *guild = ovl_shown_guild(lists_guild, c.guild, last_call_guild);
    if (!chat_lists_snapshot(guild, &snap))
        memset(&snap, 0, sizeof snap); // not signed in yet: an empty feed (the panel says so)
    snap.rev = lists_rev;
    snprintf(snap.current, sizeof snap.current, "%s", current);
    snprintf(snap.status, sizeof snap.status, "%s", status);
    // ovl37: everyone in our call (K records; the text line carries eight at most), with this console's
    // volume and "muted for me" for each (user_audio.h, read by chat_call_people).
    static chat_person callers[OVL_MAX_CALL]; // ~17 KB: off the stack
    static chat_person want[LISTS_AVATARS];
    int nwant = 0;
    snap.nk = 0;
    if (in_call(&c)) {
        char room[64];
        const int n = chat_call_people(c.channel, room, sizeof room, callers, OVL_MAX_CALL);
        for (int i = 0; i < n; i++) {
            ovl_caller *k = &snap.k[snap.nk++];
            memset(k, 0, sizeof *k);
            snprintf(k->user, sizeof k->user, "%s", callers[i].id);
            snprintf(k->name, sizeof k->name, "%s", callers[i].name);
            snprintf(k->flags, sizeof k->flags, "%c%s%s", callers[i].deaf ? 'd' : callers[i].muted ? 'm' : '-',
                     callers[i].live ? "L" : "", callers[i].cam ? "C" : "");
            k->volume = callers[i].volume;
            k->muted = callers[i].local_mute;
            char key[64], path[160];
            struct stat sb;
            avatar_key(&callers[i], key, sizeof key);
            snprintf(path, sizeof path, OVERLAY_DIR "/av/%s.png", key);
            const int have = stat(path, &sb) == 0;
            snprintf(k->avatar, sizeof k->avatar, "%s", have ? key : "");
            if (!have && nwant < LISTS_AVATARS)
                want[nwant++] = callers[i];
        }
    }
    // The friends' avatars: shown once fetched, wanted until then (the friends in voice, then the
    // first ROSTER_AVATARS of the friends list; further down, whatever is already on disk).
    for (int i = 0; i < snap.nf + snap.np; i++) {
        const int voice = i < snap.nf;
        chat_person who = {0};
        snprintf(who.id, sizeof who.id, "%s", voice ? snap.f[i].user : snap.p[i - snap.nf].user);
        snprintf(who.avatar, sizeof who.avatar, "%s", voice ? snap.f[i].ahash : snap.p[i - snap.nf].ahash);
        char key[64], path[160];
        struct stat sb;
        avatar_key(&who, key, sizeof key);
        snprintf(path, sizeof path, OVERLAY_DIR "/av/%s.png", key);
        const int have = stat(path, &sb) == 0;
        char *shown = voice ? snap.f[i].avatar : snap.p[i - snap.nf].avatar;
        snprintf(shown, 64, "%s", have ? key : "");
        if (!have && nwant < LISTS_AVATARS && (voice || i - snap.nf < ROSTER_AVATARS))
            want[nwant++] = who;
    }
    pthread_mutex_lock(&avatar_mu);
    memcpy(lists_want, want, sizeof(chat_person) * (size_t)nwant);
    lists_count = nwant;
    pthread_mutex_unlock(&avatar_mu);
    ovl_lists_encode(feed, sizeof feed, &snap);
    if (!quitting && strcmp(feed, last) != 0 && overlay_write_file(OVERLAY_DIR "/lists.bin", feed) == 0)
        memcpy(last, feed, strlen(feed) + 1);
}

// The newest command from the overlay; 0 when there is none.
static uint64_t read_command(overlay_command *c)
{
    FILE *f = fopen(OVERLAY_DIR "/cmd.bin", "rb");
    if (!f)
        return 0;
    const int ok = fread(c, 1, sizeof *c, f) == sizeof *c;
    fclose(f);
    if (!ok || c->signature != OVERLAY_MAGIC)
        return 0;
    c->text[sizeof c->text - 1] = 0;
    return c->seq;
}

// A press in the overlay's call panel.
static void run_command(const char *what)
{
    char *text = voice_state_json();
    cJSON *v = text ? cJSON_Parse(text) : NULL;
    free(text);
    const int mute = cJSON_IsTrue(cJSON_GetObjectItem(v, "mute")), deaf = cJSON_IsTrue(cJSON_GetObjectItem(v, "deaf"));
    const int system_mute = cJSON_IsTrue(cJSON_GetObjectItem(v, "system_mute"));
    cJSON_Delete(v);
    const char *why = "";
    int r = 0;
    if (strcmp(what, "mute") == 0)
        r = deaf ? voice_set_flags(0, 0) : voice_set_flags(!(mute || system_mute), -1); // unmuting also undeafens
    else if (strcmp(what, "deafen") == 0)
        r = voice_set_flags(-1, !deaf);
    else if (strcmp(what, "golive") == 0)
        r = stream_golive(strcmp(stream_state(), "off") == 0 || strcmp(stream_state(), "error") == 0, &why);
    else if (strcmp(what, "leave") == 0)
        voice_leave();
    else if (strcmp(what, "seen") == 0)
        mentions_seen(); // the Mentions tab was opened
    else if (strcmp(what, "chat back") == 0)
        chat_back(); // Square on the Chat tab: the call's chat (or the app's) again
    else if (strncmp(what, "chat ", 5) == 0)
        open_chat(what + 5); // a mention's Open chat
    else if (strncmp(what, "guild ", 6) == 0)
        r = lists_pick_guild(what + 6, &why); // the Voice tab's server switcher
    else if (strncmp(what, "join ", 5) == 0)
        r = lists_join(what + 5, &why); // the Voice tab: a channel, or a friend's call
    else if (strncmp(what, "dm ", 3) == 0)
        r = friend_action(what + 3, 0, &why); // the Friends tab: chat with a friend
    else if (strncmp(what, "call ", 5) == 0)
        r = friend_action(what + 5, 1, &why); // the Friends tab: call a friend (or join their DM call)
    else if (strncmp(what, "umute ", 6) == 0)
        r = user_audio_command(what + 6, 1, &why); // the call page: mute this person for me (or not)
    else if (strncmp(what, "uvol ", 5) == 0)
        r = user_audio_command(what + 5, 0, &why); // the call page: this person's volume for me
    else if (strcmp(what, "lists") == 0)
        lists_force = 1; // the Voice tab opened with no list yet
    else if (strcmp(what, "usb scan") == 0)
        usb_headset_rescan(); // the Input or Output list opened
    else if (strncmp(what, "set ", 4) == 0) {
        // The mini settings: only these keys (cmd.bin is written by the overlay).
        static const char *const allowed[] = {"golive_quality", "mic_gain",     "call_volume",   "overlay_glance",
                                              "overlay_pos",    "overlay_hold", "notify_dm",     "notify_server",
                                              "notify_system",  "quiet_hours",  "bt_handsfree",
                                              "overlay_pill_corner", "overlay_card_corner", "headset_volume",
                                              "speaker", "microphone", "usb_out_vid", "usb_out_pid", "usb_in_vid", "usb_in_pid", "overlay_open", "overlay_combo",
                                              "overlay_mute_chord", "discord_volume", "video_mode"};
        char key[32];
        int value = 0, known = 0;
        if (sscanf(what + 4, "%31s %d", key, &value) == 2)
            for (size_t i = 0; i < sizeof allowed / sizeof *allowed; i++)
                known |= strcmp(key, allowed[i]) == 0;
        r = known ? prefs_set(key, value) : -1;
        if (known && r == 0 && strcmp(key, "golive_quality") == 0)
            why = "from the next Go Live";
    } else if (strncmp(what, "bt connect ", 11) == 0)
        r = hs_connect(what + 11);
    else if (strcmp(what, "bt disconnect") == 0)
        r = hs_disconnect();
    else if (strcmp(what, "bt on") == 0 || strcmp(what, "bt off") == 0)
        r = hs_power(what[4] == 'n'); // Settings' switch, kept for the next start too
    else
        why = "unknown";
    LOG("overlay: %s -> %d %s", what, r, why);
    overlay_log("cmd %s -> %d%s%s", what, r, why[0] ? " " : "", why);
}

static uint64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

// The service reports in status.bin (overlay/src/core/protocol.hpp Status: signature,
// token, at_ms on the shared monotonic clock, updates, state; 2 = running).
static int running(void)
{
    struct {
        uint64_t signature, token, at_ms, updates;
        int32_t state;
    } st;
    static uint64_t last_ok; // ponytail: racy across threads, a stale value only delays 3 s
    FILE *f = fopen(OVERLAY_DIR "/status.bin", "rb");
    const int ok = f && fread(&st, 1, sizeof st, f) == sizeof st;
    if (f)
        fclose(f);
    const uint64_t now = mono_ms();
    if (!ok || st.signature != OVERLAY_MAGIC) // caught mid-write (5 a second): the last good read stands
        return last_ok && now - last_ok < 3000;
    if (st.state == 2 && st.at_ms <= now + 1000 && now - st.at_ms < 3000) {
        last_ok = now;
        return 1;
    }
    last_ok = 0;
    return 0;
}

// A typed message, posted from its own thread: the feed writes the overlay's beat every second
// and a slow request must not stall it.
typedef struct {
    char channel[32];
    char text[];
} outgoing;

static void *post_thread(void *arg)
{
    outgoing *m = arg;
    char token[256], path[64];
    chat_token(token, sizeof token);
    char *json = chat_message_json(m->channel, m->text, NULL, NULL, NULL);
    snprintf(path, sizeof path, "/channels/%s/messages", m->channel);
    http_response r = http_request("POST", path, json, token);
    LOG("overlay: message of %zu bytes to %s -> %d", strlen(m->text), m->channel, r.status);
    free(r.body);
    free(json);
    free(m);
    return NULL;
}

// The overlay's keyboard sent text: to the text chat channel it names (digits, checked when the outbox is
// read), or, with none, to the call's own chat (dropped outside a call).
static void send_text(const char *text, const char *target)
{
    char *state = voice_state_json();
    cJSON *v = state ? cJSON_Parse(state) : NULL;
    free(state);
    const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(v, "state"));
    const char *channel = target[0] ? target : cJSON_GetStringValue(cJSON_GetObjectItem(v, "channel"));
    outgoing *m = NULL;
    if (!channel || !channel[0] || strlen(channel) >= sizeof m->channel ||
        (!target[0] && (!st || !strcmp(st, "idle") || !strcmp(st, "error"))))
        LOG("overlay: message dropped, no chat to send it to");
    else if ((m = malloc(sizeof *m + strlen(text) + 1))) {
        snprintf(m->channel, sizeof m->channel, "%s", channel);
        strcpy(m->text, text);
    }
    cJSON_Delete(v);
    if (!m)
        return;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    if (pthread_create(&t, &attr, post_thread, m) != 0) {
        LOG("overlay: message not sent, no thread");
        free(m);
    }
    pthread_attr_destroy(&attr);
}

static uint64_t launched_at;
static volatile int reloading;
// A payload from the app's assets to elfldr, streamed whatever its size (elf_send.h). Until ovl35
// this read the file into a 1 MiB buffer and sent nothing past it: the 1,065,744-byte ovl35
// overlay service never loaded ("(0 of 1048576 bytes)").
static void send_elf(const char *path)
{
    const size_t want = elf_send_size(path);
    if (!want) {
        LOG("overlay: %s is missing or empty, not sent", path);
        return;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    struct sockaddr_in to = {.sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(9021)}; // elfldr
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    size_t size = want, sent = 0;
    int rc = -1;
    if (connect(fd, (struct sockaddr *)&to, sizeof to) == 0)
        rc = elf_send_file(path, fd, &size, &sent);
    close(fd);
    LOG("overlay: sent %s to elfldr (%zu of %zu bytes)%s", path, sent, size, rc ? " FAILED" : "");
}

// The overlay service (overlay/, built into the app), when Settings have it on. A second
// launch exits by itself (its lock). The engine loads once per system UI instance: after
// a core restart it may need overlay_reload().
static void launch(void)
{
    send_elf(APP_ASSETS "/dcord-overlay.elf");
    launched_at = mono_ms();
}

// Stop the running service (its token from request.bin), restart the system UI (the
// engine's rollback payload; the system brings it back) and load the service again.
// Asks the running service to stop (stop.bin = its token, from request.bin); its widgets
// go and the game keeps its controller.
static void stop_service(void)
{
    unsigned char request[24];
    FILE *f = fopen(OVERLAY_DIR "/request.bin", "rb");
    const int ok = f && fread(request, 1, sizeof request, f) == sizeof request;
    if (f)
        fclose(f);
    FILE *o = ok ? fopen(OVERLAY_DIR "/stop.bin", "wb") : NULL;
    if (o) {
        fwrite(request + 16, 1, 8, o);
        fclose(o);
    }
}

static void *reload_thread(void *arg)
{
    (void)arg;
    if (running()) {
        stop_service();
        for (int i = 0; i < 60 && running(); i++)
            usleep(200000);
    }
    send_elf(APP_ASSETS "/dcord-overlay-restart.elf");
    sleep(30); // the home screen comes back
    launch();
    reloading = 0;
    return NULL;
}

int overlay_reload(void)
{
    if (reloading || prefs_get("overlay") != 1)
        return -1;
    reloading = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, reload_thread, NULL) != 0) {
        reloading = 0;
        return -1;
    }
    pthread_detach(t);
    return 0;
}

// The running overlay is from another build than the app's (an update came): its build id
// (request.bin, after the signature) against assets/dcord-overlay.build (the overlay Makefile's).
static int outdated(void)
{
    uint64_t running_build = 0;
    char want[24] = "";
    FILE *f = fopen(OVERLAY_DIR "/request.bin", "rb");
    if (f) {
        uint64_t head[2];
        if (fread(head, 1, sizeof head, f) == sizeof head && head[0] == OVERLAY_MAGIC)
            running_build = head[1];
        fclose(f);
    }
    f = fopen(APP_ASSETS "/dcord-overlay.build", "r");
    if (f) {
        if (!fgets(want, sizeof want, f))
            want[0] = 0;
        fclose(f);
    }
    const uint64_t bundled = strtoull(want, NULL, 16);
    return running_build && bundled && running_build != bundled;
}

const char *overlay_state(void)
{
    if (prefs_get("overlay") != 1)
        return "off";
    if (reloading)
        return "reloading";
    if (running())
        return outdated() ? "outdated" : "running";
    return launched_at && mono_ms() - launched_at < 20000 ? "starting" : "stopped";
}

static void *feed(void *arg)
{
    (void)arg;
    static char last[2048], line[2048];
    time_t live_since = 0;
    int launched = 0;
    overlay_command c;
    uint64_t seen = read_command(&c); // one left from before this core ran is not new
    static char typed[OVERLAY_TEXT_MAX + 1];
    char typed_channel[24];
    uint64_t seen_typed = overlay_read_outbox(OVERLAY_DIR "/send.bin", typed, sizeof typed, typed_channel, sizeof typed_channel);
    int auto_reloaded = 0;
    // Nothing is decided on the defaults: overlay reads 0 until the user's settings load, and a
    // running overlay (from the core before) was stopped as if switched off (2026-11-05).
    while (!prefs_loaded())
        usleep(200000);
    const uint64_t started = mono_ms();
    uint64_t off_since = 0;
    uint64_t down_since = 0, reload_at = 0;
    mkdir(OVERLAY_DIR, 0755);
    mkdir(OVERLAY_DIR "/av", 0755);
    for (;;) {
        const int on = prefs_get("overlay") == 1;
        const uint64_t now = mono_ms();
        off_since = on ? 0 : off_since ? off_since : now; // switched off for a second, not a reload's blip
        const int up = running();
        down_since = up || reloading ? 0 : down_since ? down_since : now; // a reload is not down
        if (on && !launched && down_since && now - down_since > 3000) {
            launch(); // one already running (a core before this one loaded it) is used as it is
            launched = 1;
        } else if (!on && off_since && now - off_since > 1000 && up && !reloading) {
            stop_service(); // switched off in Settings
            launched = 0;
        } else if (on && launched && !auto_reloaded && !reloading && prefs_get("overlay_autoload") == 1 &&
                   now - started < 60000 && down_since && now - down_since > 10000) {
            // Load at start: only while this core starts (it outlives the app), and only after the
            // overlay stayed down for 10 s (the launch was refused: this home screen had one).
            auto_reloaded = 1;
            reload_at = now + 5000;
            LOG("overlay: not loaded at start, reloading the home screen in 5 s");
            notify_system("Dcord", "Reloading the home screen in 5 seconds to load the overlay.", NULL);
        } else if (on && up && !auto_reloaded && !reloading && now - started < 60000 && outdated()) {
            // An update came: the home screen still runs the old overlay. Reload it once, with notice.
            auto_reloaded = 1;
            reload_at = now + 5000;
            LOG("overlay: an older build is running, reloading the home screen in 5 s");
            notify_system("Dcord", "Reloading the home screen in 5 seconds to update the overlay.", NULL);
        }
        if (reload_at && now >= reload_at) {
            reload_at = 0;
            if (!running() || outdated())
                overlay_reload();
        }
        compose(line, sizeof line, &live_since);
        {
            static char state_was;
            if (line[2] != state_was) { // where a join's seconds go: the app logs its request, this its arrival
                state_was = line[2];
                LOG("overlay: call state %c (line %.40s)", line[2], line);
            }
        }
        chat_tick();
        lists_tick();
        if (!quitting && strcmp(line, last) != 0 && write_line(line) == 0)
            snprintf(last, sizeof last, "%s", line);
        // Any other seq is a new command: the overlay's come from the console's uptime clock,
        // which starts over at a reboot (newer ones were smaller and were all ignored).
        const uint64_t seq = read_command(&c);
        if (seq && seq != seen) {
            seen = seq;
            run_command(c.text);
        }
        const uint64_t typed_seq =
            overlay_read_outbox(OVERLAY_DIR "/send.bin", typed, sizeof typed, typed_channel, sizeof typed_channel);
        if (typed_seq && typed_seq != seen_typed) {
            seen_typed = typed_seq;
            send_text(typed, typed_channel);
        }
        usleep(200000); // the overlay reads every 12 frames (200 ms)
    }
    return NULL;
}

void overlay_shutdown(void)
{
    quitting = 1;
    usleep(250000); // a feed pass already past the check finishes (it sleeps 200 ms between)
    write_line(IDLE_LINE); // the overlay stays loaded; it hides until the core is back
}

void overlay_init(void)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    pthread_create(&t, &attr, feed, NULL);
    pthread_create(&t, &attr, avatar_thread, NULL);
    chat_set_message_sink(on_message);
    pthread_create(&t, &attr, mentions_thread, NULL);
    pthread_attr_destroy(&attr);
}
#else
void overlay_init(void)
{
}

void overlay_shutdown(void)
{
}

int overlay_reload(void)
{
    return -1;
}

void overlay_note_channel(const char *channel_id)
{
    (void)channel_id;
}

const char *overlay_state(void)
{
    return "off";
}
#endif
