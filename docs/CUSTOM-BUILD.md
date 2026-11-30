# Custom builds and the in-app updater

This tree is a custom Dcord build. It adds 13.60 firmware support, the capture fix,
keep_pad, the in-game overlay panel, the tablet UI, per-user audio and guild folders.
None of these exist upstream. The stock in-app updater installs signed releases from
GitHub, and one of those would replace every file in the app folder. That would put the
console back on a stock client that targets 13.00. A custom build therefore turns the
updater off.

## The marker

`BUILD-ID` at the repository root is the source of truth:

```
BUILD_ID=20261130-ovl11
CUSTOM=1
```

`app/tools/build.sh` strips CR characters, checks the id (1 to 47 characters from
`A-Z a-z 0-9 . _ + -`) and copies the file into the package as `assets/BUILD-ID`. On the
console that is `/app0/assets/BUILD-ID`, or `/data/homebrew/PPSA99072/assets/BUILD-ID`
from the core's side. If the id is malformed, the build fails. A tree without `BUILD-ID`
(stock upstream) packages no marker and keeps the stock updater.

`src/build_id.h` parses the marker, and both the core and the app use it. Lines can come
in any order and end in LF or CRLF. Unknown keys and `#` comments are skipped. The build
counts as custom only when a line reads exactly `CUSTOM=1`.

## What a custom build disables

Core (`src/update.c`). The marker is read again before every action, so what counts is
what is installed now.

- Upstream check: `check()` never contacts `api.github.com`. `update_check()` does not even
  queue one, so Settings never shows "Checking...".
- Download: `update_start()` and `stage()` refuse with "Custom build: upstream updates
  disabled".
- Apply: `update_apply()` refuses. If something was staged before the marker existed,
  `apply()` deletes it instead of swapping it in.
- Roll back: `update_restore()`, `go_back()` and `load_previous()` refuse. The kept
  `previous/` folder is not this build.
- At core start: a `staged` or `swapping` journal is dropped. Assets are swapped first, so
  if the marker is still in place, nothing has moved yet. A cut-short `restoring` is left
  in place for diagnosis and is not finished.
- `/api/state` → `update` gains `"custom": true, "build_id": "<id>"`. A stock build's
  object does not change.

App (`app/src/discord/client.cpp`, `app/src/screens/settings.cpp`):

- The launch-time update check is never queued.
- `Client::handle` drops update check, start, apply and restore requests and only logs
  them.
- Settings → About shows a plain line instead of the Check/Open button and the
  "Previous version" row:
  `Updates — Custom build 20261130-ovl11 - upstream updates disabled`.

## What still works: the bundled-core re-send

The core outlives the app. When the app starts and the running core reports a version
other than `/app0/version.txt`, the app tells that core to quit. The app then sends its
**own bundled** core, `/app0/assets/dcord.elf` (or `ps5-discord.elf`), to elfldr on port
9021. The "Updating…" screen shows during this. `/app0/version.txt` and the core are both
written by `build.sh` in the same build, so this only ever moves the console to the core
that came with the installed app. Nothing is downloaded.

One path could send something else. After four failed starts, a stock app sends
`assets/dcord.prev.elf`: a copy that the updater kept from the version before an update.
On a custom build that copy would be an upstream core. That fallback is disabled when
`CUSTOM=1`, so only the bundled core is ever sent.

## The replacement record

Before anything in the app folder is replaced (update swap, roll back, or finishing either
one after a power cut), on stock and custom builds alike, the core writes
`/data/dcord/update-replace-last.txt` (= `/user/data/dcord/`) and appends the same text to
`update-replace.log` there. When that log passes about 64 KB it is rotated to `.old`.

```
dcord-replace 1
time 1795996800
action update            (update | rollback | "update (resumed)" | "rollback (resumed)")
installed 0.6.0-alpha.2-dev+ge1a211c-ovl11
build_id 20261130-ovl11
custom 1
replaced_by 0.6.1
app_dir /data/homebrew/PPSA99072
source /data/homebrew/.PPSA99072.update/staged
entry replace assets
entry add newfile
entry remove name
end
```

The core's log gets a one-line summary as well. The record is for diagnosis only. Nothing
reads it back and nothing is rolled back from it.

## Bumping the build id

Edit `BUILD-ID` (for example `BUILD_ID=20261205-ovl12`), keep `CUSTOM=1` and rebuild the
app. The installed version string (`version.txt`, for example
`0.6.0-alpha.2-dev+ge1a211c-ovl11`) is separate and still comes from `VERSION` plus
`GIT_COMMIT`. Keep the two in step by hand.

## Taking an upstream update on purpose

Never do it in the app. A custom build cannot do it, by design. Instead:

1. Fetch upstream into a separate branch or clone, then merge or rebase the custom work
   onto it: 13.60 support, capture, keep_pad, overlay, UI, audio, folders.
2. Resolve conflicts, run `make test` and the app build, and bump `BUILD-ID`.
3. Install the rebuilt package the way every custom build is installed (FTP or deploy
   script), after testing on the console.

To deliberately run a stock build with the stock updater, build from a tree with no
`BUILD-ID` file. That build will update itself from upstream from then on.
