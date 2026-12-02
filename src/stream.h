// SPDX-License-Identifier: AGPL-3.0-or-later
// Go Live: the Discord side of a broadcast (docs/go-live.md). Asks the gateway for a
// stream in the current call, opens the stream's own voice connection (websocket, UDP,
// its own DAVE group) and sends the broadcast's H.264 picture and Opus game sound.
#pragma once
#include <cJSON.h>

void stream_init(void);       // gives the broadcast (broadcast.h) its frame sink
int stream_start(void);       // in a connected call; 0 when asked, -1 with stream_error()
void stream_stop(void);
// Go Live on or off: the picture (broadcast.h) and Discord's side together. 0, or -1 with
// *why set (bc_error() or stream_error()).
int stream_golive(int on, const char **why);
// Watching someone else's Go Live needs no call here: the app's frame requests for "0<user>" start
// and stop it (stream_watch.h, vau_stream_on_view; state in GET /api/voice stream_watch).
// Gateway thread: the next op (18 create, 20 watch, 22 paused, 19 delete) to send, or NULL. Caller frees.
cJSON *stream_take_gateway(void);
int stream_gateway_pending(void); // ops queued for the gateway thread
void stream_forget_gateway(void);  // another account next: the last one's ops must not go out on it
// Gateway dispatch: STREAM_CREATE, STREAM_SERVER_UPDATE, STREAM_UPDATE, STREAM_DELETE.
void stream_on_dispatch(const char *type, cJSON *d);
const char *stream_state(void); // "off", "starting", "live", "error"
const char *stream_error(void);
int stream_viewers(void);
