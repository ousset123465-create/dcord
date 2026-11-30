// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// /data/ps5-discord/broadcast.log (see bc_diag.c). Callers outside the core's full link
// (capture-test) declare these weak and skip them when absent.
void bc_diag_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void bc_diag_start(void);              // header at core start
void bc_diag_audio(const char *when);  // route/port/USB snapshot (call join, Go Live start)
