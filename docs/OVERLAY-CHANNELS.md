# Overlay: voice channels, servers, friends' calls, Discord volume

Status: implemented (core `src/overlay_lists.c`, `src/overlay.c`; overlay `discord_app.inc` Voice tab;
worker `lists.bin` feed) and host-tested (`tests/overlay_lists.c`, `overlay/tests/discord_app.cpp`).
Built into 20261130-ovl14. **Unverified on hardware:** the console test plan below has not been run.
The plan and map below are the original design record.

## Constraints found in the tree
- Widget pool: `overlay/src/core/worker.cpp:113-115` - `widget_limit=224`, the Discord UI already uses 209 -> 15 spare.
- `cmd.bin` (`overlay/src/core/protocol.hpp:89`): one 48-byte command (47 chars), newest wins, worker logs every send
  as `CMD <text> seq=..` to overlay.log (`worker.cpp:624-633`).
- `text.bin`: one `3|...` line, worker buffer 2048 bytes (`worker.cpp:107`) - too small for lists.
- `chat.bin`: 16 KB, tab records, unknown records are skipped by `parse_chat` - already near-full with 20 msgs + 10 mentions.

## Plan
1. Protocol (documented bump)
   - New feed `lists.bin` (8 KB, static buffers in the worker, deduped like chat.bin), new app callback
     `oui::app::on_lists(const char*, Builder&)` (also stubbed in demo_app.inc / pill_lab.inc / tests).
     Records, tab-separated, newline-ended:
     `L<TAB>1<TAB>rev<TAB>guild_id<TAB>current_channel_id<TAB>status` (header, lists v1; status ok|loading|error:<why>)
     `G<TAB>id<TAB>icon<TAB>name` (servers, max 24)
     `V<TAB>id<TAB>name<TAB>users<TAB>limit` (current guild's voice channels, max 32)
     `F<TAB>guild_or_dm<TAB>channel<TAB>avatar<TAB>name<TAB>where` (friends in voice / DM calls, max 12)
   - `text.bin` stays `3|` (old overlays still parse); settings slot 17 `discord_volume` (0-20, x5 %) appended.
   - New commands (all <= 47 chars): `guild <id>`, `join <guild|0> <channel>`, `set discord_volume <n>`.
2. Core (`src/overlay.c`): cache guilds/voice channels/voice states from the gateway in memory; write lists.bin
   from the feed thread only (panel never waits on network). `join`: remember previous channel, leave, join new;
   on failure rejoin the previous one and `overlay_log("join %s failed: %s; back to %s")`.
3. Panel (`discord_app.inc`): 4th tab "Voice" (+1 label: 210/224) reusing the 4 shared `mrow` rows with a
   scrolling window (Mentions pattern); Square cycles Channels / Servers / Friends; up/down selects, Cross joins
   or switches server. Each action logged via the CMD line plus a new `Builder::log` hook (worker `olog`).
4. Volume: `discord_volume` gain applied in the call mix (`src/call_mix.h` / `voice_audio.c`) before output.
   Note: the PS5 mixer exposes no way to attenuate another app's (the game's) audio; lower game volume only via
   console/TV volume, or route Discord to the controller with the audio-target setting.

## Implementation map (design record, 2026-11-30; since implemented, widget count is now 220)
- Widget count: `overlay/tests/discord_app.cpp` asserts `used==212` (209 + status strip 3), not 209.
  The Voice tab label makes it 213/224; update that assert.
- Tab strip: `discord_app.inc` `kPages=3`, `kSegW=173`, `page_word[kPages]`, `tab_on` 167 px wide, `pill_target()`.
  With 4 pages: kSegW ~129, tab_on width ~123; `on_pad` L1/R1 cycles `(page+by+kPages)%kPages`; add `page==3 -> voice_pad`.
  Reuse `mrow[kMsgRows]` + `layout_rows()` (Mentions pattern: `men_sel/men_top`, `men_focus` image as the cursor).
- Settings slot 17: `kSettings[]` (discord_app.inc:111), `State::set` defaults (line 178), core `compose()` keys
  (overlay.c:688) and `run_command` allow-list (overlay.c:1102), `prefs.c` row, `settings_help.h` entry; Voice
  settings tab `kTabs[0]` is full (6 rows, `kSettingRows=6`): replace or extend carefully.
  The brief wants `set discord_volume 0-100`: use pref 0..100, panel steps by 5 (`apply()` needs a step).
- Worker feed: `worker.cpp refresh_text()` (line 763) loads text.bin/chat.bin with `load_feed<Limit>`; add
  `lists.bin` (8 KB) the same way + `oui::app::on_lists` (overlay_ui.hpp), stubs in demo_app.inc/pill_lab.inc,
  `hook_diag` id `lists_feed` (hook_diagnostics.hpp enum + names).
- Core data (no network needed): chat.c tree under its `lock`: `guilds[]{id,name,icon,rooms[]{id,name,type,position,parent_id}}`,
  `voice{channel_id:[{user_id,guild_id,...}]}`, `friends[]`, `users{}`, `dms[]`, `my_voice`. Add a locked accessor in
  chat.c (do not serialize the whole tree every 200 ms). `put_channel` (chat.c:268) does not copy `user_limit`/`bitrate`
  for rooms: add them. `gateway_subscribe(guild)` (op 37) is the async revalidate on `guild <id>`.
- Join: `voice_join(guild, channel)` / `voice_leave()` (voice.c:204/308) are async (op 4 queued); detect failure via
  `voice_state_json()` state `error`/`refused` or a join timeout in the feed loop, then `voice_join(prev)` + overlay_log.
- Volume: the call voices are mixed once in `voice_audio.c play()` (line ~1271, `acc*call_volume/5`); every output path
  (MAIN/PERSONAL app port, BT/USB via ds5_pcm_receive, then CallMix in usb_headset.cpp/bt) consumes that `out`, so the
  discord_volume gain belongs there (int64 math). Host-testable: put the gain + lists encoder + join state machine in a new
  pure-C `src/overlay_lists.c/.h` (add to APP_SRC and SELFTEST_SRC) with a standalone `tests/overlay_lists.c` target;
  the full host selftest needs `build/host` deps that have never been built in WSL.

## Console test plan (not yet run)
1. Open panel in a game, L1/R1 to Voice: channel list of current server shows within 1 s (cached).
2. D-pad to a channel, Cross: leaves old, joins new; status strip "In call: <name>"; overlay.log has CMD + core lines.
3. Join a full/forbidden channel: returns to previous channel; overlay.log shows the failure reason.
4. Square -> Servers, pick another server: its channels list; join one.
5. Square -> Friends: friend in voice listed; Cross joins their channel/DM call.
6. Settings > Voice > Discord volume 0..100 %: call audio scales; game audio unchanged.
7. Throughout: game keeps running, panel closes with Circle, game regains the pad.
