# Frequently asked questions

### Can I stream (Go Live / screenshare) a PS5 game to Discord from a jailbroken PS5?

Yes, with this fork, on a jailbroken PS5 on firmware 13.60 running kstuff, elfldr and ShadowMountPlus.
Join a voice channel in Dcord and start Go Live; the console's own hardware H.264 encoder does the work.
No PC or capture card is needed.

### Does Go Live work on firmware 13.60?

Yes. This fork adds the 13.60 encoder fixes. The maintainer reports it working on FW 13.60, model
CFI-1215A (build `20261130-ovl14`). <!-- UNVERIFIED: replace with "tested" once the owner's hardware
check is logged --> Independent confirmation is pending. Use H.264 (the default) at 720p30 or 1080p30.
HEVC is not a codec Discord accepts for Go Live. If Go Live fails, send
`/data/dcord/logs/capture.log` and the broadcast log from `/data/dcord/logs/`.

### Does my controller disconnect when I go live?

Not with `keep_pad` on, which is the default in this fork. The active Go Live path reads the hardware
encoder directly and does not take the controller. Wireless (Bluetooth) controllers keep working.
(Maintainer-tested; **unverified** independently.)

### Can I watch other people's streams or cameras?

**Not yet.** Video receive is groundwork only (decryption and parsing are written and host-tested, off
by default). There is no video player in the app. The overlay only shows who is live or has a camera on.

### Can I use voice while I play a game?

Yes. Choose **TV / Controller** (or a headset) as the audio device. The in-game overlay lets you mute,
see who is talking, switch channel or server, and change each person's volume.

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

Tested: **13.60** on a CFI-1215A. Other firmware is untested. **Do not update your console past 13.60**
(or at all, if you are jailbroken): updating can remove the jailbreak permanently.

### Is it the official Discord app?

No. It is an unofficial, open-source client, not affiliated with Discord Inc. or Sony.

### Will it update itself?

No. This custom build turns off the upstream updater, because an upstream update would replace it with
a build that does not support 13.60. Install new fork releases by hand ([INSTALL.md](../INSTALL.md)).

### Where are the logs, and what is safe to share?

`/data/dcord/logs/` only. Never share `/data/dcord/token-*`, `control.key` or anything else in
`/data/dcord/`.

### Is the source available?

Yes, under AGPL-3.0 / GPL-3.0 (see [LICENCE-NOTICE.md](../LICENCE-NOTICE.md)). Each release links the
exact source it was built from.
