# Overlay video: status only (still-frame preview CANCELLED)

Status: status-only half implemented end to end (core sends L/C, overlay shows the badges),
host-tested, built for PS5 as 20261130-ovl13 and again in 20261130-ovl14 (2026-11-30). The LIVE/CAM
badges are **unverified on hardware**. Claims are marked **VERIFIED** (host test or `file:line`) or
**HYPOTHESIS** (not yet seen on hardware). The shipped feature is the status badges only.

## Decision

Cameras and screenshares are watched **only in the Discord app** (foreground). The in-game
overlay shows **status only**: who is streaming (Go Live), who has a camera on, and a hint
that watching happens in the app.

**CANCELLED by the owner's decision (2026-11-30): the still-frame half (Part B below).** The
overlay shows status only; video is watched in the app. **No frame writer, no PNG writer and
no `overlay_video` pref are to be built** (core, app or overlay). Part B is kept below only as
a record of the reader code already in `discord_app.inc`; with no `overlay_video` slot sent
by the core it stays at its default 0, so the reader never touches the filesystem.

Also note: the core's `video_receive` pref now defaults to **0** (`src/prefs.c`), so no call
negotiates video until the in-app video player exists. The LIVE/CAM badges do not depend on it:
they come from the gateway voice states (`self_stream` / `self_video`).

## Part A: status only (default)

### Wire format: the people field of text.bin (not lists.bin)

The call view's participants come from the core line's `people` field (text.bin,
`overlay/src/app/discord_app.inc` header comment, parsed in `parse()`), not from lists.bin.
lists.bin `V`/`F` records describe *other* channels and friends' calls. So the media flags
go where the call view already reads its mute marks:

```
people  id~avatar~name~flags,...
        flags[0]  t talking, m muted, d deafened, -      (unchanged)
        then 0..2 media markers, any order:
          L  Go Live in this call (voice state self_stream)
          C  camera on            (voice state self_video)
        unknown characters are skipped
```

- Backward compatible both ways (**VERIFIED** by host test). An old core sends one
  character, which the new panel reads as no media. An old panel reads only `flags[0]`.
- **lists.bin size impact: 0 bytes.** lists.bin v1 and `src/overlay_lists.h` are unchanged.
- **text.bin impact:** at most +2 bytes per person, and the core sends at most 8 people
  (`MAX_PEOPLE`). The worst case is +16 bytes on the 2047-byte line. The encoder already
  drops whole people that do not fit (`src/overlay.c:150`), so nothing can overflow.
- Reference encoder and decoder: `encode_person_flags` / `decode_person_flags` in
  `discord_app.inc`. The round trip and the +2-byte bound are unit tested.

### Panel behaviour (`discord_app.inc`)

- Each person row gets a coral badge under the name: `LIVE`, `CAM` or `LIVE · CAM`. The
  existing mute/deafen/talking icon at the right of the row is unchanged.
- Focus: Left/Right/Up/Down still cycle the four tiles. When anyone shown is streaming or has
  a camera on, the cycle continues through those people (top to bottom) and then wraps back
  to Mute. A focused person gets a focus frame (`men_focus` art). The tile focus hides and the
  Cross hint reads **Watch in app**. With no media in the call, the cycle is exactly the old
  four tiles (tested).
- Cross on that person shows **Open Discord to watch** in place of the badge for 4 s. It also
  writes one overlay.log line through the new `Builder::log` →
  `engine_log` (`overlay/src/core/worker.cpp`), for example:
  `APP WATCH in app: user=11 live=1 cam=0 overlay_video=0 (hint shown, nothing played)`.
  **No cmd.bin command is sent and nothing is decoded or played** (tested: `sent` stays empty).
- If the focused person stops streaming or turns the camera off, focus falls back to the Mute
  tile.

### Widget budget

**220 / 224** (was 213; **VERIFIED**, `assert(used==220)`). The 7 new widgets are: 4 row
badges (labels), 1 row focus frame, 1 watch note label, 1 frame image. That leaves 4 slots.

## Part B: experimental still frames — CANCELLED (record only; never enabled)

### The pref

- Name: **`overlay_video`** (0 off, 1 on). It is separate from the video-receive worker's
  `video_receive`.
- The panel reads it as **settings slot 18** of the core line. A core that sends only 18
  slots leaves it at the default 0 (off), so the feature is off until the core sends it
  (tested).
- The panel has **no row** for it. The row belongs in the app's Settings screen.

### File contract (app-side writer: CANCELLED, will not be built)

| Item | Contract |
|---|---|
| Path | `/user/data/dcord/overlay/video-<user_id>.png` (`user_id`: Discord snowflake, digits only, 1..23 chars; anything else is never read) |
| Content | Newest decoded frame of that user's camera or stream, scaled to **320x180** PNG (RGB or RGBA) |
| Rate | At most **1 write per second** per user |
| Atomicity | Write `video-<user_id>.png.tmp`, then `rename()` over the final name, so the reader never sees a partial PNG |
| Freshness | The file's mtime is the frame time. The reader treats a file **older than 3 s** (or more than 3 s in the future) as stale |
| Cleanup | Delete the file when that user's video ends or the call ends (stale files are already ignored after 3 s) |
| Who writes | The app-side decoder (later phase, see `docs/VIDEO-RECEIVE-PLAN.md`). It must also run only while `overlay_video=1` |

### Reader (dormant code: `poll_frame`, `classify_frame`, `frame_path`; never enabled because the core never sends `overlay_video`)

- **Toggle off: the file is never touched.** There is no `stat` or read, whatever the focus
  (tested: 0 stat calls across many ticks).
- The reader only looks while all of these hold: the pref is on, the panel is open on the
  Call page, the keyboard is closed, and a person with LIVE/CAM is focused.
- **At most one `stat()` per second**, enforced globally even when focus changes quickly
  (tested). The reader only calls `stat`. Loading the PNG is the engine's `set_image`, so a
  panel update never waits on file I/O in app code.
- A fresh file is shown as a 480x270 image (320x180 at 1.5x), left of the panel and level with
  the focused row. A newer mtime re-points the image (`set_image("")` then the path).
- A missing, empty, non-regular or stale file hides the image, and the normal LIVE/CAM badge
  stays (tested).

## What is NOT done (outside this worker's files) and exact follow-ups

1. **Core encoder for L/C: DONE (ovl13).** The core now sends the L/C markers.
   `overlay_person` has `int live, cam;` (`src/overlay.h`); `overlay_line` appends `L` then `C`
   after the unchanged first flag character (`src/overlay.c:152-155`); compose copies them from
   `chat_person.live/cam` (`src/overlay.c:672-673`), which `chat_call_people` fills from the
   voice state's `self_stream` / `self_video` (`src/chat.c`; `set_voice` now keeps `self_video`).
   `chat_voice_media()` (`src/chat.h`) answers the same for one user.
2. **Core settings slot 18 (`overlay_video`): CANCELLED.** Do not add it (still-frame half
   cancelled by the owner).
3. **App Settings row for `overlay_video`: CANCELLED.** Do not build it.
4. **App-side frame/PNG writer: CANCELLED.** Do not build it. Video is watched in the app's
   own player (a later phase, `docs/VIDEO-RECEIVE-PLAN.md`), which is when `video_receive`
   gets enabled.

## HYPOTHESES (unproven on a console; the PNG/stat items only concern the cancelled still-frame half)

- **HYPOTHESIS**: PUI reloads the PNG from disk when `set_image` goes `""` → same path. If it
  caches by path, the writer must alternate two names (e.g. `video-<id>-a.png` / `-b.png`) and
  the reader must follow the newer one.
- **HYPOTHESIS**: one `stat()` per second from the ShellUI UI thread is negligible, and
  ImageBox decoding of a 320x180 PNG once a second does not stall the panel.
- **HYPOTHESIS**: the `men_focus` art reads well stretched over a 519x132 call row, and the
  shifted hint positions (Watch in app / Close / Settings) fit at real PUI text widths.
- **HYPOTHESIS**: the PS5 `stat` reports `st_mtime` in wall-clock seconds that match the
  writer's clock (same console, so expected).

## Tests (host, WSL g++ 13, ASan+UBSan)

`overlay/tests/discord_app.cpp` adds:

- flag encode/decode unit tests: all base×L×C combinations round-trip, unknown markers are
  skipped, old one-character lines still parse, and the +2-byte bound holds
- frame unit tests: path validation, the 3-second staleness bounds both ways, the 1 Hz
  throttle, no stat while off or with nobody focused, a newer mtime causes a redraw, stale
  and missing fall back
- panel tests: badges, the focus cycle through media people, Watch in app (hint, log line,
  no command), the note expiring, the pref off meaning no file access, the pref on with a
  fresh frame showing, a stale frame falling back to the badge, focus resetting when the
  camera goes off, and old-core behaviour unchanged

`overlay/tests/preview.cpp`'s fake `Vt` gains the trailing `log_fn` (nullptr).
