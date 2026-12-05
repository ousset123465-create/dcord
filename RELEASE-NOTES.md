# Dcord for PS5 FW 13.60 (ovl35): overlay call order, voice channel tree, Friend Activity, Friends tab, UTF-8 names

**ONLY TESTED ON FIRMWARE 13.60** (one console, model CFI-1215A). No other firmware or model was tested. Do not update a
jailbroken console to use this.

Dcord is an unofficial Discord client for jailbroken PS5 consoles. This is a **fork of
[dcord by abhi245y](https://github.com/abhi245y/dcord)**, who created the client. The 13.60 work builds on
[Booskazed](https://github.com/Booskazed/ps5-discord)'s.

| | |
|---|---|
| Version | `0.6.0-alpha.2-dev+gb09c978-ovl35` (`BUILD_ID=20261204-ovl35`, `CUSTOM=1`) |
| Tag | `v0.6.0-alpha.2-fw1360-ovl35` (prerelease) |
| Binaries built from | commit `b09c978`, a clean tree |
| Tag commit | two commits after `b09c978`: `24a8102` (one line in `src/chat.c`, see below) and a commit that changes documentation only |
| Status | Alpha. Installed on the FW 13.60 console and read back (257 files, 0 mismatches). **Not launched yet.** The overlay changes are **visually unverified** |

**Risk:** a third-party client can break Discord's Terms of Service, and Discord can suspend or ban the account.
Not affiliated with or endorsed by Discord Inc. or Sony Interactive Entertainment. See `TRADEMARKS-AND-TOS.md`.

## Install

1. The PS5 must already be jailbroken, with **kstuff**, **elfldr** (port 9021) and **ShadowMountPlus** loaded for this boot.
   ps5debug is not needed.
2. Download `PPSA99072.zip` and `SHA256SUMS` and compare the hash. Back up an older install.
3. **Close Dcord completely first.** Unzip. Copy the `PPSA99072` folder to `/data/homebrew/` and set it to 777, recursive.
4. Open Dcord. **Dcord must be restarted to pick up this build**: a Dcord that was already running keeps the old core and
   overlay until it is closed and opened again. Settings, About must show `0.6.0-alpha.2-dev+gb09c978-ovl35`.
5. On a new install, scan the QR code with the Discord mobile app.

Full steps: `INSTALL.md`. With an AI assistant: `AI-SETUP.md`.

## New in ovl35: the in-game overlay

1. **Stable in-call order.** People in a call stay in the order they joined. Before, whoever was talking moved to the top,
   and a mute, deafen, camera or Go Live change moved that person to the bottom, so the cursor landed on someone else.
   Talking is now only a mark (ring and bars). The cursor stays on the person it was on. The app's call grid no longer
   reorders on a mute change either.
2. **Expandable voice channels, empty ones included and joinable.** The Voice tab lists every voice channel of the server
   (up to 48, in Discord's order) with its count (`0`, `3`, `0/4`). Triangle (or Right) opens a channel to show who is in it,
   with Muted / Deafened / LIVE / CAM; Left closes it. An empty channel reads "Empty · Cross joins" and Cross joins it.
   Cross on a person joins their channel. Open channels and the selected channel are kept per server.
3. **Friend Activity tab.** Friends in voice, with avatar, name and where they are: "Server · Channel" or a DM call. A friend in
   a channel your account cannot see shows as "Server · In a voice channel", marked Private, without the channel's name
   and not joinable (before, such friends were left out). Cross joins; Triangle opens a profile card with status, custom
   status, activity ("Playing X", "Listening to X") and where they are in voice.
4. **Friends tab with chat and call.** Your friends: online ones and recent DMs first, then the other online friends, then
   offline ones (dimmed, at the bottom). Up to 100 are listed; the header says "first 100 of N" when there are more.
   Cross opens their chat in the Chat tab (the DM is created if it does not exist yet). Square calls them, or joins the call
   already going on in your DM. Triangle opens the profile card.
5. **UTF-8 fix: names cut in the middle of a character.** Server, channel and friend names are copied into fixed-size buffers.
   A long name in Greek, Cyrillic, accented Latin, CJK or with emoji could be cut in the middle of a character, and the
   overlay then showed garbage or kept an old label. Now a character cut at the end is dropped, any other broken byte
   becomes `?`, and well-formed text in any script passes through unchanged.

### What is and is not verified for these five

- **Visually unverified.** The overlay is drawn by the PS5's system UI, and none of the new tabs, rows or labels has been
  looked at on the console: the six-tab strip, the dimmed offline avatars, text widths, and whether the console's system
  font has glyphs for CJK and emoji.
- **Proven only by tests on a PC:** the order does not change with who talks or with state updates; every channel is listed
  and opens and closes with the cursor kept; hidden-channel friends never carry the channel; the Friends order and actions
  produce the right commands; every label is well-formed UTF-8 whatever the core's buffers cut.
- **Not run end to end:** creating a DM and ringing from the Friends tab against Discord, joining from the Activity and
  Friends tabs on the console, the larger 32 KB feed read by the overlay on the console.
- **Not touched in ovl35:** video decoding (software and the hardware experiment), audio routing and the microphone path.
  None of their files changed, and `eboot.bin` (the app) is byte-identical to ovl34's. ovl35 changes the core
  (`dcord.elf`) and the overlay.

### About commit `24a8102`

The shipped binaries are built from `b09c978`. After the install, `24a8102` replaced one `snprintf("%s")` in `src/chat.c` with a
`memcpy` of the same NUL-terminated 24-byte channel id, because a sanitizer build on the PC refused the `snprintf` under
`-Werror=restrict`. It copies the same bytes. It is **not** in these binaries; the next build carries it. The PS5 core built
from `b09c978` compiled with no error under `-Werror`.

## Also in this build since ovl26 (ovl27 to ovl34, never published on their own)

- **Big calls** (ovl27): more than 12 people are shown as pages (L2 / R2), cameras first; at most 4 cameras are decoded at
  once and the rest take turns. Host tests with 20 and 40 people. [unverified on the console]
- **Safety fixes** (ovl28, ovl29): the overlay never keeps the controller, and only presses the panel handles keep its hold
  alive; a dead network is bounded instead of leaving Home doing nothing; the app ends with an ordered teardown instead of a
  frozen screen; the TV is unmuted on every abnormal end of the core. [unverified on the console]
- **Hardware video decode experiment** (ovl29 to ovl34), behind the prefs `video_hwdec` and `video_yuv_shader`, **both off by
  default**. With them off (the default), received video is decoded in software as in ovl26. A synthetic test stream was
  decoded in hardware on the console; it was never used in a real call. Leave them off.

## Features this fork adds (condensed)

V = seen working in the logs of an *earlier* build on the FW 13.60 console. U = unverified. E = experimental. The full list is in the
[README](https://github.com/ousset123465-create/dcord#what-this-fork-adds).

- **Overlay:** 13.60 support (V), switching voice channel in a game (V), controller focus with a checked fallback (V), switching server
  (U), voice panel (U), **new in ovl35:** stable call order, voice channel tree, Friend Activity, Friends tab, UTF-8 names (U),
  LIVE/CAM marks with "Watch in app" (U), Discord volume apart from the game (U), Input/Output lists (U), Video feeds switch (U),
  mute shortcut (U).
- **App:** Hub with servers in your order and folders, rail badges, call timer (U); person card with mute, 0 to 200 % volume and add
  friend (U); moderator actions (U); profile card and settings (U); friend requests as a section (U); inline pictures and full-screen
  view (U); chat videos (V, one clip); voice messages (U); date rows (U); more scripts (U); startup changes (U); update guard (V).
- **Video, receive only:** cameras (V at 256x144), other people's Go Live (V at 1280x704), Auto/720p/1080p (U), full-screen camera (U),
  big calls in pages (U), upright vertical video (U), camera and share told apart (U), Video feeds Off (U), video stops when the app
  is not in front (V). Decoding is software by default.
- **Voice:** DAVE recovery (U), media watchdog (U), call sound pacing (U), separate Output and Input with a USB headset (V),
  controller output (E), microphone test (U), plain device rows and Refresh (U), presence (U).
- **Go Live:** 720p30 on 13.60 (V once, E overall), `keep_pad` (U), keyframe requests kept (U), diagnostics (V),
  HEVC/HDR (E, not accepted by Discord).

Tested only on FW 13.60 (CFI-1215A). Everything not marked verified is untested and may not work on other firmware.

## Verified on the console

**ovl35 itself:** installed on the FW 13.60 console and read back, 257 files, 0 mismatches, version
`0.6.0-alpha.2-dev+gb09c978-ovl35`. **It has not been launched.** Nothing about its behaviour on the console is verified yet.

**Earlier builds of this fork, from that console's logs:**

| Seen | Build |
|---|---|
| Launches, connects to Discord (gateway READY), events flowing, no error lines | ovl26 |
| Core running and receiving Discord events | ovl21, ovl22, ovl24 |
| Hearing encrypted voice calls, one with 25 other people | ovl21 (25 people), ovl22, ovl24 |
| Call through a HyperX wireless USB headset: output and microphone at full rate, 0 transfer errors in the windows checked; voice packets sent | ovl24 |
| Call sound going on with the app off screen | ovl24 |
| Cameras received, decrypted and decoded at 256x144, 0 decode errors | ovl21 |
| A watched Go Live: 668 pictures decoded at 1280x704, 0 decode errors | ovl22 |
| One 8-second chat video played, 0 decode errors | ovl21 |
| Go Live encoder: about 18 minutes at 720p30, longest gap between frames 168 ms, clean stop | ovl21 or ovl22 (the capture helper has the same hash in ovl35) |
| Overlay loaded into the system UI | ovl21 |
| Two voice channel switches from the overlay, both `join ok` | overlay.log of 2026-12-01 |
| Overlay panel getting the controller, once by the first route and once by the fallback | overlay.log of 2026-12-02 |

## Unverified

- Everything new in ovl35 (above), and how it looks.
- Everything new in ovl27 to ovl34 on the console, except one synthetic hardware decode.
- The ovl26 crackle and keyframe fixes, DAVE recovery (ovl23) and the mlspp fix (ovl24) in real calls.
- Full-screen camera, microphone test, Refresh, device rows, voice messages, moderation, presence, per-person volume.
- Overlay server switching.
- `keep_pad`: that the controller stays connected during Go Live.
- Go Live at 1080p or 60 fps. Decoding watched streams at 1080p, and its load on the console.
- Bluetooth headsets, the AirPods microphone, other USB headsets.
- QR sign-in on this exact build.

## Known limitations

- **Restart needed:** a running Dcord keeps the old build until it is closed and opened again.
- **Go Live can fail at the start.** Seen once: the session after a good one ended after 10 s with
  `transport failure in sceAvcap2ReadVideo`. Not explained and not fixed. Restart the console and reload the payloads.
- **One hang on record with the same app:** a test launch of ovl34, whose `eboot.bin` is identical to this one, with the
  hardware-decode test prefs on, hung in the app's audio start-up. Not explained. Keep `video_hwdec` and `video_yuv_shader` off.
- **Glyphs:** the overlay uses the console's system font. Whether it draws CJK and emoji is not known; names are never garbled,
  but a character the font lacks may not show.
- **Friends list:** up to 100 friends; avatars are fetched for the first 24 rows.
- **Microphone gain:** the levels are not tuned. Quiet speech can stay under the gate. Use Settings, Voice: Microphone
  volume, sensitivity and Test microphone.
- **Audio buffers** (30, 60 and 80 ms) were tuned against a simulation and may need changing.
- **USB device choice:** the PS5 decides the console's audio device. Dcord can only take over a USB headset itself.
- HEVC/HDR Go Live is not something Discord accepts; keep H.264.
- The in-app updater is off. Install newer releases by hand.
- Known test failure on the build host: `game-audio-tsan-test` ("ThreadSanitizer: unexpected memory mapping" under WSL).
  68 of 69 host tests pass.

## Files and source

- `PPSA99072.zip` is the app and the only file most people need. The loose `.elf` files and `eboot.bin` are the same parts.
- `SHA256SUMS` covers every attached file, then every file inside the zip. To check everything:
  download all, `unzip PPSA99072.zip` in the same folder, `sha256sum -c SHA256SUMS`.
- `dcord-...-source.tar.gz`: the complete source of commit `b09c978`. `...-build-scripts.tar.gz`, `...-licences.tar.gz` and
  `SOURCE-INFO.txt` go with it.
- `third-party-sources.tar.gz`: the pinned sources of the fetched libraries, FFmpeg 7.1.1 included (H.264, HEVC and AAC
  decoders). `ps5-opengl-sdk-1.0.0.tar.gz`: the source of the SDK in `eboot.bin`.

## Licence

AGPL-3.0-or-later, as upstream. The core as built is AGPL-3.0-only, the app kit and overlay GPL-3.0-or-later, the capture
helper GPL-3.0-only. See `LICENSE`, `LICENCE-NOTICE.md` and `THIRD-PARTY.md`. No warranty.
