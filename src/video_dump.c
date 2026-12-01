// SPDX-License-Identifier: AGPL-3.0-or-later
// Debug dump of decrypted video units (video_dump.h).
#include "video_dump.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct vdump_job {
    struct vdump_job *next;
    char path[256];
    int append; // 0: create or truncate
    size_t len;
    uint8_t data[];
} vdump_job;

static pthread_mutex_t vdump_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vdump_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t vdump_once = PTHREAD_ONCE_INIT;
static vdump_job *vdump_head, *vdump_tail;
static size_t vdump_pending;   // bytes queued
static int vdump_busy;         // the writer holds a job
static int vdump_thread_ok;
static unsigned vdump_write_errors, vdump_queue_full;

static int vdump_write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void *vdump_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&vdump_mu);
        while (!vdump_head)
            pthread_cond_wait(&vdump_cv, &vdump_mu);
        vdump_job *j = vdump_head;
        vdump_head = j->next;
        if (!vdump_head)
            vdump_tail = NULL;
        vdump_busy = 1;
        pthread_mutex_unlock(&vdump_mu);

        int fd = open(j->path, O_WRONLY | O_CREAT | (j->append ? O_APPEND : O_TRUNC), 0644);
        int bad = fd < 0 || vdump_write_all(fd, j->data, j->len) != 0;
        if (fd >= 0 && close(fd) != 0)
            bad = 1;

        pthread_mutex_lock(&vdump_mu);
        vdump_pending -= j->len;
        vdump_write_errors += bad != 0;
        vdump_busy = 0;
        pthread_cond_broadcast(&vdump_cv); // vdump_wait_idle
        pthread_mutex_unlock(&vdump_mu);
        free(j);
    }
    return NULL;
}

static void vdump_start(void)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_t th;
    vdump_thread_ok = pthread_create(&th, &attr, vdump_main, NULL) == 0;
    pthread_attr_destroy(&attr);
}

// A job of len bytes for the caller to fill, then vdump_push. NULL: queue full or no writer.
static vdump_job *vdump_job_new(const char *path, int append, size_t len)
{
    pthread_once(&vdump_once, vdump_start);
    if (!vdump_thread_ok)
        return NULL;
    pthread_mutex_lock(&vdump_mu);
    const int full = vdump_pending + len > VDUMP_QUEUE_BYTES;
    if (full)
        vdump_queue_full++;
    pthread_mutex_unlock(&vdump_mu);
    if (full)
        return NULL;
    vdump_job *j = malloc(sizeof *j + len);
    if (!j)
        return NULL;
    j->next = NULL;
    snprintf(j->path, sizeof j->path, "%s", path);
    j->append = append;
    j->len = len;
    return j;
}

static void vdump_push(vdump_job *j)
{
    pthread_mutex_lock(&vdump_mu);
    if (vdump_tail)
        vdump_tail->next = j;
    else
        vdump_head = j;
    vdump_tail = j;
    vdump_pending += j->len;
    pthread_cond_broadcast(&vdump_cv);
    pthread_mutex_unlock(&vdump_mu);
}

// Queues one write; never waits for the disk. 0 queued, -1 refused (queue full or no writer).
static int vdump_queue(const char *path, int append, const void *a, size_t an, const void *b, size_t bn)
{
    vdump_job *j = vdump_job_new(path, append, an + bn);
    if (!j)
        return -1;
    if (an)
        memcpy(j->data, a, an);
    if (bn)
        memcpy(j->data + an, b, bn);
    vdump_push(j);
    return 0;
}

unsigned vdump_frames_wanted(int setting)
{
    if (setting <= 0)
        return 0;
    if (setting == 1)
        return VDUMP_DEFAULT_FRAMES;
    return setting > VDUMP_MAX_FRAMES ? VDUMP_MAX_FRAMES : (unsigned)setting;
}

int vdump_begin(vdump *d, const char *dir, const char *stem, uint32_t ssrc, unsigned max_frames, size_t max_bytes)
{
    memset(d, 0, sizeof *d);
    if (!dir || !stem || !max_frames || !max_bytes)
        return -1;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -1;
    int a = snprintf(d->h264, sizeof d->h264, "%s/%s.h264", dir, stem);
    int b = snprintf(d->idx, sizeof d->idx, "%s/%s.idx", dir, stem);
    if (a < 0 || b < 0 || (size_t)a >= sizeof d->h264 || (size_t)b >= sizeof d->idx)
        return -1;
    char head[256];
    int hn = snprintf(head, sizeof head,
                      "# dcord video dump: raw H.264 Annex-B (4-byte start codes), ssrc %u, %s.h264\n"
                      "# frame offset bytes keyframe rtp_ts\n",
                      ssrc, stem);
    if (hn < 0 || (size_t)hn >= sizeof head || vdump_queue(d->h264, 0, NULL, 0, NULL, 0) != 0 ||
        vdump_queue(d->idx, 0, head, (size_t)hn, NULL, 0) != 0)
        return -1;
    d->ssrc = ssrc;
    d->max_frames = max_frames;
    d->max_bytes = max_bytes;
    d->active = 1;
    return 0;
}

void vdump_end(vdump *d, const char *why)
{
    if (d->active || !d->done)
        d->why = why;
    d->active = 0;
    d->done = 1;
}

int vdump_add(vdump *d, const uint8_t *au, size_t n, int keyframe, uint32_t rtp_ts)
{
    if (!d->active)
        return 0;
    if (d->frames >= d->max_frames) {
        vdump_end(d, "frame limit");
        return 0;
    }
    if (n > d->max_bytes - d->bytes) {
        vdump_end(d, "byte limit");
        return 0;
    }
    char line[96];
    int ln = snprintf(line, sizeof line, "%u %zu %zu %d %u\n", d->frames, d->bytes, n, keyframe != 0, rtp_ts);
    // The stream first: an index line never names bytes that were not queued.
    if (ln < 0 || vdump_queue(d->h264, 1, au, n, NULL, 0) != 0) {
        vdump_end(d, "writer behind (queue full)"); // a gap would corrupt every later frame
        return 0;
    }
    if (vdump_queue(d->idx, 1, line, (size_t)ln, NULL, 0) != 0) {
        d->frames++;
        d->bytes += n;
        vdump_end(d, "writer behind (index)");
        return 1;
    }
    d->frames++;
    d->bytes += n;
    if (d->frames >= d->max_frames)
        vdump_end(d, "frame limit");
    return 1;
}

int vdump_wait_idle(int timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L)
        until.tv_sec++, until.tv_nsec -= 1000000000L;
    pthread_mutex_lock(&vdump_mu);
    int r = 0;
    while ((vdump_head || vdump_busy) && r == 0)
        r = pthread_cond_timedwait(&vdump_cv, &vdump_mu, &until);
    const int idle = !vdump_head && !vdump_busy;
    pthread_mutex_unlock(&vdump_mu);
    return idle;
}

void vdump_totals(unsigned *write_errors, unsigned *queue_full)
{
    pthread_mutex_lock(&vdump_mu);
    *write_errors = vdump_write_errors;
    *queue_full = vdump_queue_full;
    pthread_mutex_unlock(&vdump_mu);
}

// ---- decoded frames ------------------------------------------------------------------------

int vdump_dec_begin(vdump_dec *d, const char *dir, const char *stem, uint32_t ssrc, unsigned width, unsigned height,
                    unsigned max_frames, size_t max_bytes)
{
    memset(d, 0, sizeof *d);
    if (!dir || !stem || !width || !height || width > 8192 || height > 8192 || !max_frames || !max_bytes)
        return -1;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -1;
    int a = snprintf(d->y4m, sizeof d->y4m, "%s/%s.y4m", dir, stem);
    int b = snprintf(d->pgm_stem, sizeof d->pgm_stem, "%s/%s", dir, stem);
    if (a < 0 || b < 0 || (size_t)a >= sizeof d->y4m || (size_t)b >= sizeof d->pgm_stem)
        return -1;
    char head[96];
    // C420jpeg: 4:2:0 with centred chroma; what H.264 calls type 1 is close enough for a check.
    int hn = snprintf(head, sizeof head, "YUV4MPEG2 W%u H%u F30:1 Ip A1:1 C420jpeg\n", width, height);
    if (hn < 0 || (size_t)hn >= sizeof head || vdump_queue(d->y4m, 0, head, (size_t)hn, NULL, 0) != 0)
        return -1;
    d->width = width;
    d->height = height;
    d->ssrc = ssrc;
    d->max_frames = max_frames;
    d->max_bytes = max_bytes;
    d->bytes = (size_t)hn;
    d->active = 1;
    return 0;
}

void vdump_dec_end(vdump_dec *d, const char *why)
{
    if (d->active || !d->done)
        d->why = why;
    d->active = 0;
    d->done = 1;
}

int vdump_dec_add(vdump_dec *d, const uint8_t *nv12, unsigned w, unsigned h)
{
    if (!d->active)
        return 0;
    if (w != d->width || h != d->height) {
        vdump_dec_end(d, "picture size changed");
        return 0;
    }
    if (d->frames >= d->max_frames) {
        vdump_dec_end(d, "frame limit");
        return 0;
    }
    const size_t cw = (w + 1) / 2, ch = (h + 1) / 2, luma = (size_t)w * h;
    const size_t frame = 6 + luma + 2 * cw * ch; // "FRAME\n" + I420
    if (frame > d->max_bytes - d->bytes) {
        vdump_dec_end(d, "byte limit");
        return 0;
    }
    vdump_job *j = vdump_job_new(d->y4m, 1, frame);
    if (!j) {
        vdump_dec_end(d, "writer behind (queue full)");
        return 0;
    }
    memcpy(j->data, "FRAME\n", 6);
    memcpy(j->data + 6, nv12, luma);
    uint8_t *u = j->data + 6 + luma, *v = u + cw * ch;
    const uint8_t *uv = nv12 + luma;
    for (size_t i = 0; i < cw * ch; i++) {
        u[i] = uv[2 * i];
        v[i] = uv[2 * i + 1];
    }
    vdump_push(j);
    d->bytes += frame;
    if (d->frames < VDUMP_PGM_FRAMES) {
        char path[256], head[48];
        int pn = snprintf(path, sizeof path, "%s-%u.pgm", d->pgm_stem, d->frames);
        int hn = snprintf(head, sizeof head, "P5\n%u %u\n255\n", w, h);
        if (pn > 0 && (size_t)pn < sizeof path && hn > 0 && (size_t)hn < sizeof head)
            vdump_queue(path, 0, head, (size_t)hn, nv12, luma); // best effort: the .y4m is the record
    }
    d->frames++;
    if (d->frames >= d->max_frames)
        vdump_dec_end(d, "frame limit");
    return 1;
}
