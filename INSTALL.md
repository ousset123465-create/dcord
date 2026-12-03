# Installing Dcord (13.60 fork) on a jailbroken PS5

**Only tested on firmware 13.60** (CFI-1215A). This is a fork of [dcord by abhi245y](https://github.com/abhi245y/dcord).

Read [TRADEMARKS-AND-TOS.md](TRADEMARKS-AND-TOS.md) first: a third-party client can break Discord's
Terms of Service, and jailbreaking is at your own risk.

Placeholder: `<CONSOLE-IP>` is your PS5's LAN address (Settings → Network → View Connection Status).
This fork's GitHub page is <https://github.com/ousset123465-create/dcord>.

## 1. Prerequisites

| # | Requirement | How to check | If it fails |
|---|---|---|---|
| 1 | A PS5 on **system software 13.60** (tested: CFI-1215A disc model) | Settings → System → System Software → Console Information shows `13.60` | Other firmware is **untested**. Do **not** update a jailbroken console to reach 13.60 or beyond it |
| 2 | The console is **jailbroken** for this boot | Your jailbreak tool reports success; homebrew payloads can be sent | Stop. Dcord cannot run without a jailbreak. This guide does not cover jailbreaking |
| 3 | **kstuff** loaded (needed to run fake-signed apps) | Your loader shows kstuff loaded; homebrew titles open instead of showing an error | Load kstuff from your jailbreak bundle. Which kstuff build supports 13.60 depends on your bundle (**unverified** publicly) |
| 4 | **elfldr** listening on **port 9021** | From a PC: `nc -vz <CONSOLE-IP> 9021` (or `Test-NetConnection <CONSOLE-IP> -Port 9021` in PowerShell) succeeds | Load elfldr; most loaders start it automatically. Dcord's app starts its core payload through elfldr |
| 5 | **ShadowMountPlus** running | Other homebrew under `/data/homebrew/` appears on the home screen | Load ShadowMountPlus after kstuff on each boot |
| 6 | A way to copy files to `/data/homebrew/` | An FTP server payload (e.g. ftpsrv), or an on-console file manager, or another upload tool you trust | – |
| 7 | A Discord account, and the Discord mobile app for QR sign-in | – | Browser sign-in exists as a fallback |

ps5debug is not required. No PC is needed after installation; a PC (or phone) is only used to copy the files.

### Where to get the payloads (not bundled here)

- elfldr and the payload SDK: <https://github.com/ps5-payload-dev> (elfldr, ftpsrv, sdk)
- kstuff: original by sleirsgoevy, maintained forks with releases (e.g. EchoStretch); use the build your
  jailbreak bundle documents for your firmware.
- ShadowMountPlus: <https://github.com/drakmor/ShadowMountPlus>

We do not redistribute or support these. Get them only from their upstream pages.

## 2. Back up first (if Dcord is already installed)

Over FTP or a file manager, copy these folders to your PC or to a backup folder on the console, e.g.
`/data/PPSA99072.bak-<date>`:

- `/data/homebrew/PPSA99072` (the app)
- `/data/dcord` (sign-in, settings, logs — **private**, never share it)

## 3. Install

1. Download `PPSA99072.zip` and `SHA256SUMS` from <https://github.com/ousset123465-create/dcord/releases>. Check the hash:
   `sha256sum -c --ignore-missing SHA256SUMS` (Linux), `shasum -a 256 PPSA99072.zip` (macOS) or
   `Get-FileHash PPSA99072.zip` (PowerShell). It must equal the `PPSA99072.zip` line in `SHA256SUMS`.
2. Unzip it on the PC. You get one folder, `PPSA99072/`.
3. Close Dcord on the console if it is open.
4. Copy the **whole** `PPSA99072` folder to `/data/homebrew/` so that the console has
   `/data/homebrew/PPSA99072/eboot.bin` (not `/data/homebrew/PPSA99072/PPSA99072/eboot.bin`).
   - **FTP:** connect to `<CONSOLE-IP>` on your FTP payload's port, upload the folder, overwrite all.
   - **File manager on the console:** copy from USB to `/data/homebrew/`.
5. Make sure the folder is readable by every user: set permissions **777, recursive** on
   `/data/homebrew/PPSA99072` if your client changed them.
6. With kstuff and ShadowMountPlus running, Dcord appears on the home screen.

## 4. Verify the install

| Check | Expected |
|---|---|
| `/data/homebrew/PPSA99072/version.txt` | The release's version string; for ovl26 `0.6.0-alpha.2-dev+g3d76169-ovl26` |
| `/data/homebrew/PPSA99072/assets/BUILD-ID` | Two lines: `BUILD_ID=<build id>` and `CUSTOM=1` |
| Number of files under `/data/homebrew/PPSA99072` | Same as the zip (ovl26: **257** files; `control.key` is added on first start) |
| `assets/dcord.elf` and `assets/ps5-discord.elf` | Identical (same size and hash) |
| Settings → About in the app | Shows the version and `Custom build <id> - upstream updates disabled` |

The in-app updater is **off** on this build on purpose: an upstream update would replace it with a
build that does not support 13.60. Update by installing a newer fork release the same way.

## 5. First run

1. Open Dcord. It starts its core payload through elfldr (port 9021).
2. Check the core log, via FTP: `/data/dcord/logs/core.log` should exist and end without errors. Share
   only files from `/data/dcord/logs/` when asking for help.
3. `/data/homebrew/PPSA99072/control.key` is created on first start. It is **secret**: never post it.
4. Sign in: scan the QR code with the Discord mobile app (**Settings → Scan QR Code**), or choose
   **Try browser login**. Sign-in is stored encrypted per PS5 user.
5. Optional checks: join a voice channel; start a game and press the overlay button to see the overlay;
   start Go Live from a voice channel. Go Live diagnostics go to `/data/dcord/logs/capture.log`
   and the broadcast summary log.

## 6. Roll back

1. Close Dcord.
2. Delete `/data/homebrew/PPSA99072` (or rename it to `PPSA99072.broken`).
3. Copy your backup folder back to `/data/homebrew/PPSA99072`, keeping permissions 777.
4. Leave `/data/dcord` in place unless the problem is your settings; to reset settings, restore your
   backup of `/data/dcord` instead.
5. Restart the console if the old core is still running (the app also asks a mismatched core to quit).

To return to the upstream build instead, install an upstream release zip from
<https://github.com/abhi245y/dcord/releases> the same way (upstream targets FW 13.00).

## Troubleshooting

See [TROUBLESHOOTING.md](TROUBLESHOOTING.md) and [docs/FAQ.md](docs/FAQ.md).
