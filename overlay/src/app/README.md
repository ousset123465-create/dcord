# Overlay UI

This is the UI layer of the app's in-game overlay. Console hooks, injection and
audio transport live in [the engine](../core/README.md).

## Files

- `overlay_ui.hpp`: the `oui::Builder` API and callbacks.
- `overlay_app.cpp`: selects the UI at compile time.
- `discord_app.inc`: the normal call panel, settings, Chat, Mentions and keyboard.
- `live_pill.hpp`: shared live-status drawing.
- `pill_lab.inc` and `pill_lab_model.hpp`: optional standalone pill editor.
- `demo_app.inc`: a small UI used by engine host tests, not the shipped app.

## Callback contract

The engine calls seven UI callbacks on the console's UI thread:

```cpp
namespace oui { namespace app {
bool build(Builder& b);
void on_gesture(Gesture g, Builder& b);
void on_text(const char* line, Builder& b);
void on_chat(const char* feed, Builder& b);
void on_lists(const char* feed, Builder& b);
void on_pad(std::uint32_t down, float lx, float ly, Builder& b);
void on_tick(std::uint64_t frame, Builder& b);
}}
```

`build` creates the scene once. Return false to abort.
`on_gesture` handles the open/close gesture: hold Options, or your custom
buttons (Settings, Overlay). While capture is active, `on_pad` receives button
edges and the left stick. `kPadRepeat` marks an engine-generated held-button repeat.
Keep per-frame `on_tick` work small. `reset()` is a separate host-test helper.

`on_text` receives changed `text.bin` content from the core.
`on_chat` receives the changed `chat.bin` feed, up to 16 KiB.
`on_lists` receives the changed `lists.bin` feed (v1, `src/overlay_lists.h`), up to 12 KiB.
`Builder::send` writes short actions to `cmd.bin` (one command at a time).
`set_open` configures the opening mask; `set_recording` suppresses gestures while
`held_buttons` and monotonic `now_ms` drive the two-second recorder. The recorder
waits for the core to echo `overlay_combo` before saving `overlay_open=1`.
Masks with fewer than two bits fall back to Options. Touchpad (`0x40000`) is
named but cannot fit the persisted 16-bit mask; recording high bits is rejected.
`send_text` writes UTF-8 text and its channel to `send.bin`; the core posts it
to Discord. These file channels are the current transport.

## Layout and limits

Use a 1920x1080 logical layout. Query `screen_width()` and `screen_height()`
for the live dimensions. Child label coordinates are relative to their panel;
a null parent places them on the scene root.

The Builder supports panels, labels and PNG images. Labels have font size,
weight, colour, alignment and vertical alignment controls. Colours are sRGB;
the engine converts them for PUI. Keep widget handles within app callbacks.

The engine has 224 widget slots. Images can be unavailable, and text measurement
can return -1. Handle both cases. Typed messages are limited to 2,000 characters.
The engine clamps the opening hold to 300–1,500 ms.

## Build and check

Run these commands from the repository root:

```sh
make -C overlay all PS5_PAYLOAD_SDK="$(pwd)/.deps/ps5-payload-sdk"
make -C overlay test CXX=clang++ CC=clang
make -C overlay preview CXX=clang++
```

Outputs are under `overlay/build/`. Preview generation uses Python Pillow.
Host tests exercise the UI and engine with fake runtimes. Previews approximate
PUI text metrics; console layout and input behavior still need hardware checks.
