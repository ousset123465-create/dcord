# Dcord for PS5 FW 13.60 (ovl26): unofficial Discord client with voice chat, screen share and overlay

**ONLY TESTED ON FIRMWARE 13.60** (one console, model CFI-1215A). No other firmware or model was tested. Do not update a
jailbroken console to use this.

Dcord is an unofficial Discord client for jailbroken PS5 consoles. This is a **fork of
[dcord by abhi245y](https://github.com/abhi245y/dcord)**, who created the client. The 13.60 work builds on
[Booskazed](https://github.com/Booskazed/ps5-discord)'s.

| | |
|---|---|
| Version | `0.6.0-alpha.2-dev+g3d76169-ovl26` (`BUILD_ID=20261202-ovl26`, `CUSTOM=1`) |
| Tag | `v0.6.0-alpha.2-fw1360-ovl26` (prerelease) |
| Binaries built from | commit `3d76169f`, a clean tree. The tag is a later commit that changes documentation and notices only |
| Status | Alpha. Published as a prerelease before it had been launched; since launched and running on FW 13.60 (CFI-1215A) on 2026-12-03. Individual features still unverified on this build |

**Risk:** a third-party client can break Discord's Terms of Service, and Discord can suspend or ban the account.
Not affiliated with or endorsed by Discord Inc. or Sony Interactive Entertainment. See `TRADEMARKS-AND-TOS.md`.

## Install

1. The PS5 must already be jailbroken, with **kstuff**, **elfldr** (port 9021) and **ShadowMountPlus** loaded for this boot.
   ps5debug is not needed.
2. Download `PPSA99072.zip` and `SHA256SUMS` and compare the hash. Back up an older install.
3. Unzip. Copy the `PPSA99072` folder to `/data/homebrew/` and set it to 777, recursive.
4. Open Dcord and scan the QR code with the Discord mobile app.

Full steps: `INSTALL.md`. With an AI assistant: `AI-SETUP.md`.

## New since ovl17, the last bundle (which was never published)

- Watching: cameras in calls, other people's Go Live (Auto / 720p / 1080p), full-screen camera, videos and pictures in chat.
- Calls: tile grid, separate output and input device, microphone test, audio-device Refresh, voice messages.
- Recovery when a call's media dies or the DAVE (end-to-end encryption) group is lost, and a fix in mlspp for the cause
  ([cisco/mlspp#473](https://github.com/cisco/mlspp/pull/473), applied as a local patch).
- **ovl26:** lost voice packets are filled and the headset queue is kept from running dry (crackling, cut-outs). A viewer's
  keyframe request is kept until it is served (frozen Go Live).
- Friend requests, profile settings, moderation actions, faster Hub.

## Features this fork adds (condensed)

V = seen working in the logs of an *earlier* build on the FW 13.60 console. U = unverified. E = experimental. The full list is in the
[README](https://github.com/ousset123465-create/dcord#what-this-fork-adds).

- **Overlay:** 13.60 support (V), switching voice channel in a game (V), controller focus with a checked fallback (V), switching server
  (U), voice panel with friends in calls (U), LIVE/CAM marks with "Watch in app" (U), Discord volume apart from the game (U),
  Input/Output lists (U), Video feeds switch (U), mute shortcut (U).
- **App:** Hub with servers in your order and folders, rail badges, call timer (U); person card with mute, 0 to 200 % volume and add
  friend (U); moderator actions (U); profile card and settings (U); friend requests as a section (U); inline pictures and full-screen
  view (U); chat videos (V, one clip); voice messages (U); date rows (U); more scripts (U); startup changes (U); update guard (V).
- **Video, receive only:** cameras (V at 256x144), other people's Go Live (V at 1280x704), Auto/720p/1080p (U), full-screen camera (U),
  upright vertical video (U), camera and share told apart (U), Video feeds Off (U), video stops when the app is not in front (V).
  Decoding is software, not the console's decoder.
- **Voice:** DAVE recovery (U), media watchdog (U), call sound pacing, new in ovl26 (U), separate Output and Input with a USB headset
  (V), controller output (E), microphone test (U), plain device rows and Refresh (U), presence (U).
- **Go Live:** 720p30 on 13.60 (V once, E overall), `keep_pad` (U), keyframe requests kept, new in ovl26 (U), diagnostics (V),
  HEVC/HDR (E, not accepted by Discord).

Tested only on FW 13.60 (CFI-1215A). Everything not marked verified is untested and may not work on other firmware.

## Verified on the console

**ovl26 itself:** installed on the FW 13.60 console and read back, 257 files, 0 mismatches. **It was not launched before
this release. Update 2026-12-03: it has since been launched and runs on FW 13.60 (CFI-1215A).** The owner reports that it works,
and the console's core.log shows the core reporting `0.6.0-alpha.2-dev+g3d76169-ovl26`, connecting to Discord (gateway READY)
and receiving events with no error or crash lines. **That is the only thing verified about ovl26's behaviour.** The owner has not
yet reported testing individual features on this build, so every feature tag is unchanged and the rows below are still earlier-build evidence.

**Earlier builds of this fork, from that console's logs:**

| Seen | Build |
|---|---|
| Core running and receiving Discord events | ovl21, ovl22, ovl24 |
| Hearing encrypted voice calls, one with 25 other people | ovl21 (25 people), ovl22, ovl24 |
| Call through a HyperX wireless USB headset: output and microphone at full rate, 0 transfer errors in the windows checked; voice packets sent | ovl24 |
| Call sound going on with the app off screen | ovl24 |
| Cameras received, decrypted and decoded at 256x144, 0 decode errors | ovl21 |
| A watched Go Live: 668 pictures decoded at 1280x704, 0 decode errors | ovl22 |
| One 8-second chat video played, 0 decode errors | ovl21 |
| Go Live encoder: about 18 minutes at 720p30, longest gap between frames 168 ms, clean stop | ovl21 or ovl22 (the capture helper has the same hash in ovl26) |
| Overlay loaded into the system UI | ovl21 |
| Two voice channel switches from the overlay, both `join ok` | overlay.log of 2026-12-01 |
| Overlay panel getting the controller, once by the first route and once by the fallback | overlay.log of 2026-12-02 |

## Unverified

- Everything new in ovl26: the crackle and keyframe fixes pass host tests only. That they are the cause of what was heard
  and seen on the console is not proven.
- DAVE recovery (ovl23) and the mlspp fix (ovl24) in real calls.
- Full-screen camera, microphone test, Refresh, device rows, voice messages, moderation, presence, per-person volume.
- Overlay server switching and the rest of the panel's lists.
- `keep_pad`: that the controller stays connected during Go Live.
- Go Live at 1080p or 60 fps. Decoding watched streams at 1080p, and its load on the console.
- Bluetooth headsets, the AirPods microphone, other USB headsets.
- QR sign-in on this exact build.

## Known limitations

- **Go Live can fail at the start.** Seen once: the session after a good one ended after 10 s with
  `transport failure in sceAvcap2ReadVideo`. Not explained and not fixed. Restart the console and reload the payloads.
- **Microphone gain:** the levels are not tuned. Quiet speech can stay under the gate. Use Settings, Voice: Microphone
  volume, sensitivity and Test microphone. The test reads the console's default microphone, not a headset that Dcord drives
  itself.
- **Keyframes under congestion:** more keyframes can be asked for than before (at most one per 500 ms on request). On a
  congested link that could add load.
- **Audio buffers** (30, 60 and 80 ms) were tuned against a simulation and may need changing.
- **USB device choice:** the PS5 decides the console's audio device. Dcord can only take over a USB headset itself.
- HEVC/HDR Go Live is not something Discord accepts; keep H.264.
- The in-app updater is off. Install newer releases by hand.
- Known test failures on the build host: `game-audio-tsan-test` with address randomisation on (passes 5 of 5 with it off),
  and `src/broadcast.c:104` under `-Werror`. 60 of 61 host tests pass.

## Files and source

- `PPSA99072.zip` is the app and the only file most people need. The loose `.elf` files and `eboot.bin` are the same parts.
- `SHA256SUMS` covers every attached file, then every file inside the zip. To check everything:
  download all, `unzip PPSA99072.zip` in the same folder, `sha256sum -c SHA256SUMS`.
- `dcord-...-source.tar.gz`: the complete source of commit `3d76169`. `...-build-scripts.tar.gz`, `...-licences.tar.gz` and
  `SOURCE-INFO.txt` go with it.
- `third-party-sources.tar.gz`: the pinned sources of the fetched libraries, **FFmpeg 7.1.1 included** (it is linked into
  this build for H.264 and AAC). `ps5-opengl-sdk-1.0.0.tar.gz`: the source of the SDK in `eboot.bin`.
- **Correction:** the notices packed inside the zip call FFmpeg "AAC decoder only". The core holds its AAC, H.264 and HEVC
  decoders, all LGPL-2.1-or-later, the same licence text. `THIRD-PARTY.md` next to the zip is right.
- Two documents inside the zip (`licences/LICENCE-NOTICE.md`, `licences/THIRD-PARTY.md`) are older than the attached ones.

## Licence

AGPL-3.0-or-later, as upstream. The core as built is AGPL-3.0-only, the app kit and overlay GPL-3.0-or-later, the capture
helper GPL-3.0-only. See `LICENSE`, `LICENCE-NOTICE.md` and `THIRD-PARTY.md`. No warranty.
