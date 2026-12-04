# gta6-fov-wheel

First-person view, FOV and steering-wheel support for GTA VI **story mode** on PC, running under **ReVIctory only**. Also includes an in-game F5 settings menu and the no-dark-edges fix.

## ⬇️ Download

**[GTA6-FOV-Wheel.zip](https://github.com/ChuangHoward902/gta6-fov-wheel/releases/latest)**: one pack with the patched `victory.exe`, every plugin below, a bilingual (中文 / English) README and the source.

Looking for the aim lock and ESP? Those are a separate pack: [GTA6-Trainer.zip](https://github.com/ChuangHoward902/aim-lock/releases/latest).

### What to copy for what you want

Everything needs the pack's `victory.exe` (back up yours first). Plugins go into `shvi\plugins\`.

| You want | ScriptHook VI (SHVI) | Plugins to copy | Launch overrides |
|---|---|---|---|
| **FOV / first person only** | needed | `first_person_native.asi` + `.ini` (add `control_menu.asi` for the F5 menu) | `VICTORY_SCRIPTHOOK=1;VICTORY_SCRIPTHOOK_DIR=<folder with shvi\shvi_core.dll>` |
| **Steering wheel only** | not needed | none | `VICTORY_WHEEL=1` |
| **Wheel + off on foot + F5 menu** | needed | `wheel_link.asi`, `control_menu.asi` | both of the above |
| **Everything** | needed | all `.asi` files and their `.ini` | both of the above |

| Plugin | What it does | Details |
|---|---|---|
| `first_person_native` | First person on/off (F6), FOV for first and third person | this README, below |
| `control_menu` | F5 menu: FOV and wheel settings, live | [control-menu](https://github.com/ChuangHoward902/control-menu) |
| `wheel_link` | Turns the wheel off while you're on foot | [wheel-support](https://github.com/ChuangHoward902/wheel-support) (all `VICTORY_WHEEL_*` settings, finding your wheel's buttons) |
| `no_dark_edges` | Removes the dark screen-edge gradient | [no-dark-edges](https://github.com/ChuangHoward902/no-dark-edges) |

> **ReVIctory only.** Stock ReVIctory, VIctory, victory-amd and Darner won't load these plugins or the wheel. **Wheel tested with a MOZA R3 only.** Tested on one PC only (RX 9070 XT, Ryzen 7 7800X3D, 64 GB, Windows 11). ReVIctory is mainly optimized for AMD; NVIDIA support is still a work in progress.

---

The rest of this README covers the first-person / FOV plugin (`first_person_native`).

> **This repository contains no game files.** You must supply your own copy of the game. Nothing here downloads, extracts or redistributes game content.

> **For GTA VI, story mode only.** Made for the Xbox Series build of Grand Theft Auto VI (version 1.0.2.1) running on PC through a VIctory runtime. Single-player story mode only: do not use it online.

## Quick checklist (for people and AI assistants)

Go through these in order. Each step says how to check it and what to do if it fails. All logs are in `shvi\shvi.log` next to `shvi_core.dll`.

1. **Game build.** You run the GTA VI Xbox Series build with PE timestamp `1794606036`, in story mode.
   - Not that build: stop. The plugin checks the game code and does nothing on other builds.
2. **SHVI files.** Some folder has `shvi\shvi_core.dll` and `shvi\plugins\`, and it's **outside** the game folder (for example from [VIctoryTrainer](https://github.com/Keel62155/VIctoryTrainer)).
   - Missing: install the SHVI core first.
3. **Runtime with SHVI hosted start.** Your `victory.exe` is ReVIctory with `01-revictory-shvi-hosted-start.patch`, or the prebuilt `victory.exe` from the [gta6-fov-wheel Releases](https://github.com/ChuangHoward902/gta6-fov-wheel/releases) (GTA6-FOV-Wheel.zip).
   - Stock ReVIctory, stock VIctory or victory-amd: SHVI never loads, so replace `victory.exe` (back up the old one) or build with the patch.
4. **SHVI turned on at launch.** These environment variables are set for `victory.exe` (your launcher may set them for you):
   - `VICTORY_SCRIPTHOOK=1`
   - `VICTORY_SCRIPTHOOK_DIR=<the folder from step 2>`. It defaults to `..\scripthook` next to `victory.exe`.
   - Check: the console prints `ScriptHook VI accepted hosted startup`, and `shvi\shvi.log` gets written.
   - If it says `ScriptHook VI skipped: unsupported title timestamp`, see step 1. If it says `must be outside the game folder`, move the SHVI folder.
5. **Plugin installed.** `first_person_native.asi` (and optionally `first_person_native.ini`) is in `shvi\plugins\`. No aim nudge patch is needed.
   - Check: `shvi\shvi.log` has `first_person_native: camera capture installed` and `first_person_native: ready.`
   - `... does not match this build; nothing changed`: wrong game build (step 1).
6. **In game.** Press F6 for first person. `[fov] first_person` / `third_person` in the ini set the view width (0.5 to 2.0).

## Requirements (read first)

The plugin runs inside ScriptHook VI (SHVI). A runtime that can't load SHVI plugins never loads it.

| What | Why | Where |
|---|---|---|
| Your own copy of the GTA VI Xbox Series build (PE timestamp `1794606036`) | the plugin checks the exact game code it patches at startup; on any other build it logs a message and changes nothing | not included |
| **A VIctory runtime with SHVI hosted start** (the `VICTORY_SCRIPTHOOK=1` adapter) | loads SHVI and its plugins | see the next table |
| ScriptHook VI core (`shvi_core.dll`) and a `shvi\plugins\` folder | loads the plugin | built from the SHVI SDK by [modpapi](https://github.com/modpapi), for example through [VIctoryTrainer](https://github.com/Keel62155/VIctoryTrainer) |
| Story mode | | never online |

Which runtime works:

| Runtime | Works? |
|---|---|
| [ReVIctory](https://github.com/ReTerryDavis/ReVIctory) + [`01-revictory-shvi-hosted-start.patch`](https://github.com/ChuangHoward902/aim-lock/tree/main/patches) | ✅ (what I use) |
| The patched `victory.exe` from the [gta6-fov-wheel Releases](https://github.com/ChuangHoward902/gta6-fov-wheel/releases) (GTA6-FOV-Wheel.zip) | ✅ |
| Any VIctory fork rebuilt with the adapter (see the "Integrate a VIctory fork" section of the [VIctoryTrainer README](https://github.com/Keel62155/VIctoryTrainer#integrate-a-victory-fork)) | ✅ should work |
| Stock ReVIctory, stock victory-amd | ❌ no SHVI support, the plugin is never loaded |

The adapter is GPL-3.0 and is not included in this repository. Unlike aim-lock, this plugin doesn't need the aim nudge patch.

## Tested with

> **Tested on one PC only (mine).** It may not work the same on other hardware, other runtime versions or other game builds.

| Component | Version |
|---|---|
| Runtime | ReVIctory `631b2ed` + the SHVI hosted-start patch (earlier: eikkapine/victory-amd v2026.11.30.8 rebuilt with the adapter) |
| SHVI core | Built from the SDK revision pinned by VIctoryTrainer |
| GPU | AMD Radeon RX 9070 XT |
| CPU / RAM | AMD Ryzen 7 7800X3D, 64 GB |
| OS | Windows 11 |

## Install

1. Copy `first_person_native.asi` into your `shvi\plugins\` folder.
2. Start the game as usual through your VIctory runtime with SHVI enabled.
3. Check `shvi\shvi.log` for these two lines:

   ```
   first_person_native: camera capture installed (...)
   first_person_native: ready. ...
   ```

## Keys

| Key | Action | Default |
|---|---|---|
| F6 | First person on / off | Off |
| F8 | Keep first person in vehicles too (experimental) | On |
| `=` / Numpad `+` | Widen the first-person view by 0.1 (saved to the ini) | |
| `-` / Numpad `-` | Narrow the first-person view by 0.1 (saved to the ini) | |
| F7 | Write the camera fields to the log (for debugging) | |
| F9 | Log which game code writes the final FOV, for 2 seconds (for debugging) | |

Every change is written to `shvi\shvi.log` with the `first_person_native:` prefix.

## Field of view (first person only)

The plugin can widen the view in first person and leave third person as it is. Edit `first_person_native.ini` next to the plugin (created on first start):

```ini
[fov]
first_person=1.6
third_person=1.0
```

Values are lens multipliers from `0.5` to `2.0`: the plugin scales `tan(fov/2)`, so the picture zooms out evenly without stretching. Changes are picked up within a few seconds, without restarting.

The game's first-person view is about 54° vertical (about 84° horizontal at 16:9). Approximate horizontal FOV at 16:9:

| Multiplier | Horizontal FOV |
|---|---|
| 1.0 | 84° |
| 1.4 | 104° |
| 1.6 | 110° |
| 2.0 | 122° |

How: every camera frame is copied by one function that stores the frame's FOV (RVA `0x53AFAC5`). The plugin hooks that store through a stub in `int3` padding, and only for the final rendered frame widens the FOV by the multiplier for the current view. Everything that renders from the final frame then uses it.

## Control from another plugin

Another SHVI plugin in the same process can drive this one through environment variables. Every few frames this plugin takes (and clears) these, then saves the FOV to its ini:

| Variable | Value |
|---|---|
| `FIRST_PERSON_NATIVE_SET_ENABLED` | `1` / `0`: first person on / off |
| `FIRST_PERSON_NATIVE_SET_IN_VEHICLES` | `1` / `0` |
| `FIRST_PERSON_NATIVE_SET_FOV_FIRST` | first-person multiplier, `0.5` to `2.0` |
| `FIRST_PERSON_NATIVE_SET_FOV_THIRD` | third-person multiplier, `0.5` to `2.0` |

It publishes its current state as `FIRST_PERSON_NATIVE_ENABLED`, `FIRST_PERSON_NATIVE_IN_VEHICLES`, `FIRST_PERSON_NATIVE_FOV_FIRST` and `FIRST_PERSON_NATIVE_FOV_THIRD`. [control-menu](https://github.com/ChuangHoward902/control-menu) uses this for an in-game F5 menu.

## Aiming

On foot in first person the view holds one FOV: aiming, shooting, punching and other camera effects leave it alone, so the picture never pumps in and out. The FOV held is the one the view had once the mode settled (15 frames after entering first person or leaving a vehicle). Set `aim_zoom=1` under `[fov]` to get the game's own aim zoom back while aiming.

The plugin also exports `first_person_native_camera()`, which returns the camera object it found (0 until then), for other plugins in the same process.

## How it works

The game's camera controller keeps a few fields in its object:

| Offset | Meaning |
|---|---|
| `+0x98` | Current view mode (`0` = third person, `2` = first person) |
| `+0x9C` | Previous view mode |
| `+0xA8` | Requested view mode (`-1` = none) |

Every frame, the camera update function (RVA `0xAA00F0`) compares the requested mode with the current one and, when they differ, runs the game's own switching logic.

1. At startup the plugin finds the game image by its PE timestamp and verifies the bytes at the call site and at the start of the update function.
2. It redirects the single call to the update function (RVA `0x4224457`) through a 25-byte stub placed in unused `int3` padding inside the game's code. The stub records the camera object, then jumps to the original function. The call's 4-byte target is swapped with one atomic write.
3. While F6 is on, the plugin sets the requested mode (`+0xA8`) to `2` each frame. The game then switches itself. Pressing F6 again restores the previous request.

## Build

You need Visual Studio 2022 or newer with the C++ desktop workload, CMake 3.24+, and a checkout of the SHVI SDK. Use the same checkout you built `shvi_core.dll` from.

```powershell
$env:SHVI_SDK = "D:\src\shvi-sdk"   # your SHVI SDK checkout
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release     # loads the plugin in the SDK simulator
```

The plugin is written to `build\shvi\plugins\first_person_native.asi`.

## Known limits

- Only one game build is supported. Other builds are detected and left alone.
- First person in vehicles is untested. Press F8 to turn it off if the view looks wrong.
- The plugin writes to the game's memory and code. Use it offline only, at your own risk.

## Credits

- **ZiZc3** ([github.com/ZiZc3](https://github.com/ZiZc3)) found that the game has a built-in first-person mode and showed how to switch it on a console build. This plugin ports that idea to the Xbox Series build. It contains no code from that project.
- **modpapi** ([github.com/modpapi](https://github.com/modpapi)) for the SHVI SDK and core.
- The VIctory project for the compatibility runtime.

## License

MIT. See [LICENSE](LICENSE).

This project is not affiliated with or endorsed by the game's publisher or developer.

Grand Theft Auto and GTA VI are trademarks of their respective owners. This project only names the game to say what it works with.
