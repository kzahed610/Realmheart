<p align="center">
  <img src="assets/Realmheart-Icons/realmheart-icon.png" alt="Realmheart sigil — anime-inspired Linux desktop shell logo" width="128" />
</p>

<h1 align="center">Realmheart</h1>

<p align="center">
  <strong>A lightweight, native Linux desktop shell for Hyprland.</strong><br />
  Bar, launcher, lock screen, notifications, sidebar, and wallpaper engine —
  one C++20 / GTK 4 Wayland process instead of six separate tools.<br />
  Anime-inspired visuals from <em>The Beginning After the End</em> (TBATE).
</p>

<p align="center">
  <img alt="License: GPL-3.0" src="https://img.shields.io/badge/license-GPL--3.0-blue?style=flat-square" />
  <img alt="Current Hyprland version: 0.57.x (0.56.1 or newer supported)" src="https://img.shields.io/badge/Hyprland-0.57.x%20current-58E1FF?style=flat-square" />
  <img alt="Built with C++20 and GTK 4 on Wayland" src="https://img.shields.io/badge/C%2B%2B20%20%C2%B7%20GTK%204%20%C2%B7%20Wayland-native-7FE719?style=flat-square" />
  <img alt="Status: active development" src="https://img.shields.io/badge/status-active%20development-C084FC?style=flat-square" />
</p>

Realmheart is a lightweight desktop shell for Hyprland on Linux. It replaces
the usual separate tools — status bar, launcher, lock screen, notification
daemon, wallpaper tool, and session menus — with a single native C++20/GTK 4
program on Wayland, dressed in the gold-and-violet aesthetic of *The Beginning
After the End*.

It's an anime-inspired shell built for anime fans who also care about idle
RAM: **the whole desktop idles at about 95 MB.** Right after login it may
briefly use more while surfaces load (into the 200 MB range) — that settles
down quickly and is nothing to worry about.

| At a glance | |
| --- | --- |
| **Platform** | Arch Linux / CachyOS (first-class), Wayland |
| **Compositor** | Hyprland 0.57.x — the current version Realmheart is developed on (0.56.1+ also supported) |
| **Stack** | C++20 · GTK 4 · gtk4-layer-shell · native Wayland/EGL wallpaper renderer |
| **Footprint** | **About 95 MB of RAM at idle** for the whole desktop — see Measurements |
| **License** | GPL-3.0 |

## Screenshots

| Realmheart status bar and control panel on Hyprland | Hyprland app launcher with calculator, clipboard history, and emoji search |
| --- | --- |
| ![Realmheart Hyprland status bar and sidebar control panel](assets/Showcase/Screenshots/TaskbarAndSidebar.png) | ![Realmheart Hyprland app launcher](assets/Showcase/Screenshots/AppLauncher.png) |

| Workspace overview with window previews | Wallpaper switcher carousel |
| --- | --- |
| ![Realmheart Hyprland workspace overview](assets/Showcase/Screenshots/WorkspaceOverview.png) | ![Realmheart wallpaper switcher carousel](assets/Showcase/Screenshots/WallpaperSwitcher.png) |

| Animated power menu scene | Broken Seal lock screen across all monitors |
| --- | --- |
| ![Realmheart animated power menu scene](assets/Showcase/Screenshots/PowerMenu.png) | ![Realmheart lock screen on Linux](assets/Showcase/Screenshots/Lockscreen.png) |

| Acclorite voice assistant in the Realmheart widget | |
| --- | --- |
| ![Acclorite voice assistant widget](assets/Showcase/Screenshots/Acclorite.png) | |

[![Watch the Realmheart showcase video](assets/Showcase/Screenshots/TaskbarAndSidebar.png)](https://github.com/user-attachments/assets/7a4f294e-061e-41c6-a602-48dc6807f34d)

▶ **Showcase video** — the bar, launcher, wallpaper engine, power menu, and Acclorite voice assistant in motion.

## Quick start

**Requirements:** Arch/CachyOS with Wayland + Hyprland **0.57.x** — the current
version Realmheart is developed and validated on. Older 0.56.x (0.56.1+) is
still supported, but the newest features may not work correctly there.
Realmheart ships its own Hyprland Lua configuration and owns the Hyprland config tree
(preserving `hypr/custom/`), so expect a fresh Hyprland session after install.

```bash
cd ~
git clone https://github.com/kzahed610/Realmheart.git
cd Realmheart

# Preview the full install plan first — never run the installer with sudo
python3 installer/realmheart_installer.py --dry-run install

# Install (builds as your normal user; installs missing Arch packages if READY)
python3 installer/realmheart_installer.py --install-dependencies install
```

Then start a **fresh Hyprland session** — the installer deliberately reports
`pending_session_restart` rather than claiming the new shell is live before a
fresh session proves it. Recovery, uninstall previews, and the built-in
**Realmheart Doctor** health check are documented in
[`installer/README.md`](installer/README.md).

> ⚠️ `realmheart-fx.so`, the compositor plugin behind window transitions and
> the lock/power presentation, is **required** and ABI-coupled to Hyprland —
> it must be rebuilt after every Hyprland update. If CMake reports
> `Realmheart FX plugin disabled`, treat the build as incomplete, not optional.

## Features

| Surface | What it does |
| --- | --- |
| **Acclorite voice & proactivity (optional)** | Opt-in voice assistant with offline wake word, local (Standard) or real-time (Live) speech, and permission-based proactive check-ins it learns during guided onboarding. See [Acclorite](#acclorite-voice--proactivity-optional). |
| **Status bar** | One output-aware bar per monitor: clock, workspace runes with previews, system monitor, media controls, battery, network, notifications, quick notes. |
| **Launcher** | Monitor-local app search with usage-aware ranking and window focusing, plus calculator, fish command execution, clipboard history, and emoji search. |
| **Control panel** | Per-monitor Wi-Fi, Bluetooth, volume, brightness, Night Light, power profiles, GameMode, and notification history. |
| **Lock screen** | Custom "Broken Seal" surfaces on every output with real PAM authentication; `hyprlock` is only a fail-closed fallback. |
| **Power menu** | Output-local fullscreen animated scene — lock, suspend, logout, reboot, power-off — composed correctly from 16:9 up to super-ultrawide. |
| **Wallpaper engine** | Native Wayland/EGL renderer: per-output wallpapers, connector-based persistence, hotplug handling, output-aware cropping, smooth transitions. Changing wallpaper regenerates theme colors. |
| **Wallpaper switcher** | Carousel overlay to cycle and preview wallpapers; applies to the monitor it was opened on. |
| **Notifications** | D-Bus server with transient toasts, unread state, and persistent history. |
| **Utilities** | Screenshots, region capture, screen recording, brightness/volume OSDs. |
| **Hyprland FX plugin** | Required compositor-side rendering for transitions and the lock/power presentation. |

## Why Realmheart?

- **One native process for the whole desktop.** Bar, launcher, lock screen,
  notifications, and wallpaper share one Wayland/EGL stack — which is why the
  whole desktop's footprint below is modest next to a browser-based shell.
- **True multi-monitor, not stretched single-monitor.** Every output gets its
  own layout density (chosen by logical short edge), assets, wallpaper, and
  output-bound surfaces. 1080p, 1440p, 4K, ultrawide, super-ultrawide, mixed
  resolutions, and mixed DPI are all supported layouts.
- **It replaces a stack, not a widget.** If your current setup is
  Waybar + launcher + lock screen + notification daemon + wallpaper tool +
  power menu script, Realmheart is that entire list as one program.

## Measurements

Measured December 2026 on an 8 GB laptop at 1080p:

| | |
| --- | --- |
| **RAM at idle (whole desktop)** | **About 95 MB** |
| **CPU at idle** | **Under 1%** of one core |

That's the shell plus the wallpaper renderer together, with nothing open —
the number that matters in day-to-day use. Right after login the usage may
briefly be higher (into the 200 MB range) while surfaces are still loading;
it settles down on its own within a few minutes, so don't let the first
moments fool you.

## Dependencies

**Build** (Arch/CachyOS):

```bash
sudo pacman -S --needed \
  base-devel cmake ninja pkgconf gtest sqlite \
  gtk4 gtk4-layer-shell glib2 gdk-pixbuf2 \
  libjpeg-turbo libepoxy \
  wayland wayland-protocols wlr-protocols mesa
```

The FX plugin also needs Hyprland's development files via `pkg-config`
(normally provided by the Hyprland/Mesa packages on Arch/CachyOS):
`pkg-config --exists hyprland glesv2`.

**Runtime:** `hyprctl`, `brightnessctl`, `wpctl`, `nmcli`, `bluetoothctl`,
`powerprofilesctl`, `matugen` (4.x).
**Optional but recommended:** `grim`+`slurp` (screenshots), `wl-clipboard`+`cliphist`
(clipboard history), `wf-recorder` (recording), `hyprlock` (lock fallback),
`hypridle` (idle), `hyprsunset` (Night Light).

| Compatibility | Details |
| --- | --- |
| Hyprland | **0.57.x current** — the version Realmheart is developed and validated on; 0.56.x (0.56.1+) supported, but newest features may not work correctly there |
| GTK / GLib | GTK 4.12+ (developed on 4.24), GLib 2.90 |
| gtk4-layer-shell | 1.3 |
| Matugen | 4.x (wallpaper-driven theme generation) |
| Acclorite UI | Developed/tested at 1080p so far; other resolutions unvalidated |

## Acclorite voice & proactivity (optional)

Acclorite is Realmheart's built-in voice assistant: it lives in the
widget, listens for a wake word, talks with you, and hands real work
to a locally installed [Hermes Agent](https://github.com/NousResearch/hermes-agent) —
files, apps, web, tools. Without Hermes there is no brain behind it.
Everything is opt-in and off by default (microphone consent is
explicit in Settings).

> **Resolution note:** Acclorite (widget, panel, and voice strip) has
> been developed and tested **only on a 1080p monitor** so far. It
> works elsewhere in principle, but layouts there are unvalidated.

### Two ways to talk

- **Live (real-time voice):** speech-to-speech via Google's Gemini
  Live API (`gemini-4-live` by default) — interrupt freely, no
  push-to-talk. Acclorite delegates anything needing actions,
  files, the web, or deeper memory to Hermes and speaks the results
  back. It confirms first when your intent sounds ambiguous,
  fragmented, or garbled, and it steers or cancels running work
  the moment you correct it — it never claims something happened
  without a tool call behind it. Control words (**mute**, **wait**,
  **new session**, **cancel that**) are handled locally and
  instantly, never argued with the model. Live sessions resume
  with memory: the model is re-seeded from your transcript and
  summary at every start, including after rotations and suspends.
- **Standard (local pipeline):** wake word → on-device speech-to-text
  (Parakeet) → Hermes → on-device text-to-speech (Pocket TTS). The
  voice pipeline itself runs locally; if your Hermes backend is a
  cloud model, that traffic goes to your provider as usual.

The wake word is detected **on-device** by a small sherpa-onnx
keyword model (wake phrase configurable; "Hey Hermes" by default) —
no audio leaves the machine just to wait for it. Legitimate
corrections steer the running task instead of starting over, and
anything the agent wants to *show* you (tables, graphs, briefings)
opens on the Acclorite Panel alongside the conversation.

**Disclosure for Live mode:** microphone audio, live transcripts,
the epoch summary, and the generated profile are sent to Google's
Gemini Live API. On Google's free tier, API inputs may be used to
improve Google's products. Use Standard mode for anything private.
Live history can be viewed, pruned, or cleared at any time in
Settings; the generated profile is kept when history is cleared.

### Proactivity (opt-in, set up during onboarding)

With your permission, Acclorite can check in first instead of only
waiting for you. Setup is a guided spoken onboarding that explains
every stage before it happens:

1. **Denylist first** — what the system must never look at
   (password managers, credential files, chat history…), because
   nothing is collected before that boundary exists.
2. **Mechanical sweep** — a metadata-only pattern scan (file names,
   timestamps, activity hours; never contents) to predict your
   daily rhythm for correction.
3. **Session review (optional)** — a one-time look back over past
   Hermes conversations (window and model are your choice in setup)
   to rescue dropped threads and open questions; you confirm or
   dismiss each candidate, nothing is acted on unprompted.
4. **Guardrails** — window-title recording, what may happen without
   asking vs. what always needs approval, daily AI-call budget,
   log retention, and which kinds of automations the agent may
   create (each explained before you choose).

After onboarding: **heartbeats** wake the agent after ~30 minutes
of *Hermes* idle (its own LLM quiet, not yours) to check pending
items, capped per day; a **boot briefing** greets the first session
of the day (held until onboarding completes); session mining feeds
a reviewable notes store, never silent agendas. Anything
consequential waits for your tap in the approvals popup.

### Setup & routing

The installer walks you through voice setup per feature: pick
local or cloud models at every step (speech-to-text, text-to-speech,
Live endpoint — custom endpoints included), see sizes/RAM disclosed
up front, run a warned live test, then post-setup verification.

**Routing tip (laptop users):** the best-sounding setup is a close-talk
microphone paired with a *separate* speaker — e.g. a Bluetooth headset's
mic with the laptop's built-in speakers. Your voice stays loud and close
while playback stays far from the mic, so echo largely disappears
acoustically (built-in echo cancellation and gating help further).
Bluetooth headsets used for both mic and playback fall back to 8 kHz
hands-free audio, which sounds like an old phone call. To pin devices
per user (find names with `pactl list sources short` /
`pactl list sinks short`):

```bash
systemctl --user set-environment \
  REALMHEART_VOICE_SOURCE=<headset source> \
  REALMHEART_LIVE_SINK=<laptop speaker sink>
systemctl --user restart realmheart.service
# Undo: systemctl --user unset-environment REALMHEART_VOICE_SOURCE REALMHEART_LIVE_SINK
```

With no overrides, Live follows your system default input/output devices
(headphones when connected, built-in otherwise).

## Developer build

```bash
rm -rf build-hybrid
cmake -S . -B build-hybrid -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DREALMHEART_ENABLE_NATIVE_WALLPAPER=ON \
  -DBUILD_TESTING=ON
cmake --build build-hybrid -j"$(nproc)"
ctest --test-dir build-hybrid --output-on-failure
```

A running installed shell can be controlled without restarting the session:
`realmheart --command <name>`. Use a clean build tree — CMake refuses caches
from a different source checkout because source-root paths are compiled into
the runtime.

## Roadmap

Rough order, no dates:

- More widgets.
- A settings overlay for Realmheart and general system behaviour, partly
  aimed at people switching from Windows. Least certain item on the list.

It's a hobby project; the roadmap bends toward whatever turns out to be fun
to build.

## FAQ

**Is Realmheart a Quickshell alternative?** Yes — if you want an all-in-one
Hyprland shell without QML, Realmheart does the same job in native C++/GTK4.
It is Hyprland-only, where Quickshell targets more compositors.

**Is it a Waybar alternative?** Waybar is only the bar; Realmheart also
replaces the launcher, lock screen, notification daemon, wallpaper tool, and
power menu in the same process.

**Does it work on GNOME, KDE, or Sway?** No. Realmheart is built specifically
for Hyprland on Wayland, and the FX plugin requires Hyprland's plugin ABI.

**Which distros are supported?** Arch Linux and CachyOS are first-class today.

**How much RAM does it use?** See [Measurements](#measurements) — tens of
megabytes at idle for the whole desktop, measured rather than estimated.

## Notes

- Licensed under the GPL-3.0. See [LICENSE](LICENSE).
- The `plugins/realmheart-fx/` plugin is ABI-coupled to Hyprland and must be
  rebuilt after Hyprland updates.
- Unofficial fan project inspired by *The Beginning After the End* — not
  affiliated with the creators or rights holders.

---

<p align="center">
  <strong>Realmheart</strong><br />
  Native where it matters. Excessive where it counts.
</p>
