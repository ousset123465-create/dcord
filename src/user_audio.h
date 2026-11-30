// SPDX-License-Identifier: AGPL-3.0-or-later
// Local per-participant playback: "mute for me" and a 0..200 % volume for each Discord user,
// as the official clients keep them (only this console hears the difference; Discord is never
// told). The engine (voice_audio.c play()) decodes every speaker into its own FIFO keyed by SSRC
// -> user id, so the gain is applied to that user's decoded frame before the mix.
//
// Thread-safe (own mutex). Kept in DATA_DIR/user_audio ("<user_id> <volume> <muted>" a line) so
// the choice outlasts the call and the core, like Discord's own local settings.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define UA_MAX_USERS 256   // people with a non-default setting
#define UA_VOLUME_MAX 200  // percent; Discord's own slider goes to 200 %
#define UA_VOLUME_DEFAULT 100

typedef struct {
    char user[32];
    int volume; // 0..UA_VOLUME_MAX
    int muted;  // 0 or 1
} ua_entry;

// Where the settings are kept; loads them. NULL: memory only (tests). Safe to call again.
void ua_init(const char *data_dir);
// volume: 0..200, or -1 to keep; muted: 0/1, or -1 to keep. 0 on success, -1 for a bad id or value.
// An entry back at the defaults (100 %, not muted) is dropped. Saved at once when ua_init had a dir.
int ua_set(const char *user_id, int volume, int muted);
// The user's settings (the defaults when none).
void ua_get(const char *user_id, int *volume, int *muted);
// The gain to mix this user at, in 1/256 (256 = 100 %, 512 = 200 %); 0 when muted for us.
int ua_gain_q8(const char *user_id);
// Every non-default entry, up to max; returns how many.
int ua_list(ua_entry *out, int max);
// Forget everything (tests; sign-out).
void ua_clear(void);

// Pure: adds n samples of pcm to acc at gain_q8 (1/256 units). gain 256 is a plain add.
void ua_mix_add(int32_t *acc, const int16_t *pcm, size_t n, int gain_q8);
