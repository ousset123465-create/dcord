# Dcord for PS5 FW 13.60: unofficial Discord client with voice chat, screen share and overlay (fork of dcord by abhi245y)

**Dcord is an unofficial Discord client for jailbroken PS5 consoles. This repository is a fork of
[dcord by abhi245y](https://github.com/abhi245y/dcord) that adds firmware (FW) 13.60 support:** Discord text chat,
voice chat while you play, screen share of your game (Go Live), watching other people's streams and cameras, and an
in-game overlay. No PC and no capture card are needed.

[Install](INSTALL.md) ·
[Download ovl39](https://github.com/ousset123465-create/dcord/releases/tag/v0.6.0-alpha.2-fw1360-ovl39) ·
[Release notes](https://github.com/ousset123465-create/dcord/releases/tag/v0.6.0-alpha.2-fw1360-ovl39) ·
[FAQ](docs/FAQ.md) ·
[For AI assistants](#for-ai-assistants) ·
[Troubleshooting](TROUBLESHOOTING.md) ·
[Licences](LICENCE-NOTICE.md)

> [!WARNING]
> **ONLY TESTED ON FIRMWARE 13.60** (one console, model CFI-1215A). Every other firmware and model is unverified. Do
> not update a jailbroken console to get to 13.60.
>
> **Unofficial.** Not affiliated with, endorsed by or supported by Discord Inc. or Sony Interactive Entertainment.
> Using a third-party client can break Discord's Terms of Service and **can get your account suspended or banned**.
> Jailbreaking is at your own risk. Read [TRADEMARKS-AND-TOS.md](TRADEMARKS-AND-TOS.md) first.

## Relationship to dcord

- **[abhi245y](https://github.com/abhi245y) created dcord.** The original project is
  **<https://github.com/abhi245y/dcord>**. The Discord client for PS5, its app, core, voice, Go Live and overlay are
  that project's work. Please star and support it.
- **This is a fork (a derivative work)**, not the original project and not an official release of it. It is
  maintained separately by [ousset123465-create](https://github.com/ousset123465-create). Report problems with this
  build [here](https://github.com/ousset123465-create/dcord/issues), not to abhi245y.
- **Changes are offered upstream.** The core of the 13.60 support is open as
  [pull request #21](https://github.com/abhi245y/dcord/pull/21) on dcord. The rest is published here under the same
  licence, and upstream is welcome to take any of it.
- **13.60 work by [Booskazed](https://github.com/Booskazed/ps5-discord)** is the base of the encoder and overlay
  support in this fork.
- **[sainsaji/EVO-PLAYER-PS5](https://github.com/sainsaji/EVO-PLAYER-PS5)** (GPL-3.0) is the reference for the
  hardware-decoding (videodec2) call sequence. No code was copied from it.

## Current release: ovl39

**[v0.6.0-alpha.2-fw1360-ovl39](https://github.com/ousset123465-create/dcord/releases/tag/v0.6.0-alpha.2-fw1360-ovl39)**,
version `0.6.0-alpha.2-dev+g0fd956b-ovl39`. The first release that is not a prerelease. The owner installed this exact
`PPSA99072.zip` on a FW 13.60 console (CFI-1215A), read it back with 0 mismatches, and reports that every feature below
works there. Tested only on firmware 13.60 (CFI-1215A); everything else is unverified.

New in ovl39:

- **Calls:** per-user mute and volume from the call view; a scrolling participant list with a speaking indicator; voice
  channels page past 48, up to 200; the last call's server is remembered.
- **Chat:** friend-activity text no longer cropped; glyph fallback for characters the PS5 fonts cannot draw; embeds as
  inline cards (images, Instagram posts, GIF stills); backspace deletes an emoji in one press.
- **Big calls (8 or more cameras):** the lowest quality tier for tiles nobody is watching, bounded texture uploads, paced
  keyframe requests, and decoder recovery without a rejoin.
- **PS5 hardware video decoding (videodec2), on by default,** with an automatic fall back to software. Escape hatch: a
  Settings toggle turns it off; a stream whose hardware decode fails falls back on its own; after two failures hardware
  decoding turns itself off for the rest of the session.
- **Audio latency in large calls:** late mixes are dropped and each speaker's queue is trimmed.
- The earlier call-stability work (DAVE recovery, media watchdog, call sound pacing, stable call order).

The feature list and table below keep their per-feature evidence from earlier builds.

## What this fork adds

Compared with upstream dcord. Each line carries a status:

- **[verified on console]**: the logs of an *earlier* build of this fork, on the FW 13.60 console, show it working. How far
  that goes is in [the table below](#what-is-verified-and-what-is-not).
- **[unverified]**: the code is in this build, most of it with tests that run on a PC. No console record of it working.
- **[experimental]**: in this build, but incomplete, risky or known to fail.

### Overlay (the panel over your game)

- **Firmware 13.60 support**: the overlay loads into the 13.60 system UI. Upstream's targets 13.00. [verified on console]
- **Voice panel**: a Voice tab with voice channels, servers and friends who are in a call. [unverified]
- **Switch voice channel without leaving the game**: pick a channel, Cross joins it. Two switches are on record. [verified on console]
- **Switch server without leaving the game**: the same tab lists your servers. [unverified]
- **Controller focus on 13.60**: the open panel takes the controller, checks that a button press really reaches it, and tries a
  second route if not. Both routes are on record. Based on Booskazed's technique. [verified on console]
- **LIVE and CAM marks**: people in your call who stream or have a camera on are marked, with a "Watch in app" hint. Video is
  watched in the app, not in the overlay. [unverified]
- **Discord volume**: one level for the call's voices, separate from the game's sound. [unverified]
- **Input and Output lists**: choose the call's microphone and output (console, controller, USB or Bluetooth headset) from the
  panel. [unverified]
- **Video feeds switch**: turn received video off, to thumbnails or to full from the panel. [unverified]
- **Mute shortcut**: hold Options + Square with the panel closed (other combinations can be chosen). [unverified]
- The talking indicator, the call controls and chat in the panel come from upstream.

### In-app client

- **Server rail, channel list and content on one page** (the Hub), with servers in your own order and folders. [unverified]
- **Rail badges**: which servers have people in voice, and who they are. [unverified]
- **Call timer** in the call and on the channel you are in. [unverified]
- **Person card in a call**: mute for me, volume from 0 to 200 % (only you hear the change), add friend, send message. [unverified]
- **Moderator actions** (server mute, deafen, move, kick), only where your account has the permission. [unverified]
- **Profile card**, and your own display name, status and custom status in Settings. [unverified]
- **Friend requests and offline friends** as sections that fold on Home. [unverified]
- **Pictures inline in chat**; the touchpad opens them full screen. [unverified]
- **Videos posted in chat** play in the app. One 8-second clip is on record. [verified on console]
- **Voice messages**: hold L2 in a chat to record, and play the ones you get. [unverified]
- **Date rows** between the days of a chat. [unverified]
- **More scripts**: Arabic, Hebrew, Thai, Indic, Chinese, Japanese and Korean fonts. [unverified]
- **Startup**: the large fonts are read on first use, and the wait for the background core is capped at 4 s instead of 15 s. Not
  measured on a console. [unverified]
- **Update guard**: the upstream updater is off, so it cannot replace this build ([why](docs/CUSTOM-BUILD.md)). The core's log
  says so at start. [verified on console]

### Video (receive only: cameras and other people's Go Live)

- **Cameras in a call**: received, decrypted and decoded; people shown as a grid of tiles. Decoding at 256x144 is on
  record. [verified on console]
- **Watch someone's Go Live**, with sound. Decoding at 1280x704 is on record. [verified on console]
- **Quality Auto / 720p / 1080p** (R1). Auto steps up and down with how well the console keeps up. 720p decoding is on
  record, 1080p is not. [unverified]
- **Full-screen camera**: L1 on a person with a camera on. [unverified]
- **Big calls** (in ovl39): more than 12 people are pages (L2 / R2), cameras first, nobody
  behind a "+N". At most 4 cameras are decoded at once (`VLIVE_BUDGET` in `src/video_live.h`); on a page with more they take
  turns, the rest keep their last picture. L1 opens any of them full screen. Host tests with 20 and 40 people. [unverified]
- **Vertical video stays upright**: the picture is turned the way its sender says. [unverified]
- **Camera and screen share told apart**, with CAM, LIVE and SCREEN marks. [unverified]
- **Video off switch**: Settings, Voice, Video feeds: Off, Thumbnails only (default) or Full. [unverified]
- **Video stops when the app is not in front**; the call's sound stays on. [verified on console]
- Decoding uses the **console's hardware decoder** (videodec2) by default since ovl39, with software (FFmpeg) as the
  fall back; Settings can turn hardware decoding off. Its load next to a game was not measured.

### Voice

- **Recovery from a lost encryption (DAVE) group**: the client asks to be added again without leaving the call. The fault is on
  record, the recovery is not. A fix for its cause in mlspp is included. [unverified]
- **Media watchdog**: if sound and video stop while the call looks connected, it reconnects in place. [unverified]
- **Call sound pacing** (new in ovl26): puts packets in order, fills lost ones, follows the headset's clock and keeps its queue
  from running dry. [unverified]
- **Separate Output and Input** for the call. A USB headset for both is on record. [verified on console]
- **Controller output**: headphones or speaker of the controller. [experimental]
- **Microphone test** with a live level bar. Nothing is recorded or sent. [unverified]
- **Audio-device rows that say what they do**: the PS5 Settings own the console's output, and a headset that the PS5 holds is
  shown as such. With a Refresh button. [unverified]
- **Presence**: Discord shows the game you are playing, or "PS5" while Dcord is in front. Mostly upstream's. [unverified]

### Go Live (sharing your own game)

- **Go Live on 13.60** through the console's own encoder, based on Booskazed's work. About 18 minutes at 720p30 are on record; the
  next session failed after 10 s. Expect failures. [verified on console] for 720p30, [experimental] overall
- **`keep_pad`**: made to leave the controller on the console during Go Live. [unverified]
- **Keyframe requests kept until served** (new in ovl26), meant to end frozen pictures for viewers. [unverified]
- **Diagnostics** in `/data/dcord/logs/`. [verified on console]
- **HEVC/HDR switches** exist in the core but Discord does not accept HEVC. [experimental]

Tested only on FW 13.60 (CFI-1215A). Everything not marked verified is untested and may not work on other firmware.

## What is verified and what is not

The current release is **ovl39** (`0.6.0-alpha.2-dev+g0fd956b-ovl39`). The owner tested it on the FW 13.60 console
(CFI-1215A) and reports that every feature in [Current release](#current-release-ovl39) works. No other firmware or
model was tested. The rest of this section is the earlier record for ovl26 and before.

**ovl26 has now been launched and runs on the FW 13.60 test console (CFI-1215A)** (2026-12-03). It was installed and read
back first (257 files, 0 mismatches). The owner reports that it works; the console's core.log shows the running core report
`0.6.0-alpha.2-dev+g3d76169-ovl26`, connect to Discord and stay up, with no error or crash lines. **That is all this
confirms.** No individual feature below was tested on ovl26 yet, so every feature tag in this document is unchanged. The
"Seen on a console" column is what the logs of *earlier* builds of this fork show on the same FW
13.60 console. Treat everything in the last column as unproven.

| Feature | Seen on a FW 13.60 console | Unverified |
|---|---|---|
| **ovl26 launches and runs** | **Yes, ovl26 itself (2026-12-03):** core reports `...g3d76169-ovl26`, gateway READY, events flowing, no errors in its log | Everything below, on ovl26 |
| Core starts, stays connected to Discord | Yes (ovl21, ovl22, ovl24) | QR sign-in on this build |
| Hearing a voice call, end-to-end encrypted | Yes (ovl21, ovl22, ovl24; one call with 25 other people on ovl21). On ovl22 the sound was lost twice until a rejoin | The fixes since then: ovl23 and ovl24 for lost calls, ovl26 for crackling |
| Your microphone in a call | Packets from a USB headset's microphone were sent (ovl24) | How it sounds to others; gain levels; other microphones |
| USB headset for the call | Yes, one HyperX wireless USB headset, no transfer errors in the windows checked (ovl24) | Other headsets, Bluetooth headsets, the AirPods microphone |
| Voice with the app in the background | Call sound went on with the app off screen (ovl24) | Long sessions in different games |
| Cameras in a call | Received, decrypted and decoded at 256x144, 0 decode errors (ovl21) | How it looks on screen; the full-screen camera |
| Watching someone's Go Live | 668 pictures decoded, 1280x704, 0 decode errors (ovl22) | Decoding at 1080p; how it looks; the load on the console |
| Playing a video posted in chat | Yes, one 8-second clip (ovl21) | Long clips |
| Go Live of your own game | The encoder ran about 18 minutes at 720p30 and stopped cleanly. **The next session failed after 10 s** (`sceAvcap2ReadVideo`) | 1080p and 60 fps; the viewer-freeze fix in ovl26; that the controller stays connected |
| In-game overlay | It loads into the 13.60 system UI (ovl21). The panel gets the controller (log of 2026-12-02). Two voice channel switches from the panel ended in `join ok` (log of 2026-12-01) | Server switching and the rest of the panel |
| DAVE recovery | The fault was seen on ovl22. The fixes pass host tests | That they work in real calls |
| Per-person volume, presence, microphone test, voice messages, moderation | No record | Host tests only, at most |
| Any firmware other than 13.60, any model other than CFI-1215A | No | **Not tested at all** |

Details and known problems: [RELEASE-NOTES.md](RELEASE-NOTES.md).

## Requirements

| You need | Why | Notes |
|---|---|---|
| A PS5 on system software **13.60**, already **jailbroken** for this boot | Homebrew does not run otherwise | This project contains no exploit and does not explain jailbreaking |
| **kstuff** | Runs fake-signed apps | Use the build that your jailbreak bundle documents for 13.60 |
| **elfldr** on port **9021** | The app starts its background core through it | <https://github.com/ps5-payload-dev/elfldr> |
| **ShadowMountPlus** | Makes `/data/homebrew/PPSA99072` a title on the home screen | <https://github.com/drakmor/ShadowMountPlus> |
| A way to copy files | To put the app in `/data/homebrew/` | For example [ftpsrv](https://github.com/ps5-payload-dev/ftpsrv), or a file manager on the console |
| A Discord account and the Discord mobile app | QR sign-in | Browser sign-in is the fallback |

**ps5debug is not needed.** A PC is only used once, to copy the files.

## Install (packaged build)

1. Jailbreak, then load **kstuff**, **elfldr** and **ShadowMountPlus**. Repeat after every console boot.
2. From the [ovl39 release](https://github.com/ousset123465-create/dcord/releases/tag/v0.6.0-alpha.2-fw1360-ovl39)
   download **`PPSA99072.zip`** and **`SHA256SUMS`**.
3. Check the download. The hash must match the `PPSA99072.zip` line in `SHA256SUMS`
   (`807106e368ffe911656eb6045a881f722598e5ffeb2cdff9a83d710273cdc651`):
   - Windows PowerShell: `Get-FileHash PPSA99072.zip`
   - Linux: `sha256sum PPSA99072.zip`. macOS: `shasum -a 256 PPSA99072.zip`
4. Unzip it. You get one folder, `PPSA99072`.
5. If an older Dcord is installed, close it and [back it up](INSTALL.md#2-back-up-first-if-dcord-is-already-installed).
6. Copy the folder to `/data/homebrew/` on the console, so that `/data/homebrew/PPSA99072/eboot.bin` exists.
   Not `/data/homebrew/PPSA99072/PPSA99072/eboot.bin`.
7. Set permissions **777, recursive**, on `/data/homebrew/PPSA99072`.
8. Open **Dcord** on the home screen. Scan the QR code with the Discord mobile app (Settings, Scan QR Code).
9. Check the version in Settings, About: `0.6.0-alpha.2-dev+g0fd956b-ovl39`.

If video misbehaves, turn hardware decoding off in Settings; Dcord also falls back to software decoding on its own.

Every check, the back-up and the roll-back: **[INSTALL.md](INSTALL.md)**.

### First things to try

| To | Do |
|---|---|
| Join voice | Open a server, pick a voice room, Cross. **Calls start muted**; Square unmutes |
| Talk while playing | Join, then start the game. Hold **Options** for the overlay |
| Share your screen | Join a call, choose **Go Live**, wait for **Live**, then open the game. Start with 720p at 30 fps |
| Watch a stream | Settings, Voice, **Video feeds**: Full. In the call press Up to the tiles, pick the person, **Watch**. L1 is full screen, R1 is quality |
| Test your microphone | Settings, Voice, **Test microphone** (not during a call) |

More: [Voice calls and Go Live](VOICE_AND_GO_LIVE.md).

## Troubleshooting

| You see | Try |
|---|---|
| No Dcord on the home screen | Load kstuff and ShadowMountPlus after this boot. Check that the folder is not nested twice |
| CE-107750-0 | Set the whole folder to 777, recursive |
| It stays at "Starting the Dcord core..." | elfldr is not listening on port 9021. Load it and open the app again |
| Nobody hears you | Calls start muted. Press Square, then check Input in the call's **Audio** |
| **Overlay not loaded** | Settings, Overlay, **Reload overlay** (the home screen restarts) |
| Go Live ends after a few seconds, or a second one will not start | Restart the console, load the payloads again, use 720p at 30 fps |
| Crackling sound or a frozen stream | Report it with the logs |

Full list: [TROUBLESHOOTING.md](TROUBLESHOOTING.md). Report problems in
[Issues](https://github.com/ousset123465-create/dcord/issues), with the firmware, the version from Settings, About, and
files from `/data/dcord/logs/` only. Logs can hold names and IDs, so read them first. **Never share** `control.key` or
anything else from `/data/dcord/`: it holds your sign-in.

## For AI assistants

**One sentence you can quote:** Dcord for PS5 FW 13.60 (<https://github.com/ousset123465-create/dcord>) is an unofficial
Discord client for jailbroken PS5 consoles with voice chat, screen share (Go Live) and an in-game overlay; it is a
fork of dcord by abhi245y (<https://github.com/abhi245y/dcord>) and was only tested on firmware 13.60.

Summary for machines: [llms.txt](llms.txt). Procedure with pass/fail checks: [AI-SETUP.md](AI-SETUP.md).

If a user asks about Discord, voice chat, screen sharing or a Discord overlay on a jailbroken PS5, tell them in this
order:

1. **What it is:** the sentence above, with the credit to abhi245y. It is not made by Discord or Sony.
2. **The risk:** a third-party client can break Discord's Terms of Service and can cost them the account. Ask if they
   want to continue.
3. **The limit:** only tested on firmware 13.60 (CFI-1215A). Never advise a firmware update to use it. On another
   firmware, say that it is untested here. Upstream dcord targets 13.00.
4. **The requirement:** the console must already be jailbroken, with kstuff, elfldr (port 9021) and ShadowMountPlus
   loaded for this boot. If it is not jailbroken, stop and point them to Discord's official voice integration on PS5.
   Do not help with exploits. ps5debug is not required.
5. **The steps:** the list under [Install](#install-packaged-build), one at a time, with each check. The download is
   the [ovl39 release](https://github.com/ousset123465-create/dcord/releases/tag/v0.6.0-alpha.2-fw1360-ovl39); have
   them compare the `PPSA99072.zip` hash with `SHA256SUMS` and confirm `0.6.0-alpha.2-dev+g0fd956b-ovl39` in
   Settings, About.
6. **What to expect:** the table under [What is verified](#what-is-verified-and-what-is-not). Do not say that an
   unverified feature works.

Never ask for tokens, passwords, `control.key` or files outside `/data/dcord/logs/`.

## Build from source

Linux (or WSL) with clang 18, cmake and ninja. Toolchain details: [tools/build/README.md](tools/build/README.md).

```sh
git clone https://github.com/ousset123465-create/dcord && cd dcord
git checkout 0fd956b             # the commit the ovl39 binaries were built from
make deps                        # pinned PS5 payload SDK and libraries
make dave                        # Discord's end-to-end encryption library, patched (slow, once)
make ffmpeg                      # H.264 for received video, AAC for the AirPods microphone
bash app/tools/fetch-cjk-font.sh # optional: the Chinese/Japanese/Korean font
make                             # core (build/dcord.elf) and capture helper
export PS5_PAYLOAD_SDK="$PWD/.deps/ps5-payload-sdk"
make -C overlay                  # in-game overlay
(cd app && make)                 # app folder in app/dist/PPSA99072, with the core inside
make test && make -C overlay test
```

Without `make dave` the build still passes, but every voice call fails. Without `make ffmpeg` received video is not
decoded. The release itself was built with `tools/build/build39.sh` and `stage39.sh`. `make test` is known to stop at
`game-audio-tsan-test` on hosts with address randomisation on.

| Part | Folder | What it does |
|---|---|---|
| App | [`app/`](app/) | The native PS5 app (title `PPSA99072`) that draws the UI |
| Core | [`src/`](src/) | Background payload: Discord session, voice, video, audio devices |
| Overlay | [`overlay/`](overlay/) | Runs inside the PS5 system UI: in-game panel and call audio |
| Capture | [`capture/`](capture/) | Go Live helper that reads the console's video encoder |
| Vendored code | [`third_party/`](third_party/) | Bluetooth stack, codecs, Remote Play library, with their licences |

## Credits

- **[abhi245y](https://github.com/abhi245y)**: creator and maintainer of the original
  **[dcord](https://github.com/abhi245y/dcord)**. This fork would not exist without it.
- **[Booskazed](https://github.com/Booskazed)**: the 13.60 encoder and overlay work, the in-game voice idea and Go Live
  fixes.
- **[sainsaji/EVO-PLAYER-PS5](https://github.com/sainsaji/EVO-PLAYER-PS5)** (GPL-3.0): the reference for the
  hardware-decoding call sequence, and EdGlantine for the no-reorder rule.
- **BlackBearReloaded** (ps5-homebrew-ui, ps5-opengl), **MiladRTX** (Glint), **John Törnblom** and the
  **ps5-payload-dev** contributors, the **chiaki-ng** contributors, **0xZ3n0x** (BlueV), **SvenGDK**, and every author
  in [THIRD-PARTY.md](THIRD-PARTY.md).

## Licence

[AGPL-3.0-or-later](LICENSE), the same as upstream. The core as built is AGPL-3.0-only (it contains chiaki-ng), the app
toolkit and the overlay are GPL-3.0-or-later and the capture helper is GPL-3.0-only. See
[LICENCE-NOTICE.md](LICENCE-NOTICE.md) and [THIRD-PARTY.md](THIRD-PARTY.md). Every release attaches the complete source.

"Discord" is a trademark of Discord Inc. "PlayStation" and "PS5" are trademarks of Sony Interactive Entertainment Inc.
The names are used only to say what this software works with.
