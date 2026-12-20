<div align="center">

<!-- Header image: put your own screenshot or GIF of the standby screen at docs/standby.gif and uncomment:
<img src="docs/standby.gif" alt="PS5 OLED Protector: the black standby screen with a gliding clock and date" width="900">
-->

# PS5 OLED Protector

**OLED burn-in protection for jailbroken PS5s: a smart standby screen, auto power-off, and no more rest mode.**<br>
It knows when you're watching a video and when you're actually away, never turns the console off during a game, and catches rest mode before it can end your jailbreak.

![Version](https://img.shields.io/badge/version-1.0.0-34D399?style=flat-square)
![Firmware](https://img.shields.io/badge/tested%20on-13.60-0A84FF?style=flat-square)
![Install](https://img.shields.io/badge/install-one%20ELF-0A84FF?style=flat-square)
![Licence](https://img.shields.io/badge/licence-GPL--3.0-3A3A3A?style=flat-square)
[![Stars](https://img.shields.io/github/stars/CamdenDk/ps5-oled-protector?style=flat-square&color=FFD60A&label=stars)](https://github.com/CamdenDk/ps5-oled-protector/stargazers)

<a href="https://ko-fi.com/camdendk"><img src="https://ko-fi.com/img/githubbutton_sm.svg" alt="Support me on Ko-fi"></a> <a href="https://buymeacoffee.com/camdendk"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me a Coffee" height="30"></a>

[**Download**](../../releases/latest) · [What it does](#what-it-does) · [Features](#features) · [Install](#install) · [Settings](#settings) · [Credits](#credits)

</div>

---

## Overview

OLED TVs burn in when the same picture sits on screen for a long time: a paused game, the PS5 home screen, a menu you walked away from. The PS5's own screen dimming rarely kicks in, and its rest mode is worse for jailbroken consoles: **rest mode ends the jailbreak and every payload with it**, and on some setups the console hangs or crashes on the way in or out.

PS5 OLED Protector is one payload that handles all of this:

- After a minute with no input it covers the screen with a black **standby screen** with a slowly moving clock. Any button brings you straight back to where you were.
- It **knows when a video is playing** (official apps and the popular homebrew players), so a film never gets covered.
- If you stay away, it **turns the PS5 off** instead of letting it sit or rest. It never does that while a game is open, so you can always get back and save.
- If anything tries to put the PS5 into **rest mode** (the power menu, a timer, the TV turning off over HDMI), it turns the console off instead.

It's a standalone payload: it works on its own, and it's built to sit next to other home-screen mods (such as ZhiThemes) without clashing with them.

> [!IMPORTANT]
> **Jailbroken PS5 only.** PS5 OLED Protector runs as a payload and injects a small module into the PS5's home screen (SceShellUI). It has been built and tested on **firmware 13.60**. Other firmwares may work but are untested.

---

## What it does

| Situation | What PS5 OLED Protector does |
|---|---|
| **No input for 1 minute** (Home, menus, apps) | Shows the standby screen. Any button or stick brings the picture back. |
| **A game is open** | Waits 3 minutes instead, so most cutscenes play through. **Never turns the PS5 off** while a game is open, even one suspended behind the home screen. |
| **A video is playing** | Holds the standby screen off for as long as it plays: official apps that use the PS5's own video player, plus SmartTube, Stremio Plus and YTMS. Pause it and walk away, and standby comes on as normal. |
| **Standby screen up for 5 minutes, no game open** | Shows a 30 second countdown on the standby screen, then turns the PS5 off. Any button cancels. |
| **The PS5 starts going into rest mode** | Turns it off instead: from the power menu, a rest timer, or the TV switching off over HDMI-CEC. |

Every time above can be changed (see [Settings](#settings)).

---

## Features

### The standby screen

- **Fades in, never snaps.** The picture zooms out behind closing black edges and fades to black, then the clock fades in. Input reverses it.
- **Burn-in safe.** Pure black with a dim grey clock and date ("Friday 4th December 2026") that glides to a new random spot every 10 seconds, so no pixel stays lit.
- **Drawn by the PS5's own home screen**, above every app and game. Whatever was running stays exactly where it was: nothing is closed or paused.
- **Reads the controller itself.** Any button, trigger or stick movement counts. Tip: nudge a stick to wake it during a cutscene, so no button reaches the game.

### Video detection

The standby screen should never cover something you're watching, so PS5 OLED Protector looks for real playback, not just an open video app:

- **Official apps**: the PS5's own playback state, set by apps that use the system video player.
- **SmartTube**: its decoder frame counts, with a CPU-load fallback when its log fills up.
- **Stremio Plus**: its rendered-frame summary.
- **YTMS**: its stream start, then CPU load while decoding.

A paused video counts as "not playing", so pausing a film and leaving still protects the screen.

### Power off instead of rest

- **Idle power-off**: after the standby screen has been up for 5 minutes with no game open, the PS5 turns fully off (the same as Power > Turn Off PS5), with an on-screen countdown first.
- **Never during a game**: any open game (including unknown homebrew) blocks the power-off, so unsaved progress is safe. Video apps don't block it.
- **Rest mode becomes power-off**: rest mode ends the jailbreak, so when the PS5 starts entering it, PS5 OLED Protector asks for a full power-off instead. Your TV and soundbar links over HDMI keep working as before.

### Built to coexist

- Waits for other home-screen mods (ZhiThemes) to load first after every boot or home-screen restart, then chains its frame hook after theirs instead of fighting over it.
- Re-injects itself automatically if the home screen restarts.
- Loading a newer version takes over from the running one: no reboot, no killed processes.
- Never writes files from inside the home screen: the payload and its module talk over a local socket.

### Extras

- **SmartTube storage fix**: SmartTube keeps every thumbnail forever, and a few thousand tiny files fill its storage until settings stop saving. PS5 OLED Protector empties that cache when it passes 1500 files (can be turned off).
- **Status page**: open `http://<your-ps5-ip>:8110/` from your phone or PC to see what it's doing: standby state, last input, the open app, video detection and settings.

---

## Install

1. Download `ps5-oled-protector.elf` from the [latest release](../../releases/latest).
2. Send it to your PS5 with your payload loader (for example **Payload Manager**: upload it, then load it).
3. A notification says **PS5 OLED Protector loaded**. That's it.

**Load it on every boot.** Add it to your loader's autoload list. If you use ZhiThemes, put PS5 OLED Protector **after** it (PS5 OLED Protector waits for ZhiThemes anyway, but this keeps boot tidy).

**Turn off the PS5's own rest timers** (Settings > System > Power Saving > Set Time Until PS5 Enters Rest Mode: *Don't Put in Rest Mode* for both), so rest mode is only ever reached by accident, and caught.

### Updating

Load the new `ps5-oled-protector.elf`. The running copy hands over to it automatically.

### Pausing or removing it

- **Pause** (no standby screen, no idle power-off): open `http://<ps5-ip>:8110/pause`, or create the file `/data/standby/off`. Resume with `/resume` or by deleting the file. Rest-to-off stays active while paused.
- **Remove**: take it out of your autoload list and restart the PS5.

---

## Settings

Settings live in `/data/standby/config.ini`, created on first start. Edit it with any PS5 file manager; changes apply within a few seconds, no reload needed.

| Setting | Default | What it does |
|---|---|---|
| `idle` | `60` | Seconds without input before the standby screen shows (Home, apps, video apps) |
| `game_idle` | `180` | The same while a game is open (game cutscenes can't be detected) |
| `power_off` | `300` | Seconds the standby screen shows before the PS5 turns off. `0` = never. Never while a game is open |
| `warn` | `30` | Countdown shown on the standby screen before turning off |
| `rest_to_off` | `1` | `1` = when the PS5 starts going into rest mode, turn it off instead |
| `smarttube_thumbs` | `1` | `1` = empty SmartTube's thumbnail cache when it passes 1500 files |
| `media_apps` | SmartTube, Stremio Plus, YouTube, YTMS | Title IDs of video apps. Everything else that runs as an app counts as a game (no power-off) |

Files:

| Path | What |
|---|---|
| `/data/standby/config.ini` | Settings |
| `/data/standby/off` | Exists = paused |
| `/data/standby/standby.log` | Log (rotates at 512 KB) |
| `http://<ps5-ip>:8110/` | Status page (`/pause`, `/resume`, `/quit`) |

---

## For developers

PS5 OLED Protector is two programs in one ELF:

- **`ps5-oled-protector.elf`** (the payload, `src/standby_daemon.cpp`): injects the module, decides the idle time, detects video and games, runs the power-off countdown and the rest-to-off guard, serves the status page.
- **`standby_shellui.elf`** (embedded, `src/standby_shellui.cpp`): runs inside SceShellUI, the only process that can read the controller over a game and draw above every app. It detours `Sce.PlayStation.PUI.Application.Update` for a per-frame tick, reads the pad on its own handle and draws the standby screen with ShellUI's own UI2 widgets on the `SystemOverlay` layer.

They talk over UDP on `127.0.0.1` (ports 9077 and 9078). The decision logic (settings, game rules, power-off steps, player log parsing) is in `src/standby_logic.hpp` with host tests in `tests/`.

### Building

Linux or WSL, with the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) and an OnionHEN source tree (the injector, process and detour libraries). The OnionHEN tree inside [ZhiThemes](https://github.com/itsRealZhi/ZhiThemes) (`src/`) works:

```bash
git clone --depth 1 --branch v0.1.1-alpha https://github.com/itsRealZhi/ZhiThemes.git ~/zhithemes
ONIONHEN=~/zhithemes/src PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk tools/build.sh   # -> dist/ps5-oled-protector.elf
c++ -std=c++20 -Wall -I src tests/test_logic.cpp -o /tmp/t && /tmp/t            # host tests
```

---

## Support

If PS5 OLED Protector saves your OLED, the easiest way to help is to **star the repo** (the **Star** button at the top right of this page). It is free, takes one tap, and helps other PS5 owners find it.

You can also support development here:

<a href="https://ko-fi.com/camdendk"><img src="https://ko-fi.com/img/githubbutton_sm.svg" alt="Support me on Ko-fi"></a> <a href="https://buymeacoffee.com/camdendk"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me a Coffee" height="30"></a>

> **Found a bug?** [Open a bug report](https://github.com/CamdenDk/ps5-oled-protector/issues/new/choose). **Questions, ideas or feedback?** [Join the Discussions](https://github.com/CamdenDk/ps5-oled-protector/discussions).

## Credits

- **[LiveShell](https://github.com/ZiZc3/LiveShell)** by ZiZc3: the approach of a standalone payload that injects its own module into SceShellUI, waits for kstuff and other home-screen mods, and chains its `Application.Update` hook after theirs. GPL-3.0.
- **[OnionHEN](https://github.com/aydencharles/onionHEN)** by aydencharles and LightningMods: the ShellUI injector (NineS), process, platform and detour libraries PS5 OLED Protector links against, and the Mono UI approach. GPL-3.0.
- **[ZhiThemes](https://github.com/itsRealZhi/ZhiThemes)** by itsRealZhi: the OnionHEN source tree used to build, and the UI2 widget helpers the standby screen's drawing code was modelled on. GPL-3.0.
- **[PS5 payload SDK](https://github.com/ps5-payload-dev/sdk)** by John Törnblom and contributors: the toolchain.
- **[Playden](https://github.com/leolobato/playden-ps5)**'s homebrew UI code: the `scePadRead` sample layout.

## Disclaimer

PS5 OLED Protector is an independent community project. It is not affiliated with, endorsed by or supported by Sony Interactive Entertainment. PlayStation and PS5 are trademarks of their owners and are used here only to say which console this is for. All other app and project names belong to their authors. If you made one of the projects above and want the credit changed or removed, open an issue.

Use at your own risk. This runs code inside the PS5's home screen and can turn the console off. It never kills processes and never writes system files, but you are responsible for your console.
