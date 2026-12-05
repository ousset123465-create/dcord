# Build log: hardware decode of live video as the default (feature/hwdecode-live)

Branch `feature/hwdecode-live`, from `a6ba471`. Source only: no console build, no install, and nothing under `deliverables-*` touched. The state of play is in `docs/HWDECODE-LIVE.md`.

**Reference implementation.** EVO-PLAYER-PS5 (GPL-3.0) is the one console-proven public videodec2 player. This branch takes **facts and rules** from it: the protections, the no-reorder gate, the recreate-instead-of-Reset rule, the 10 s watchdog idea, and the teardown order (compared below). **No code was adapted**, so none of its text is in this tree. Credit goes to its authors and to EdGlantine for the `max_num_reorder_frames == 0` rule. If code from it is ever adapted, it must carry its GPL-3.0 notice, and AGPL-3.0-or-later (this project) may include GPL-3.0 code under section 13 of both licences.

## 1. Decoder bring-up hardening (`app/src/discord/vdec_hw.hpp`)

- Every direct region (compute, gpu, cpu_gpu, frame pool, AU pool) is now mapped `0x33` (`kProtHwDirect`). Stage 4 (ovl32) ran gpu and frames at `0x32`. `0x33` is a superset (it adds CPU read, and the CPU does read the frame pool in `fill_frame`), and it is EVO's shipping value. Flexible memory stays `0x03`, type 12, 16 KiB alignment. **Console check needed.**
- Each `open()` stage logs a line before it runs (`hwdec open step=begin|sysmodule|resolve|query_compute|alloc_queue|query_decoder|allocate|create_decoder|reset`), together with the QueryDecoderMemoryInfo sizes. A config that faults the process then leaves the stage name in the log.
- A stream restart now closes the decoder and recreates it (CreateDecoder + Reset) at the next keyframe. There is no mid-stream Reset any more.
- Drain stays as it was: Flush only at a drain point (restart, EOS, page-out), never per frame. The loop is now bounded at 64 (`kHwDrainMax`). EVO flushes when Decode returns `valid == 0`. Stage 4 shows that with pipeline depth 1 the first Decode always returns `valid == 0` and every later one returns the previous unit's picture, so flushing on `valid == 0` would mean a Flush per frame. That is the proven behaviour, so it is kept.
- `HwDecoder::probe()` loads the sysmodule and resolves the nine calls in the app's own module text. It allocates nothing and creates no decoder.
- Teardown order is unchanged and console-proven (stage 3/4): delete decoder, AU (input) pool, frame pool, cpu_gpu, gpu, flexible, release queue, compute. EVO frees the frame pool before the input pool. The two are independent allocations, so the order was not changed without a console run.
- Struct sizes: every struct is zeroed and its `size` set before the call. This was already true.

Test evidence: `vdec-hw-test` 6/6. The restart test asserts close + recreate with zero `reset` calls, all five direct regions at `0x33`, and every `step=` line present.

## 2. Decoder lifecycle per stream (`app/src/discord/hwdec_live.hpp` `HwStreamSession`, `app/src/discord/hwdec_sps.hpp`)

- **Lazy create** at the first keyframe that passes the gate. P units before it are skipped and a keyframe is requested.
- **Gate.** The output carries no PTS, so H.264 is accepted only when the SPS VUI has `max_num_reorder_frames == 0`, or when the profile has no B-frames (Baseline, Constrained High). The stream must also be 8-bit 4:2:0 progressive, landscape, at most 1920x1088. Anything else stays on software, with one line. The gate is checked again at every keyframe, so if the sender switches to a reordering stream mid-call, the decoder closes and the stream goes to software. HEVC is not wired (`HwDecoder` is AVC only).
- **Parameter sets** are cached by id. A bare IDR gets the cached SPS/PPS in front, so a decoder recreated after a page-out or a fallback can start at any IDR.
- Units go through the existing `HwFeeder` (vfwd_follow: gaps, restarts, EOS) with **no Flush per frame**. `serving()` is true only after the first good picture.
- **Destroy** on page-out (app off screen), unsubscribe, end of stream, and app exit. The memory comes back each time, and none of these count as failures.
- **Budget:** `HwBudget` reserves 103 MiB per decoder and allows at most min(`VLIVE_BUDGET`, 206 MiB / 103 MiB) = 2 decoders at once. A stream without a slot stays on software, with one line.
  - Budget discrepancy, reported and not silently changed: with the brief's QueryDecoderMemoryInfo values (cpu 20,959,104, gpu 34,820,096, cpu_gpu 12,175,104, max_frame 3,346,432, alignment 256), the live config takes 74,498,048 B direct + 20,971,520 B flexible = **95.5 MB (91.0 MiB)**. That counts 3 frame slots of 3,358,720 B (16 KiB-rounded) and 3 AU slots of 4 MiB. Stage 4's 8 MiB AU slots would bring it to about 108 MB. The 103 MiB reservation covers the live config with headroom.
- **Hand-over (`app/src/discord/client.cpp` `run_hw`, `app/src/discord/video_viewer.hpp` `rebase`).** The viewer moves to hardware frames only at the first good hardware picture, and moves back the moment the session stops serving. The core keeps decoding in software (`video_hwdec 1`), so the hand-back loses nothing.
- **Old symptom: "stream ended after 2-3 s".** Two code-level causes were found:
  - `hw_user_` was set as soon as `/api/video_au` answered, even with a 204 and before any picture, which stopped the software path.
  - Hardware frames were numbered from 1 after software frames that carried the core's higher seq, so `push_frame` dropped every hardware frame as stale and the viewer reported "Stream ended" after `kEndedMs` = 3000 ms.

  `tests/video_viewer.cpp hw_handover` reproduces the second cause on the host and shows the fix. **That this was the console's root cause still has to be confirmed on the console.**

Test evidence: `hwdec-live-test` (keyframe-less start, mid-stream restart, page-out/EOS destroy, SPS gate, budget) and `video-viewer-test` (hand-over).

## 3. Fallback policy (`HwStreamSession::fail`, `HwDecodePolicy`)

- A failure is any of:
  - open or allocation refused
  - a fault or hang in a call (the library is then dead)
  - 32 decode errors without a picture in between (EVO's tolerance after a reset)
  - 8 error pictures in a row
  - the no-output watchdog (section 4)
- Each failure closes the decoder at once. If the library is dead, nothing more is called in it, and its slot stays held because its memory is still taken. The decoder is never left half-open. One line is logged: `[HWDEC] stream <id>: hardware decode failed (<reason>): software for this stream, retry at the next keyframe (failure 1 of 2)`.
- **Downgrade:** a stream that fails twice, or a dead library, ends hardware decode for this launch. One line is logged: `[HWDEC] downgrade: hardware decode off for this launch (...)`.
- **Startup probe:** it runs once and is cached, on the decode thread, never on the UI thread. It logs `[HWDEC] startup probe: sound|unsound ... us=N`. If unsound, the launch uses software only.
- **Default:** `video_hwdec` = 1 (`src/prefs.c`). Consoles whose prefs file already says `video_hwdec 0` have it read as the default, unless `video_hwdec_chosen` = 1, which any explicit set writes. `video_yuv_shader` stays 0. `video_hwdec 2`, where the core drops its own decode, stays opt-in.
- **Settings toggle:** Settings > Voice > "Hardware video decoding", placed after Video feeds (`app/src/screens/settings.cpp`), with help text in `src/settings_help.h`.

Test evidence: `hwdec-live-test` (create failure, submit failure, fault, downgrade after two failures, cached probe), `controller-prefs-test` (migration), `audio-settings-test` (toggle row and help).

## 4. Watchdogs (`HwStreamSession::watchdog`, `HwHangWatch`)

- **No output:** with two or more units decoded and no picture for 2 s, the session falls back, and the next keyframe recreates the decoder. Pipeline depth 1 holds one unit back, so a paused stream is not treated as stuck. `tick()` runs the check on empty polls.
- **Hang:** a blocked decode call cannot be cancelled. `run_hw` stamps every session call, and `run_video` (the client's video thread, not the UI thread) abandons a call stuck for 10 s. The viewer goes back to software at once with `[HWDEC] watchdog: a decoder call has run N ms; decoder abandoned...`. If the call ever returns, the decode thread destroys that decoder and ends. `Client::~Client` does not join a decode thread that is stuck inside a call.
- The UI thread never waits on the decoder. It takes frames under `video_mutex_`, which no decoder call holds.

Test evidence: `hwdec-live-test` (watchdog: fires at 2.0 s and not at 1.95 s, `tick()` path, paused stream left alone; hang watch: fires once, at 10 s).

## Host test run (WSL Ubuntu 24.04, g++ 13.3)

```
hwdec-live-test: all 9 cases passed        (also with -fsanitize=address,undefined)
vdec-hw-test: all 6 cases passed
video-viewer-test: ... rebase hands over between software and hardware frames (the 3 s "Stream ended" reproduced without it) passed
controller-prefs-test: ... video_hwdec default-on migration passed
audio-settings-test, mic-test, client-num-test, chat-embeds-test, hub-model-test: pass (client.cpp builds -Werror, ASan/UBSan)
```
Not run here: `stream-receive-test` (needs host FFmpeg and libdave) and `web-test` (its build fetches a CA bundle into `.deps`).

## Console only: what to measure and the log lines to look for

1. Probe: `hwdec probe step=sysmodule`, `hwdec resolved own_handle=...`, `[HWDEC] startup probe: sound, hardware decode is the default us=N` (expect N in the low milliseconds).
2. Bring-up at 0x33: `hwdec open step=begin` through `step=reset`, then `hwdec open max=1920x1088 rc=0 direct=... flexible=...`. If a fault happens instead, the last `step=` line names the stage.
3. Hand-over: `[HWDEC] stream <id>: hardware decoder starting at keyframe ... reorder=0`, then `... hardware pictures flowing (WxH), viewer handed over`. No "Stream ended" should appear on screen.
4. Steady state: every 2 s, `[HWDEC] stats ... state=running serving=1 fps=... decode_us med/p95 ... latency_ms ... failures=0 slots=1/2`. Compare CPU and fps against `video_hwdec 0`.
5. Gate on real senders: `[HWDEC] stream <id>: software (SPS ...)` shows when a sender's SPS has no `bitstream_restriction`. If this is common, the gate is what limits coverage.
6. Failure paths (force them with a bad stream, or by unplugging network mid-call): `hardware decode failed (...)`, `viewer back on software frames (...)`, `[HWDEC] downgrade:`, `[HWDEC] watchdog:`. The picture should keep going on software.
7. Page-out (PS button home and back): `decoder closed (page-out)`, then a fresh `starting at keyframe` on return.
8. A long call (30 min or more) with a 1080p camera: memory stays flat, `opens` counts only restarts, and fps holds.
