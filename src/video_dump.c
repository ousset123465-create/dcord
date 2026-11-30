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

// Queues one write; never waits for the disk. 0 queued, -1 refused (queue full or no writer).
static int vdump_queue(const char *path, int append, const void *a, size_t an, const void *b, size_t bn)
{
    pthread_once(&vdump_once, vdump_start);
    if (!vdump_thread_ok)
        return -1;
    pthread_mutex_lock(&vdump_mu);
    const int full = vdump_pending + an + bn > VDUMP_QUEUE_BYTES;
    if (full)
        vdump_queue_full++;
    pthread_mutex_unlock(&vdump_mu);
    if (full)
        return -1;
    vdump_job *j = malloc(sizeof *j + an + bn);
    if (!j)
        return -1;
    j->next = NULL;
    snprintf(j->path, sizeof j->path, "%s", path);
    j->append = append;
    j->len = an + bn;
    if (an)
        memcpy(j->data, a, an);
    if (bn)
        memcpy(j->data + an, b, bn);
    pthread_mutex_lock(&vdump_mu);
    if (vdump_tail)
        vdump_tail->next = j;
    else
        vdump_head = j;
    vdump_tail = j;
    vdump_pending += j->len;
    pthread_cond_broadcast(&vdump_cv);
    pthread_mutex_unlock(&vdump_mu);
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
