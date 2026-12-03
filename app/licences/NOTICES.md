# Licences and notices for this package

This folder ships inside the app package (`PPSA99072/licences/`). It maps every component compiled
into, or shipped with, the package to its licence text. The full list with versions and pins is in
`THIRD-PARTY.md` (copied next to this file); the app kit's own notices are in
`THIRD_PARTY_NOTICES.md`, and `third_party-README.md` lists local changes to vendored code.

Source code for every part we can provide is in the source release of this version (the git commit
named in `version.txt`), including the build scripts under `tools/build/`.

## Project code

| Component | Binary | Licence | Text |
|---|---|---|---|
| Dcord core (with chiaki-ng compiled in, so the core as built is AGPL-3.0-only) | `assets/dcord.elf`, `assets/ps5-discord.elf` | AGPL-3.0-or-later (core as built: AGPL-3.0-only) | `AGPL-3.0.txt`, `chiaki-ng-AGPL-3.0.txt` |
| TV / Controller audio helper | `assets/controller-audio.elf` | AGPL-3.0-or-later | `AGPL-3.0.txt` |
| App (ps5-homebrew-ui kit and Dcord screens) | `eboot.bin` | GPL-3.0-or-later (kit), AGPL-3.0-or-later (Dcord screens) | `GPL-3.0.txt`, `AGPL-3.0.txt` |
| In-game overlay, shellui-loader | `assets/dcord-overlay.elf`, `assets/dcord-overlay-restart.elf` | GPL-3.0-or-later | `GPL-3.0.txt`, `shellui-loader-GPL-3.0.txt` |
| Go Live capture helper (incl. Glint injector) | `assets/dcord-capture.elf` | GPL-3.0-only | `capture-GPL-3.0.txt` (also `assets/dcord-capture-LICENSE.txt`) |
| Runtime shim | `sce_module/libc.prx` | GPL-3.0-or-later | `GPL-3.0.txt` |
| Sound effects | `assets/audio/sfx/*` | GPL-3.0-or-later | `GPL-3.0.txt` |

## Libraries in the core

| Component | Licence | Text |
|---|---|---|
| chiaki-ng `lib/` | AGPL-3.0-only with OpenSSL exception | `chiaki-ng-AGPL-3.0.txt` |
| BlueV | GPL-3.0-or-later | `BlueV-LICENSE.txt` |
| libsbc | LGPL-2.1-or-later | `LGPL-2.1.txt` |
| FFmpeg 7.1.1 (libavcodec AAC, H.264 and HEVC decoders, libavutil) | LGPL-2.1-or-later | `FFmpeg-LGPL-2.1.txt`; configure line in `tools/ffmpeg/build.sh` of the source release |
| nanopb | zlib | `nanopb-zlib.txt` |
| Jerasure | BSD-3-Clause | `Jerasure-BSD-3-Clause.txt` |
| GF-Complete | BSD-3-Clause | `GF-Complete-BSD-3-Clause.txt` |
| libdave | MIT | `libdave-MIT.txt` |
| mlspp | BSD-2-Clause | `mlspp-BSD-2-Clause.txt` |
| OpenSSL 3.6.5 libcrypto | Apache-2.0 | `OpenSSL-Apache-2.0.txt` |
| nlohmann/json 3.11.3 | MIT | `nlohmann-json-MIT.txt` |
| Mbed TLS 3.6.4 (used under Apache-2.0) | Apache-2.0 OR GPL-2.0-or-later | `MbedTLS-Apache-2.0.txt`, `Apache-2.0.txt` |
| Opus 1.6.1 | BSD-3-Clause | `Opus-BSD-3-Clause.txt` |
| cJSON 1.7.18 | MIT | `cJSON-MIT.txt` |
| QR-Code-generator 1.8.0 | MIT | `qrcodegen-MIT.txt` |
| zlib 1.3.2 | zlib | `zlib.txt` |
| SQLite 3.50.4 | Public domain | none needed |
| Mozilla CA root store (curl extract `cacert-2026-10-20.pem`) | MPL-2.0 | `MPL-2.0.txt`; source form: https://curl.se/docs/caextract.html |
| LLVM libc++, libc++abi, libunwind (from the PS5 payload SDK) | Apache-2.0 WITH LLVM-exception | `Apache-2.0.txt` (the LLVM exception text itself is not included, see below) |
| PS5 payload SDK v0.42 (crt and stubs) | GPL-3.0-or-later per upstream | `GPL-3.0.txt` |

## Libraries in the app (`eboot.bin`)

| Component | Licence | Text |
|---|---|---|
| ps5-opengl SDK 1.0.0 (incl. Mesa parts and PSBC) | GPL-3.0-or-later per its `.mk` files; Mesa MIT; PSBC unknown | `GPL-3.0.txt`. The SDK archive ships no licence texts and no source (open item) |
| HarfBuzz 11.2.1 | MIT ("Old MIT") | `HarfBuzz-MIT.txt` |
| libwebp 1.4.0 | BSD-3-Clause | `libwebp-BSD-3-Clause.txt`, `libwebp-PATENTS.txt` |
| nlohmann/json 3.11.3 | MIT | `nlohmann-json-MIT.txt` |
| ThorVG 1.1.3 | MIT | `ThorVG-MIT.txt` |
| rapidjson (in ThorVG) | MIT | `rapidjson-MIT.txt` |
| stb | MIT or public domain | `stb-MIT-or-PublicDomain.txt` |
| Inigo Quilez 2D SDF functions | MIT | notice in `THIRD_PARTY_NOTICES.md` |
| zlib | zlib | `zlib.txt` |
| Twemoji 15.1.0 graphics (`assets/art/emoji.png`) | CC-BY-4.0 | Attribution: Twemoji graphics © Twitter, Inc. and other contributors, https://github.com/jdecked/twemoji, licensed under CC-BY 4.0, https://creativecommons.org/licenses/by/4.0/ |

## Fonts (`assets/fonts/`)

| Font | Licence | Text |
|---|---|---|
| Nunito Sans | SIL OFL 1.1 | `font-NunitoSans-LICENSE.txt` |
| DejaVu Sans, DejaVu Sans Mono | Bitstream Vera licence + public-domain changes | `font-DejaVu-LICENSE.txt` |
| Press Start 2P | SIL OFL 1.1 | `font-PressStart2P-LICENSE.txt` |
| Patrick Hand | SIL OFL 1.1 | `font-PatrickHand-LICENSE.txt` |
| Noto Sans | SIL OFL 1.1 | `font-NotoSans-LICENSE.txt` |
| Noto Emoji | SIL OFL 1.1 | `font-NotoEmoji-LICENSE.txt` |
| Noto Sans Math, Symbols, Symbols2, Hebrew, Arabic, Thai, Armenian, Georgian | SIL OFL 1.1 | `font-NotoSansExtra-LICENSE.txt` |
| Noto Sans Devanagari, Bengali, Tamil, Telugu, Kannada, Malayalam | SIL OFL 1.1 | `font-NotoSansIndic-LICENSE.txt` |
| Noto Sans CJK SC | SIL OFL 1.1 | `font-NotoSansCJK-LICENSE.txt` |

The same font licence files also sit next to the fonts in `assets/fonts/`.

## Other files

| File | Licence | Text |
|---|---|---|
| `firmware/rtl8761bu_fw.bin` | Realtek redistribution licence | `firmware/LICENCE.rtlwifi_firmware.txt` |

## Texts not included

- **CC-BY-4.0** full text (Twemoji): not present in the source tree; the attribution and licence link
  above satisfy the attribution requirement.
- **LLVM exception** text: not present in the source tree; it only waives obligations.
- **PS5 payload SDK** licence file: the SDK release does not ship one.
- **ps5-opengl SDK / PSBC** licence texts and source: not available (tracked separately).
