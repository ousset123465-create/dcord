// SPDX-License-Identifier: AGPL-3.0-or-later
// The host build has no USB Bluetooth adapter.
#include "game_audio.h"
#include "headset.h"

void hs_init(const char *data_dir, const char *firmware_dir)
{
    (void)data_dir;
    (void)firmware_dir;
}

int hs_power(int on)
{
    (void)on;
    return -1;
}

void hs_shutdown(void)
{
}

int hs_scan(void)
{
    return -1;
}

int hs_connect(const char *addr)
{
    (void)addr;
    return -1;
}

int hs_disconnect(void)
{
    return -1;
}

int hs_forget(const char *addr)
{
    (void)addr;
    return -1;
}

cJSON *hs_state_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "on", 0);
    cJSON_AddStringToObject(o, "state", "unavailable");
    return o;
}

// No capture on the host: Go Live's sound is silent here.
int ga_acquire(void)
{
    return -1;
}

int ga_acquire_headset(void)
{
    return -1;
}

void ga_tv_start(const char *directory) { (void)directory; }
void ga_tv_app_ready(void) {}

void ga_tv_unmute(int final)
{
    (void)final;
}

int ga_tv_unmute_now(void)
{
    return 1;
}

void ga_release(int id)
{
    (void)id;
}

int ga_read(int id, float *pcm, unsigned max_bytes)
{
    (void)id;
    (void)pcm;
    (void)max_bytes;
    return -1;
}

int ga_read2(int id, float *pcm, unsigned max_bytes, unsigned stale_ms, int *discontinuity)
{
    (void)id;
    (void)pcm;
    (void)max_bytes;
    (void)stale_ms;
    if (discontinuity)
        *discontinuity = 0;
    return -1;
}

int ga_live(void)
{
    return 0;
}

unsigned ga_queued_frames(int id, int *discontinuity)
{
    (void)id;
    if (discontinuity)
        *discontinuity = 0;
    return 0;
}
