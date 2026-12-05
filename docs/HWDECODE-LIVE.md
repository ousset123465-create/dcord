# Hardware decode of live video: state of play (branch feature/hwdecode-live, from a6ba471)

## What exists at a6ba471

| Piece | Where | State |
|---|---|---|
| Fault + hang guard for one risky library call | `app/src/discord/vdec_guard.hpp` | Done, host-tested |
| Probes, stages 1-4 (load, resolve via core-read of own text, alloc, create, multi-frame decode without per-frame Flush) | `app/src/discord/vdec_probe*.hpp`, `app/src/platform/ps5/vdec_probe.cpp` | Proven on the console (ovl30 to ovl32); the probe pref is 0 |
| `HwDecoder`: the real decoder, using stage 4's call sequence | `app/src/discord/vdec_hw.hpp` | Done; host-tested over a stubbed library |
| `HwFeeder`: forwarded records to pictures (gaps, restarts, EOS, one-unit delay pairing) | `app/src/discord/vdec_hw.hpp` | Done, host-tested |
| AU forwarder core to app (`GET /api/video_au`, one subscriber) | `src/video_au.h`, `src/voice_audio.c`, `src/web.c` | Done; prefs `video_hwdec` 1 = forward + keep software decode, 2 = forward + core drops its own decode of that user |
| App decode thread `run_hw` | `app/src/discord/client.cpp` | Works for the one watched stream; behind `video_hwdec` (default 0) |
| NV12 upload + GPU conversion | `app/src/gfx/yuv_video.hpp`, `yuv_pass.*` | Done, behind `video_yuv_shader` (default 0) |
| Software decode | the core (`src/video_decode.c`, FFmpeg), frames over `GET /api/video_frame` | The default, for the watched stream and every live tile |

## What was stubbed or missing

- **The hand-over.** `run_hw` set `hw_user_` (which stops the viewer's software requests) as soon as `/api/video_au` answered, **even with 204 and before any hardware picture existed**. If the decoder never produced a picture, the viewer got no frames at all, and `VideoViewer::tick` turned that into **"Stream ended"** after `kEndedMs`. With `video_hwdec 2` the core had also dropped its own decoder for that user, so nothing could recover. This is the most likely cause of the old "stream ended after 2-3 s" symptom. **It is a hypothesis.** It was read from the code, not reproduced on the console.
- **No per-stream failure policy.** One failure turned hardware decode off for the whole launch (`hw_failed_`), and a no-output decoder was never detected.
- **No watchdog.** A Decode that hangs blocks `run_hw` forever, and the viewer stays handed over to it.
- **No startup probe.** The first sign of a bad platform was a failed open in the middle of a call.
- **No stream gate.** Output carries no PTS, and `HwFeeder` pairs pictures with units first-in, first-out. A stream with B-frames (reordering) would pair pictures with the wrong unit.
- **No memory budget.** Each decoder needs about 95-103 MB, and nothing limited the number of decoders.
- **A mid-stream Reset** on a restart, which can wedge the decoder (EVO-PLAYER-PS5's finding).

## What blocks default-on (and what this branch does about it)

1. **Hand-over before proof.** The app now hands the viewer to hardware only after the first good hardware picture. Until then, and after any failure, the core's software frames keep flowing. The default is `video_hwdec 1` (software decode stays alive in the core). Mode 2 stays opt-in.
2. **Failures.** Each stream falls back to software and retries hardware at its next keyframe. A stream that fails twice downgrades hardware decode for the launch, with one log line.
3. **Hangs.** A no-output watchdog in the session catches a decoder that stops producing pictures. A 10 s busy watchdog on the video thread abandons a decode thread stuck inside a library call.
4. **Platform.** A cached probe runs once on the decode thread, never on the UI thread: the sysmodule loads and the nine calls resolve in the app's own text, with no allocation. Hardware decode starts only if it passes.
5. **Measured on the console only:** fps, latency and CPU with the default on, the 0x33 frame-pool protection, and long-call stability. See `docs/HWDECODE-LIVE-BUILD-LOG.md`.

## Limits that remain

- The core forwards to **one subscriber**, the watched stream (`src/video_au.h`). Live tiles stay on software. `HwBudget` caps concurrent decoders at min(`VLIVE_BUDGET`, budget / 103 MiB) = 2, so lifting the one-subscriber limit in the core is the only remaining step for tiles.
- HEVC is not wired, because `HwDecoder` configures AVC only. HEVC streams use software.
