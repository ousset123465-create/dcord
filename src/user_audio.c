// SPDX-License-Identifier: AGPL-3.0-or-later
// Local per-participant playback settings (user_audio.h).
#include "user_audio.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static ua_entry table[UA_MAX_USERS];
static int count;
static char path[256];

static int valid_id(const char *id)
{
    if (!id || !*id || strlen(id) >= sizeof table[0].user)
        return 0;
    for (const char *p = id; *p; p++)
        if (*p < '0' || *p > '9')
            return 0; // a snowflake
    return 1;
}

static ua_entry *find(const char *id)
{
    for (int i = 0; i < count; i++)
        if (strcmp(table[i].user, id) == 0)
            return &table[i];
    return NULL;
}

// mu held.
static void save(void)
{
    if (!path[0])
        return;
    char tmp[sizeof path + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    for (int i = 0; i < count; i++)
        fprintf(f, "%s %d %d\n", table[i].user, table[i].volume, table[i].muted);
    if (fclose(f) == 0)
        rename(tmp, path);
    else
        remove(tmp);
}

// mu held. 0 ok.
static int put(const char *id, int volume, int muted)
{
    if (!valid_id(id) || volume < -1 || volume > UA_VOLUME_MAX || muted < -1 || muted > 1)
        return -1;
    ua_entry *e = find(id);
    const int v = volume >= 0 ? volume : e ? e->volume : UA_VOLUME_DEFAULT;
    const int m = muted >= 0 ? muted : e ? e->muted : 0;
    if (v == UA_VOLUME_DEFAULT && !m) { // back at the defaults: nothing to keep
        if (e)
            *e = table[--count];
        return 0;
    }
    if (!e) {
        if (count >= UA_MAX_USERS)
            return -1;
        e = &table[count++];
        snprintf(e->user, sizeof e->user, "%s", id);
    }
    e->volume = v;
    e->muted = m;
    return 0;
}

void ua_init(const char *data_dir)
{
    pthread_mutex_lock(&mu);
    count = 0;
    path[0] = 0;
    if (data_dir) {
        snprintf(path, sizeof path, "%s/user_audio", data_dir);
        FILE *f = fopen(path, "r");
        if (f) {
            char id[64];
            int v, m;
            while (fscanf(f, "%63s %d %d", id, &v, &m) == 3)
                put(id, v, m); // bad lines are skipped by put's checks
            fclose(f);
        }
    }
    pthread_mutex_unlock(&mu);
}

int ua_set(const char *user_id, int volume, int muted)
{
    pthread_mutex_lock(&mu);
    const int r = put(user_id, volume, muted);
    if (r == 0)
        save();
    pthread_mutex_unlock(&mu);
    return r;
}

void ua_get(const char *user_id, int *volume, int *muted)
{
    pthread_mutex_lock(&mu);
    const ua_entry *e = user_id ? find(user_id) : NULL;
    if (volume)
        *volume = e ? e->volume : UA_VOLUME_DEFAULT;
    if (muted)
        *muted = e ? e->muted : 0;
    pthread_mutex_unlock(&mu);
}

int ua_gain_q8(const char *user_id)
{
    int v, m;
    ua_get(user_id, &v, &m);
    return m ? 0 : v * 256 / 100;
}

int ua_list(ua_entry *out, int max)
{
    pthread_mutex_lock(&mu);
    int n = 0;
    for (; n < count && n < max; n++)
        out[n] = table[n];
    pthread_mutex_unlock(&mu);
    return n;
}

void ua_clear(void)
{
    pthread_mutex_lock(&mu);
    count = 0;
    save();
    pthread_mutex_unlock(&mu);
}

void ua_mix_add(int32_t *acc, const int16_t *pcm, size_t n, int gain_q8)
{
    if (gain_q8 <= 0)
        return;
    if (gain_q8 == 256) {
        for (size_t i = 0; i < n; i++)
            acc[i] += pcm[i];
        return;
    }
    for (size_t i = 0; i < n; i++)
        acc[i] += (int32_t)pcm[i] * gain_q8 / 256; // at most 2x int16: the limiter takes the peaks
}
