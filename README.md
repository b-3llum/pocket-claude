# Pocket Claude

> Part of the [**Wireless Scope suite**](https://github.com/b-3llum/wireless-scope-suite) (companion device).

Chat with Claude from an M5Stack Cardputer or Cardputer ADV, over Wi-Fi or a phone's hotspot.

## Part of the Wireless Scope suite

This firmware doubles as the **companion device** for the Wireless Scope suite — client-side
Evil Twin / Rogue AP detection for the UReCA study (PSU). The desktop tool reads the Cardputer
over USB serial during collection. Three detectors share one dataset and one detection core;
this repo is the device firmware they pair with:

| Repo | What it is | `collector` |
|------|------------|-------------|
| [wireless-scope](https://github.com/b-3llum/wireless-scope) | Rust core (`ws-core`) + egui GUI; live serial (Cardputer), probe engine, 2D/3D/graph/RAIM views | `mac` |
| [wireless-scope-mac](https://github.com/b-3llum/wireless-scope-mac) | Native macOS / SwiftUI; CoreWLAN live readout | `mac-swift` |
| [wifi-sentinel-android](https://github.com/b-3llum/wifi-sentinel-android) | Kotlin / Compose; unrooted phone (the real target) | `android` |
| **[pocket-claude](https://github.com/b-3llum/pocket-claude)** *(this repo)* | M5 Cardputer firmware — companion device read over USB serial; also an on-device Claude chat client | — |

Note: keep API keys and Wi-Fi credentials off the repo — they live only in device NVS at
runtime, never in source.

## Install

```sh
pio run            # makes .pio/build/cardputer/firmware.bin
sh test/run.sh     # tests the parser and text code on your computer
```

With M5Launcher: copy `firmware.bin` to the SD card and install it from there. Without it: `pio run -t upload`
(this replaces everything on the device, Launcher included).

## Set up

Create a key at https://platform.claude.com, in its own workspace with a low spend limit. Then, with the app running
and USB plugged in:

```sh
python3 tools/setup.py
```

## Use

Type and press Enter. `fn` + `;` / `.` scrolls, `fn` + `` ` `` stops an answer.

| Command | |
|---|---|
| `/new` | Start a new chat |
| `/model opus`, `sonnet`, `haiku` | Switch model (the start is Claude Opus 5.6) |
| `/wifi` | Pick a network (the last four are kept) |
| `/font` | Large or small text |
| `/info` | Status, and the tokens used since the start |
| `/forget` | Erase the key and the Wi-Fi passwords |

## Good to know

- **The key and Wi-Fi passwords are stored unencrypted** in the device's flash. If you lose it, delete the key in the
  Console.
- Every message sends the chat so far, so long chats cost more: use `/new`. The oldest part is dropped after about 24 kB.
- Chats are kept in RAM only: a restart forgets them.
- The screen shows ASCII only; accents are simplified, emoji and other scripts become `?`.
- Opus and Sonnet requests use the API's `fallbacks: "default"`: if the model declines, another Claude model may answer.
- `src/roots.h` holds the trusted root certificates. If the API moves to another authority, update it.
