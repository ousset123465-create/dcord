# Licence notice

This is a fork of [Dcord](https://github.com/abhi245y/dcord) by **abhi245y**. It is free software. You
may use, study, share and change it under the licences below. It comes with **no warranty**.

> **Correction to a common assumption:** this project is **not** GPL-3.0-or-later as a whole. The
> top-level licence is the **GNU Affero GPL v3 (AGPL-3.0-or-later)**, as it is upstream. Some parts are
> GPL-3.0-or-later, one part is GPL-3.0-only, and the core as built is AGPL-3.0-only.

## Which licence covers what

| Part | Licence | Licence text |
|---|---|---|
| Dcord's own code (core `src/`, app `app/src/discord`, `app/src/screens`, tests, tools) including this fork's changes | **AGPL-3.0-or-later** | [`LICENSE`](LICENSE) |
| The core binary `dcord.elf` **as built** | **AGPL-3.0-only**, because it links chiaki-ng (AGPL-3.0-only with an OpenSSL exception) | [`LICENSE`](LICENSE), [`third_party/chiaki-ng/LICENSE`](third_party/chiaki-ng/LICENSE) |
| App toolkit (ps5-homebrew-ui by BlackBearReloaded), app runtime shim `libc.prx` | GPL-3.0-or-later | [`app/LICENSE.GPL-3.0`](app/LICENSE.GPL-3.0) |
| The app binary `eboot.bin` as a whole | AGPL-3.0-or-later (GPLv3/AGPLv3 section 13 lets GPLv3 parts be combined with AGPL parts; each file keeps its own licence) | [`app/LICENSE`](app/LICENSE) |
| In-game overlay (`overlay/`) and its shellui-loader | GPL-3.0-or-later | [`overlay/LICENSE`](overlay/LICENSE), [`overlay/vendor/shellui-loader/COPYING`](overlay/vendor/shellui-loader/COPYING) |
| Go Live capture helper (`capture/`, including `capture/src/helper.c` and the Glint-derived `inject.[ch]`) | **GPL-3.0-only** | [`capture/LICENSE`](capture/LICENSE), shipped in the app as `assets/dcord-capture-LICENSE.txt` |
| BlueV Bluetooth stack | GPL-3.0-or-later | `third_party/bluev/LICENSE` |
| libsbc, FFmpeg (AAC, H.264 and HEVC decoders) | LGPL-2.1-or-later | `third_party/bluev/third_party/sbc/COPYING.LIB`; FFmpeg's own `COPYING.LGPLv2.1` |
| Mbed TLS, OpenSSL, LLVM runtime | Apache-2.0 (LLVM: with LLVM-exception) | upstream `LICENSE` files |
| cJSON, QR-Code-generator, nlohmann/json, HarfBuzz, ThorVG, rapidjson, libdave, `src/capture_proto.h`, Mesa parts | MIT | upstream `LICENSE` files |
| Opus, Jerasure, GF-Complete, libwebp, mlspp | BSD (2- or 3-clause) | upstream `LICENSE`/`COPYING` files |
| zlib, nanopb | zlib licence | upstream files |
| SQLite, stb | Public domain (stb: or MIT) | – |
| Fonts | SIL OFL 1.1; Bitstream Vera (DejaVu) | shipped in `assets/fonts/*LICENSE*` |
| Twemoji graphics | CC-BY-4.0 | see [`THIRD-PARTY.md`](THIRD-PARTY.md) |
| Realtek BT firmware | Realtek redistribution licence | shipped in `firmware/LICENCE.rtlwifi_firmware.txt` |

The full component list, with versions, pins and links, is in [`THIRD-PARTY.md`](THIRD-PARTY.md).

### Why the GPL-3.0-only helper is a separate program

`dcord-capture.elf` is GPL-3.0-only and the core is AGPL-3.0-only. Those two licences can be combined
under section 13, but upstream keeps the helper as a **separate process** that talks to the core over a
loopback socket. The two are an aggregate of separate programs, each under its own licence.

## Source code for the binaries (written offer)

Every binary in a release of this fork is built from this repository at the **commit named in the
release** (the version string reads `<version>-dev+g<commit>-<build id>`, and `assets/BUILD-ID` names the
build). For each release we publish, next to the binaries:

1. the complete source for that commit (`dcord-<version>-source.tar.gz`, a `git archive` of the commit,
   with a `-source-manifest.txt` listing every file), including our local changes and the generated files
   the build needs (for example `third_party/chiaki-ng/gen/takion.pb.*`);
2. the build scripts (`Makefile`s, `tools/deps.sh`, `tools/dave/build.sh`, `tools/ffmpeg/build.sh`,
   `app/tools/*.sh`, and the wrapper script used for that release, also as `-build-scripts.tar.gz`) and the
   exact toolchain versions;
3. the source archives of every third-party library the build fetches (each pinned by SHA-256), as
   `third-party-sources.tar.gz`, so the source stays available even if an upstream disappears; and the
   unmodified ps5-opengl SDK 1.0.0 archive (with its `sources/`) that `eboot.bin` links.

Where to get it: the release page of your version under
<https://github.com/ousset123465-create/dcord/releases> (the release names the commit; `SOURCE-INFO.txt`
lists every source asset).

If you received a binary of this fork without that source, you may ask for it for **three years** after
you received the binary, and for as long as we offer spare parts or support for that version, at no
charge beyond the cost of physically performing the transfer, by opening an issue at
<https://github.com/ousset123465-create/dcord/issues>. This offer is valid for anyone in possession of the
binary.

Because the core and the app are under the AGPL: if you modify them and let other people interact with
your modified version over a network, you must offer them the source too (AGPLv3 section 13). Dcord is
a client that runs on your own console, so for ordinary use this changes nothing.

## Credits

- **abhi245y** — author and maintainer of [Dcord](https://github.com/abhi245y/dcord), on which this fork
  is entirely based. All upstream copyright notices are kept.
- **Booskazed** — the firmware 13.60 gate approach for the overlay and audio-out path (ported from the
  `lab/audio-out-probe` work), the 13.60 encoder open/start/stop fixes in the capture helper, the in-game
  voice idea (#11), Go Live fixes and the sentence-start fix (#9, #10), and community testing.
  See [github.com/Booskazed/ps5-discord](https://github.com/Booskazed/ps5-discord).
- **BlackBearReloaded** — ps5-homebrew-ui, ps5-native-app-boilerplate, ps5-opengl, sound effects.
- **MiladRTX** — Glint, the base of the capture helper's injector.
- **John Törnblom** and the **ps5-payload-dev** contributors — the payload SDK, elfldr, shsrv.
- **streetpea** and the chiaki-ng contributors; **0xZ3n0x** (BlueV); **SvenGDK** (SharpProspero); and
  every library author listed in `THIRD-PARTY.md`.

### What this fork adds

On top of upstream `develop`, this fork adds: firmware 13.60 support for the overlay and Go Live gates,
`keep_pad` (Go Live without taking the controller), Go Live codec/HDR settings and broadcast diagnostics,
an overlay panel for channels and servers, a tablet-style hub UI, per-user volume, guild folders,
Unicode/CJK text rendering, a custom-build marker that disables the upstream updater, receiving and
watching video, voice messages, and recovery of calls that lose their media or encryption group. These changes are AGPL-3.0-or-later (core and app),
GPL-3.0-or-later (overlay) or GPL-3.0-only (capture), matching the file they are in. Modified files are
listed in the git history of this branch.

## No warranty

THERE IS NO WARRANTY FOR THE PROGRAM, TO THE EXTENT PERMITTED BY APPLICABLE LAW (GPLv3/AGPLv3 sections 15
and 16). See also [`TRADEMARKS-AND-TOS.md`](TRADEMARKS-AND-TOS.md).
