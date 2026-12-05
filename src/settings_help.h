// SPDX-License-Identifier: AGPL-3.0-or-later
// Help text for every setting, shown in the app's help pane and the overlay menu's help
// view. One source for both. Rules (settings style guide): 2-4 short sentences, plain
// words, the glossary's terms; say what it does, what it affects, what values mean.
// id = the setting's pref key, or the fixed id of a non-pref row.
#pragma once

struct SettingHelp {
    const char *id;
    const char *title;
    const char *text;
};

static const struct SettingHelp kSettingHelp[] = {
    // Account
    {"account", "Account",
     "The Discord account signed in for this PS5 user. Each PS5 user signs in separately."},
    {"sign_out", "Sign out",
     "Signs this PS5 user out of Discord and ends the session. You scan a QR code to sign in again."},
    {"quit", "Quit Dcord",
     "Ends calls, streams and notifications, and closes Dcord. Closing with the PS button instead "
     "keeps calls and notifications running."},

    // Voice
    {"mic_gain", "Microphone volume",
     "How loud others hear you. Join a call to see your level move as you speak."},
    {"mic_sensitivity", "Microphone sensitivity",
     "How easily Dcord decides you are speaking. Higher picks up quieter speech, and more "
     "background noise. Start in the middle; raise it if others miss your first words."},
    {"call_volume", "Call volume",
     "How loud other people sound in calls, on every output."},
    {"discord_volume", "Discord volume",
     "Turns down only the people in your call, on every output. The game's sound stays as it is; "
     "use the PS5's volume for that."},
    {"headset_volume", "Headset volume",
     "Volume of headsets Dcord plays to itself. For the console default, use the PS5's own volume."},
    {"call_game_audio", "Game sound during calls",
     "Game sound in a USB or Bluetooth headset while you are in a call. Lowered while talking turns "
     "the game down whenever someone speaks. Off plays only the call."},
    {"audio_out_device", "Call output",
     "Where you hear the call. Console default plays on the device chosen in PS5 Settings > "
     "Sound > Output Device: apps cannot pick it. Controller plays on the controller and needs the "
     "overlay. A headset the PS5 is using is listed, but not selectable."},
    {"audio_in_device", "Call input",
     "The microphone others hear, chosen apart from Call output. Console microphone is the one "
     "chosen in PS5 Settings > Sound > Microphone. Automatic uses the headset that has the call "
     "sound, else the console microphone."},
    {"usb_status", "USB audio",
     "USB headsets and microphones plugged into the PS5, updated as you plug and unplug. PS5 is "
     "using it means the PS5 runs the device, not that it is the chosen output."},
    {"usb_refresh", "Refresh audio devices",
     "Scans the USB ports now. Opening this page does it too, and it repeats every second."},
    {"mic_test", "Test microphone",
     "Shows whether the PS5's default microphone hears you. Nothing is recorded or sent. Not "
     "available during a call."},
    {"discord_audio_target", "Discord audio",
     "Console output follows Settings > Sound. Controller plays the call on the controller's speaker "
     "or headphone jack so the game can stay on the TV. Without a controller it falls back to the console."},
    {"mute_tv", "Mute TV when using a headset",
     "Keeps the TV silent while a USB or Bluetooth headset plays the game. Turn it off to hear the "
     "game on both."},
    {"video_hwdec", "Hardware video decoding",
     "Decodes the camera or stream you watch on the PS5's video hardware, which leaves more of the "
     "console for everything else. If the hardware cannot decode a stream, Dcord switches back to "
     "software decoding by itself. Turn this off if watched video stutters or stops."},
    // The last Voice row: what users would otherwise find out by surprise. Facts only; each one
    // traced in deliverables-28/BUILD-LOG.md (src/voice.c voice_join sets the console mute).
    // Sized for the help pane (about 370 px wide, wrapped by help_paragraph).
    {"audio_limits", "Known limits",
     "The PS5 picks the audio device. Dcord plays on the output chosen in PS5 Settings > Sound and "
     "cannot pick USB or HDMI itself. "
     "USB headset Always and Manual are experimental: in a call they take a USB headset away from "
     "the PS5, which then plays on the TV and may show the headset as disconnected. Leave USB "
     "headset Off unless you need it. "
     "While you Go Live, the TV is muted for all sound; that is expected. "
     "Joining a call mutes the console microphone, so a silent mic may only be muted. "
     "Not every setup has been tested on a PS5."},

    // Headsets
    {"usb_headset", "USB headset",
     "Automatic uses USB headsets the PS5 can't use itself. Always also takes headsets the PS5 "
     "supports, during calls. Manual uses only the device you pick. Off leaves USB audio to the PS5. "
     "Always and Manual are experimental: the PS5 may switch to the TV and show the headset as "
     "disconnected. Leave this Off unless you need it."},
    {"usb_device", "USB headset device",
     "The USB headset Dcord uses in Manual mode. Plug it in, then pick it here."},
    {"bluetooth", "Bluetooth",
     "Dcord's own Bluetooth, through a USB Bluetooth adapter plugged into the PS5. The PS5's "
     "built-in Bluetooth can't carry headset audio for apps."},
    {"bt_device", "Bluetooth headset",
     "Pair and connect a Bluetooth headset. A paired headset reconnects when Bluetooth turns on."},
    {"bt_handsfree", "Bluetooth call mode",
     "High quality sounds best. Low latency uses the headset's hands-free mode: less delay, "
     "phone-quality sound."},

    // Go Live
    {"golive_quality", "Stream quality",
     "Resolution and frame rate of your stream. Above 720p 30 fps may need Nitro or a boosted "
     "server. Applies from your next stream."},
    {"golive_bitrate", "Bitrate",
     "How much data your stream uses. Recommended matches the quality. A higher bitrate gives a "
     "sharper picture on a fast connection."},

    // Overlay
    {"overlay", "Overlay",
     "Shows your call on top of games: who is talking, the overlay menu, and the call's console audio "
     "while you play. Turning it on reloads the home screen once."},
    {"overlay_open", "Overlay button",
     "How you open the overlay menu in a game: hold Options, or a combo of 2 or more buttons. "
     "Record a combo in the overlay: Settings, Overlay, Record button combo."},
    {"overlay_mute_chord", "Mute buttons",
     "Hold these together for a moment while the overlay menu is closed to mute or unmute your mic. "
     "The game still gets the buttons, so pick ones it does not mind. The DualSense mute button works too."},
    {"overlay_hold", "Button hold time",
     "How long to hold the overlay button before the menu opens. Longer avoids opening it by accident."},
    {"overlay_glance", "Speaker card",
     "A small card showing who is talking while the overlay menu is closed. While someone talks "
     "hides it when everyone is quiet."},
    {"overlay_card_corner", "Speaker card position", "Where the speaker card sits on screen."},
    {"overlay_pill_corner", "Live badge position", "Where the live badge sits while you stream."},
    {"overlay_autoload", "Load when Dcord starts",
     "If the overlay isn't loaded when Dcord starts, the home screen reloads once to load it."},
    {"reload_overlay", "Reload overlay",
     "Reloads the home screen to load the overlay again. Use it if the overlay stops responding. "
     "A running game keeps running."},
    {"record_combo", "Record button combo",
     "Hold 2 or more buttons together for 2 seconds to make them the overlay button. Holding "
     "Circle alone cancels."},
    {"input", "Input",
     "The microphone the call uses. Automatic picks for you. Console mic is the one chosen in "
     "PS5 Settings > Sound > Microphone."},
    {"output", "Output",
     "Where you hear the call. Automatic picks for you. Console plays on the device chosen in "
     "PS5 Settings > Sound > Output Device."},

    // Notifications
    {"notify_dm", "DMs and mentions",
     "Banners and PS5 notifications for direct messages and @mentions. Chats you muted in Discord "
     "stay quiet."},
    {"notify_server", "Server messages",
     "Messages in servers that don't mention you. Follow Discord uses each server's setting from "
     "your account. All messages notifies for every one."},
    {"notify_system", "Notifications while gaming",
     "PS5 notifications when a game or another app is in front of Dcord. Inside Dcord, banners show "
     "instead."},
    {"notify_live", "Notifications while streaming",
     "PS5 notifications during your stream. Viewers see your whole screen, so Off keeps messages "
     "off your stream."},
    {"quiet_hours", "Quiet hours",
     "No sounds and no PS5 notifications during these hours. Banners inside Dcord still show."},

    // Sounds and controls
    {"ui_volume", "Navigation sounds", "Sounds for moving around, selecting and going back."},
    {"sfx_volume", "Notification sounds", "Sounds for calls, banners and other alerts."},
    {"reduced_motion", "Reduce motion", "Fewer and shorter animations."},
    {"swap_confirm", "Swap Cross and Circle", "Circle selects and Cross goes back, as on some PS5 setups."},

    // Privacy
    {"share_game", "Share game activity",
     "Shows the PS5 game you are playing on your Discord profile, with its cover and time played, "
     "and \"Playing PS5\" while Dcord is open. Only the game's name goes out. Covers come from "
     "prosperopatches.com."},
    {"privacy_data", "Data on this console",
     "Dcord keeps your sign-in (encrypted, per PS5 user), your settings and its logs in /data/dcord. "
     "Share only the logs folder when reporting a bug."},

    // About
    {"version", "Version", "The installed version. Include it in bug reports."},
    {"updates", "Updates",
     "Checks Dcord's releases on GitHub. An update downloads in the background and installs when "
     "you restart Dcord."},
    {"previous_version", "Previous version",
     "Puts back the version you had before the last update. Available until the next update."},
    {"license", "License", "Dcord is free software under the AGPL 3.0."},
    {"source", "Source", "Where Dcord's source code lives."},
    {"emoji", "Emoji", "Emoji artwork by Twemoji, under CC-BY 4.0."},
};

static const unsigned kSettingHelpCount = sizeof kSettingHelp / sizeof *kSettingHelp;
