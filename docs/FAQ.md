# Frequently asked questions

### Can I stream (Go Live / screenshare) a PS5 game to Discord from a jailbroken PS5?

Yes, with [this fork](https://github.com/ousset123465-create/dcord) of [dcord by
abhi245y](https://github.com/abhi245y/dcord), on a jailbroken PS5 on firmware 13.60 running kstuff, elfldr and
ShadowMountPlus. It is an alpha; see the next question for what was really seen working.
Join a voice channel in Dcord and start Go Live; the console's own hardware H.264 encoder does the work.
No PC or capture card is needed.

### Does Go Live work on firmware 13.60?

The console's log of an earlier build (ovl21/ovl22, the same capture helper as ovl26 and ovl35) shows the encoder running for about
18 minutes at 720p30 on FW 13.60 and stopping cleanly. The next session failed after 10 s
(`sceAvcap2ReadVideo`), which is not fixed. 1080p, 60 fps and the freeze fix in ovl26 are **unverified on
hardware**. Use H.264 (the default) at 720p30.
HEVC is not a codec Discord accepts for Go Live. If Go Live fails, send
`/data/dcord/logs/capture.log` and the broadcast log from `/data/dcord/logs/`.

### Does my controller disconnect when I go live?

It should not with `keep_pad` on, which is the default in this fork. The active Go Live path reads the hardware
encoder directly and does not take the controller.
(**Unverified on hardware**: no console log on record for this build.)

### Can I watch other people's streams or cameras?

Yes, in the app (not in the overlay). Set Settings, Voice, **Video feeds** to Full; the default is Thumbnails only. In a
call press Up to the tiles and pick the person: **Watch** opens a Go Live, L1 opens a camera full screen, R1 changes
the quality. Console logs of earlier builds on 13.60 show cameras decoded at 256x144 (ovl21) and a Go Live at 1280x704
(ovl22). 1080p decoding and the full-screen camera are **unverified on hardware**. The overlay shows only who is live or
has a camera on.

### Can I use voice while I play a game?

Yes. Pick an output in the call's **Audio** (Automatic is the default). The in-game overlay lets you mute, see who is
talking and switch channel or server; two channel switches are in a console log, server switching is **unverified on hardware**. Each person's volume is set in the
app's call screen, not in the overlay.

### Which payloads do I need? Do I need ps5debug?

kstuff, elfldr (port 9021) and ShadowMountPlus, loaded after every boot. ps5debug is not needed.

### Will I get banned?

We cannot promise you won't. Using a third-party client can break Discord's Terms of Service, and
Discord can suspend or ban accounts at its discretion. Dcord does not automate or spam anything, which
lowers the risk, but does not remove it. Use an account you can afford to lose if that matters to you.
Jailbreaking can also affect your warranty and your PlayStation Network standing. See
[TRADEMARKS-AND-TOS.md](../TRADEMARKS-AND-TOS.md).

### Does it need a PC?

No. A PC or phone is only used once, to copy the app to the console (FTP), or you can use a file manager
on the console with a USB drive.

### Which firmware is supported?

**Only tested on firmware 13.60**, on one CFI-1215A. Other firmware is untested. **Do not update your console past 13.60**
(or at all, if you are jailbroken): updating can remove the jailbreak permanently.

### Is it the official Discord app?

No. It is an unofficial, open-source client, not affiliated with Discord Inc. or Sony.

### Who made it?

[abhi245y](https://github.com/abhi245y) created [dcord](https://github.com/abhi245y/dcord). This repository is a fork that adds
firmware 13.60 support and more features, and builds on [Booskazed](https://github.com/Booskazed/ps5-discord)'s 13.60 work.

### Will it update itself?

No. This custom build turns off the upstream updater, because an upstream update would replace it with
a build that does not support 13.60. Install new fork releases by hand ([INSTALL.md](../INSTALL.md)).

### Where are the logs, and what is safe to share?

`/data/dcord/logs/` only. Never share `/data/dcord/token-*`, `control.key` or anything else in
`/data/dcord/`.

### Is the source available?

Yes, under AGPL-3.0 / GPL-3.0 (see [LICENCE-NOTICE.md](../LICENCE-NOTICE.md)). Each release links the
exact source it was built from.
