// Voice messages (Discord message flag 8192): the audio file Discord expects and plays back,
// Ogg Opus, mono 48 kHz, plus the duration and waveform its attachment carries.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Pure codec, no I/O: vn_encode turns this console's mic PCM into the Ogg file the upload sends;
// vn_decode turns a received voice message back into PCM for the app to play. The upload itself
// (POST /channels/{id}/attachments, PUT to the upload URL, POST the message) is web.c's.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define VN_RATE 48000
#define VN_MAX_SECONDS 300 // Discord's own clients stop at about 20 minutes; this console at 5
#define VN_WAVEFORM 256    // loudness samples in the attachment's waveform at most

typedef struct {
    uint8_t *ogg; // the file, caller frees (vn_free)
    size_t ogg_len;
    double duration_s;
    char waveform_b64[((VN_WAVEFORM + 2) / 3) * 4 + 1]; // base64 of up to 256 bytes 0..255
} vn_file;

// Mono S16 PCM at 48 kHz (n samples, at most VN_MAX_SECONDS) into an Ogg Opus voice message.
// 0 on success; -1 on no audio, too long, or an encoder failure (out untouched then).
int vn_encode(const int16_t *pcm, size_t n, vn_file *out);
void vn_free(vn_file *f);

// An Ogg Opus file (mono or stereo, any stream serial) into mono S16 PCM at 48 kHz, pre-skip
// removed. *pcm is malloc'd (caller frees), *n its samples. 0 on success, -1 on a file that is
// not Ogg Opus or does not decode.
int vn_decode(const uint8_t *ogg, size_t len, int16_t **pcm, size_t *n);

// Tried first by vn_decode when set (video_file.c: a posted video's sound): 1 not its kind of file,
// else vn_decode's own result.
extern int (*vn_other_decode)(const uint8_t *file, size_t len, int16_t **pcm, size_t *n);

// The waveform as Discord draws it: count (1..VN_WAVEFORM) peak loudness values 0..255 over the
// whole clip. Exposed for the test.
void vn_waveform(const int16_t *pcm, size_t n, uint8_t *out, int count);
