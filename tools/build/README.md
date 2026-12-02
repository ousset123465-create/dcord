# Release build scripts (ovl14)

These are the scripts that built and staged the `20261130-ovl14` install set. They are kept in the
tree so the source is complete: GPLv3 "Corresponding Source" includes the scripts used to control
compilation and installation. Personal paths were replaced by environment variables.

| File | Purpose |
|---|---|
| `build22.sh`, `stage22.sh` | ovl22: the ovl21 pair with the build id moved to `ovl22` (`GIT_COMMIT=<short HEAD>-ovl22`), the core size, mapped memory and eboot size against ovl21, voice-wants, focus-audio, call-layout and video-watch in `newtests`, and a `negctl` step (`negctl22.sh`: the ovl21 op 15 code must fail voice-wants-test). |
| `build21.sh`, `stage21.sh` | ovl21: the ovl20 pair with the build id moved to `ovl21` (`GIT_COMMIT=<short HEAD>-ovl21`), the core size and mapped memory against ovl20, a `dupcheck` step (`video_file.c` is compiled into `stream.c`), a `newtests` step (hub-perf, stream-watch, stream-receive, video-orient, video-file, chat-video-dates) and `.mp4` in the packaged-asset check. |
| `console/install21.py`, `console/readback21.py` | As the ovl20 pair; backup goes to `/data/PPSA99072.bak-pre-ovl21`. |
| `build20.sh`, `stage20.sh` | ovl20: the ovl19 pair with the build id moved to `ovl20` (`GIT_COMMIT=<short HEAD>-ovl20`), the core size and mapped memory against ovl19, and an `avsplit` step (`dave-av-split-test`: 12 speakers and 4 cameras against real libdave, with its output). |
| `console/install20.py`, `console/readback20.py` | As the ovl19 pair; backup goes to `/data/PPSA99072.bak-pre-ovl20`. |
| `build19.sh`, `stage19.sh` | ovl19: the ovl18 pair with the build id moved to `ovl19` (`GIT_COMMIT=<short HEAD>-ovl19`), the core size against ovl18, `audio_route.o` and the objects that include the header-only `video_policy.h` in the path check, and `focus-route-test` in `otest`. The `ffmpeg` step is optional (the ovl18 prefix-mapped FFmpeg install is reused). |
| `console/install19.py`, `console/readback19.py` | As the ovl18 pair; backup goes to `/data/PPSA99072.bak-pre-ovl19`. |
| `build17.sh`, `stage17.sh` | ovl17 release build and staging: the ovl16 pair with the build id moved to `ovl17` (`GIT_COMMIT=<short HEAD>-ovl17`); same steps, guards and capture pin. ovl17 is the first build whose docs name the fork URL. |
| `console/install17.py`, `console/readback17.py` | As the ovl16 pair; backup goes to `/data/PPSA99072.bak-pre-ovl17`. |
| `build18.sh`, `stage18.sh` | ovl18: the ovl17 pair plus an `ffmpeg` step (FFmpeg 7.1.1 aac+h264+hevc for the PS5 core and the host `video-decode-test`, prefix-mapped), a link check that the core has FFmpeg and no undefined symbol, the core size against ovl17, the new core objects in the path check, and a `vdec` step (`video-decode-test` on the committed vectors). `GIT_COMMIT=<short HEAD>-ovl18`. |
| `console/install18.py`, `console/readback18.py` | As the ovl17 pair; backup goes to `/data/PPSA99072.bak-pre-ovl18`. |
| `build16.sh` | ovl16 release build: as `build15.sh`, plus a `capture` step that rebuilds `dcord-capture.elf` from source with the prefix map and fails unless it matches the path-free pin and holds no `/home/` string; `pathcheck` now fails on the capture helper too. `GIT_COMMIT=<short HEAD>-ovl16` comes from the caller; the `dave` step is optional (ovl15 libraries reused). |
| `stage16.sh` | As `stage15.sh` for ovl16; also stages the loose `dcord-capture.elf`, checks the capture pin and `/home/` absence, and path-checks the helper like every other binary. |
| `console/install16.py`, `console/readback16.py` | As the ovl15 pair; backup goes to `/data/PPSA99072.bak-pre-ovl16`; read-back also compares the installed capture helper with its pin. |
| `build15.sh` | ovl15 release build (from `0818400`): as `build14.sh`, plus a `dave` step that rebuilds OpenSSL, mlspp and libdave for the PS5 with the prefix maps, a full `overlay/build` and core object clean, and a `pathcheck` step that fails if a shipped binary names the build machine. `GIT_COMMIT=0818400-ovl15`. |
| `stage15.sh` | As `stage14.sh` for ovl15, plus guards for the 42 files in `licences/` (folder and zip), `tests/` exclusion and build-path strings. |
| `console/install15.py`, `console/readback15.py` | As the ovl14 pair; backup goes to `/data/PPSA99072.bak-pre-ovl15`. |
| `build14.sh` | Syncs this checkout into a Linux-side mirror, then builds overlay, core, controller worker and app, and runs the host tests. One `GIT_COMMIT` for every part. |
| `stage14.sh` | Copies the built artefacts into `$DCORD_OUT/install-set/`, writes `SHA256SUMS-install-set.txt`, and checks version, capture-helper hash, `BUILD-ID` and that no test assets were packaged. |
| `run-host-tests.sh` | Runs each line of the Makefile `test` recipe on its own. |
| `tsan-dave.sh` | Repeats the ThreadSanitizer audio test and runs the DAVE test. |
| `prove-core.sh` | Shows the compile command, dependencies and symbols for the video code in the console core object. |
| `bytetests/` | Extra byte-level tests for the video prefs (built against the host core objects in the mirror). |
| `console/install14.py`, `console/readback14.py` | Maintainer-only: copy the install set to a console and read the hashes back. They need a private file-server client (`fsc2.py`, set `DCORD_INSTALLER_DIR`) that is not part of this repository. End users install with `INSTALL.md` instead. |

## Usage

Run inside WSL or Linux (not Git Bash):

```sh
make deps                                   # fetches the payload SDK and third-party sources into .deps/
DCORD_OUT=<OUTPUT-DIR> bash tools/build/build14.sh all
DCORD_OUT=<OUTPUT-DIR> bash tools/build/stage14.sh
```

Variables: `DCORD_SRC` (this checkout, default: two levels above the script), `DCORD_OUT`
(logs and install set, required), `DCORD_MIRROR` (Linux-side build directory, default
`$HOME/dcord-build/dcord-develop`). `GIT_COMMIT` is set inside `build14.sh`; change it to the commit
you build from.

`$HOME/dcord-build/shim` is a directory of symlinks to the LLVM 18 tools (`clang`, `clang++`,
`clang-cpp`, `ld.lld`, `llvm-ar`, `llvm-config`, `llvm-nm`, `llvm-objcopy`, `llvm-ranlib`,
`llvm-strip` -> `/usr/lib/llvm-18/bin/`), put first on `PATH`.

## Toolchain used for ovl14

Recorded on the build host on 2026-11-30:

- Ubuntu 24.04.5 LTS (WSL)
- Ubuntu clang 18.1.3 (1ubuntu1)
- cmake 3.28.3, ninja 1.11.1
- ps5-payload-sdk v0.42 (fetched by `tools/deps.sh`)
- ps5-opengl SDK 1.0.0 (fetched by `app/tools/fetch-opengl-sdk.sh`)

Note: the ovl14 binaries were built from commit `e1a211c` plus the then-uncommitted changes that
are now committed on this branch. A release must be rebuilt from a clean commit with `GIT_COMMIT`
set to that commit.

## Build paths (from ovl15)

Every compile that produces a shipped binary maps the checkout to `/build`, so `__FILE__`,
assert strings and debug info carry no build-machine path:

- `Makefile`: `PREFIX_MAP := -ffile-prefix-map=$(CURDIR)=/build` in `PS5_CFLAGS` and `PS5_CXXFLAGS` (core).
- `overlay/Makefile`: `-ffile-prefix-map=$(abspath ..)=/build` in `FLAGS` and in the `pt.o`, `loader.o`,
  `blob.o` rules (overlay ELFs and the embedded worker; they carry DWARF).
- `tools/vpad-probe/Makefile`: the same map in every PS5 compile (controller-audio.elf).
- `tools/ffmpeg/build.sh`: `-ffile-prefix-map=<out>=/build/ffmpeg` and `<sdk>=/build/ps5-payload-sdk` through
  `--extra-cflags` (libavcodec/libavutil for the core; `av_assert` names its header otherwise).
- `app/tools/build.sh` (app sources, `app_crt`, `app_cpp_runtime`) and `app/tools/build-deps.sh` (HarfBuzz, libwebp).
- `tools/dave/build.sh`: `-ffile-prefix-map=<out>=/build/dave` and `<sdk>=/build/ps5-payload-sdk` in
  `CMAKE_C_FLAGS`/`CMAKE_CXX_FLAGS` (libdave, mlspp) and OpenSSL's Configure. OpenSSL's built-in
  `OPENSSLDIR`, `ENGINESDIR` and `MODULESDIR` come from `--prefix`, which a prefix map cannot change, so OpenSSL is
  configured for `/build/dave/<target>` and installed through `DESTDIR` into the real install directory.

Not rebuilt here: the prebuilt ps5-opengl SDK archive linked into `eboot.bin` carries its own CI paths
(`/home/runner/work/ps5-opengl/...`, upstream's GitHub Actions runner, not this machine).

## Capture helper pin (from ovl16)

`capture/Makefile` applies the same map (`-ffile-prefix-map=$(abspath ..)=/build`), and `make capture` (run by
`app/tools/build.sh` and by the `capture` step of `build16.sh`) produces `dcord-capture.elf` with sha256
`420ef40f718044c05ca73def9c1aa2dce9c7471ce48d8394ce8b37020e212670` (288936 bytes, no `/home/` string).
The stage scripts check this hash and fail if the helper holds any `/home/` string. The earlier pin
(shipped up to ovl15) carried two of the owner's build paths in its debug info
and is retired.
