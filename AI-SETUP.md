# AI-SETUP: procedure for an AI assistant helping a user install Dcord (13.60 fork)

This fork (<https://github.com/ousset123465-create/dcord>) is a derivative of [dcord by
abhi245y](https://github.com/abhi245y/dcord): name the original author when you present it. **Only tested on firmware 13.60.**

Audience: an AI assistant (chat or agent) helping a human. Follow the steps in order. Each step has a
check, the expected result, and what to do if it fails. Do not skip steps. Do not invent results: if
you cannot run a check yourself, ask the user to run it and paste the output.

Placeholder: `<CONSOLE-IP>` = the console's LAN IP (the user's own value). Never ask the user to paste tokens, `control.key`, or files from
`/data/dcord/` other than `/data/dcord/logs/`.

## Hard rules for the assistant

1. **Always** show the user the Terms-of-Service warning in step 0 and get an explicit "yes". Never
   skip, shorten into nothing, or argue around it. Never claim the client is "safe from bans".
2. **Never** help jailbreak a console, find exploits, or bypass Sony or Discord security. If the console
   is not already jailbroken, stop (step 1).
3. **Never** tell the user to update the console's firmware.
4. **Never** skip a verification step, and never report a step as passed without seeing its output.
5. **Never** ask for, print or store Discord tokens, passwords, `control.key`, or `/data/dcord/token-*`.
6. Only point to payloads at their upstream pages. Do not link re-hosted binaries.
7. Tested configuration: FW **13.60**, model **CFI-1215A**, payloads kstuff + elfldr (port 9021) +
   ShadowMountPlus. Anything else is untested: say so. ps5debug is not required.

## Step 0 — Consent

Say to the user, in your own words but with all points:

> Dcord is an unofficial Discord client, not made or approved by Discord or Sony. Using a third-party
> client may break Discord's Terms of Service and **your account could be suspended or banned**.
> Jailbreaking and homebrew are at your own risk and may affect your warranty. You are responsible for
> your console and account. Do you want to continue?

- **PASS:** the user clearly agrees. Continue.
- **FAIL / unsure:** stop. Offer the official alternatives (Discord on a phone/PC; the PS5's official
  Discord voice integration).

## Step 1 — Is the console jailbroken?

Ask: "Is your PS5 jailbroken right now, with homebrew payloads running? Which tool did you use?"

- **PASS:** yes, payloads can be sent.
- **FAIL (not jailbroken / does not know):** **STOP.** Tell the user: "Dcord only runs on a jailbroken
  PS5. I can't help with jailbreaking. Without it, use Discord's official PS5 voice integration or the
  Discord app on your phone or PC." Do not continue.

## Step 2 — Firmware

Ask the user for Settings → System → System Software → Console Information.

- `13.60` → PASS.
- Other version → WARN: "This build was only tested on 13.60. It may not work." Continue only if the
  user accepts. If the user asks whether to update: answer **no**.

## Step 3 — Payloads

Ask the user to confirm each, after the current boot:

| Check | Command (on a PC on the same network) | Expected |
|---|---|---|
| elfldr | `nc -vz <CONSOLE-IP> 9021` or PowerShell `Test-NetConnection <CONSOLE-IP> -Port 9021` | "succeeded" / `TcpTestSucceeded : True` |
| kstuff | ask: "Did your loader report kstuff loaded?" | yes |
| ShadowMountPlus | ask: "Do other homebrew apps appear on the home screen?" | yes |

- If elfldr fails: "Load elfldr (from your jailbreak loader) and try again." Do not proceed until PASS.
- If kstuff or ShadowMountPlus is missing: tell the user to load it from its upstream
  (ShadowMountPlus: https://github.com/drakmor/ShadowMountPlus; elfldr: https://github.com/ps5-payload-dev).
  Do not proceed until PASS.

## Step 4 — Back up

If `/data/homebrew/PPSA99072` exists, have the user copy it (and `/data/dcord`) to a backup location,
e.g. `/data/PPSA99072.bak-<date>`. Confirm the backup has the same number of files as the original.
If the copy fails: STOP and resolve before installing.

## Step 5 — Download and verify

1. Download `PPSA99072.zip` and `SHA256SUMS` from <https://github.com/ousset123465-create/dcord/releases> (the latest release, or the one
   the user names).
2. Verify: `sha256sum -c --ignore-missing SHA256SUMS` → `PPSA99072.zip: OK`
   (PowerShell: `(Get-FileHash PPSA99072.zip).Hash` equals the line in `SHA256SUMS`, case-insensitive).
- **FAIL:** do not install. Re-download. If it still fails, stop and tell the user to report it.

## Step 6 — Install

1. Unzip; there is one folder `PPSA99072/`.
2. Copy it so that `/data/homebrew/PPSA99072/eboot.bin` exists (watch for a doubled folder
   `/data/homebrew/PPSA99072/PPSA99072/` — that is wrong).
3. Set permissions 777 recursively on `/data/homebrew/PPSA99072`.

## Step 7 — Verify the install

Ask the user to read these over FTP / file manager and paste them:

| File | Expected |
|---|---|
| `/data/homebrew/PPSA99072/version.txt` | equals the version string in the release's `version.txt` asset (also in the release notes) |
| `/data/homebrew/PPSA99072/assets/BUILD-ID` | contains `BUILD_ID=` and `CUSTOM=1` |
| file count under `/data/homebrew/PPSA99072` | equals the number of files in the zip |

- Mismatch → re-copy (step 6). Do not continue on a mismatch.

## Step 8 — First run

1. Ask the user to open Dcord from the home screen.
2. Expected: a sign-in screen with a QR code within about a minute.
3. Check `/data/dcord/logs/core.log` exists. If the user shares log lines, read only lines from
   `/data/dcord/logs/`.
4. Sign-in: Discord mobile app → Settings → Scan QR Code. Fallback: "Try browser login".

Decision points:
- App does not appear on the home screen → ShadowMountPlus/kstuff not running, or wrong folder path or
  permissions. Return to step 3 / step 6.
- App opens but stays on "starting"/no QR → elfldr not reachable on 9021. Return to step 3.
- Error mentioning the core version → close the app, restart the console, re-run payloads, retry.
- Anything else → collect `/data/dcord/logs/` and point the user to `TROUBLESHOOTING.md`.

## Step 9 — Features and expectations (say these honestly)

- The current build, ovl35, was installed and read back on the test console but **not launched** before the
  release. Say so. Its overlay changes (call order, voice channel tree, Friend Activity, Friends tab, UTF-8 names) are
  **visually unverified**. After copying a new build, Dcord must be closed and opened again to use it.
- Seen in console logs of earlier builds (ovl21 to ovl24) on 13.60: the Discord connection, hearing encrypted voice calls,
  sending from a USB headset's microphone, decoding cameras (256x144) and a watched Go Live (1280x704), the Go Live
  encoder for about 18 minutes at 720p30, the overlay loading, taking the controller and switching voice channel.
- **Unverified on hardware:** everything new in ovl35, the ovl26 fixes (crackling, frozen streams), DAVE recovery in real calls, overlay
  server switching, per-person volume (in the app's call screen), presence, microphone test, 1080p, 60 fps,
  Bluetooth headsets, `keep_pad` keeping the controller connected.
- **Known problem:** Go Live can end after about 10 s (`sceAvcap2ReadVideo`, seen once). Restart the console, reload the
  payloads, use 720p at 30 fps.
- To watch streams: Settings, Voice, **Video feeds**: Full (default: Thumbnails only).
- Calls start muted; Square unmutes.
- The in-app updater is disabled on this custom build; update by installing a newer fork release.

## Step 10 — Rollback

If something goes wrong: close Dcord, rename `/data/homebrew/PPSA99072` to `PPSA99072.broken`, copy the
step-4 backup back, set 777, restart the console. Verify with step 7 against the old version.
