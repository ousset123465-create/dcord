# Release build scripts (ovl14)

These are the scripts that built and staged the `20261130-ovl14` install set. They are kept in the
tree so the source is complete: GPLv3 "Corresponding Source" includes the scripts used to control
compilation and installation. Personal paths were replaced by environment variables.

| File | Purpose |
|---|---|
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
