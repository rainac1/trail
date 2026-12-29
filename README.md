# Trail

English | [中文](README.zh-CN.md)

Trail adds motion blur or discrete multi-copy trails to your mouse cursor on Windows 11. It tracks mouse movement even between monitor refreshes, so fast pointer flicks stay easy to follow.

## Features

- **Motion blur (default):** Blends the cursor continuously along its path as you move, and stays crisp when it stops.
- **Discrete cursor trail:** Optionally places multiple cursor copies along the path moved within the latest refresh interval (`array` mode), with either alternating or uniform opacity. You can also layer both effects together (`both` mode).
- **Safe system cursor handling:** In blur modes, Trail hides the standard Windows pointer to avoid showing a double cursor, and restores it automatically when you quit (including after unexpected exits), enter UAC or lock screens, or hover over system overlays such as the Start menu, search, notification center, or Task Manager.
- **Multi-monitor & HDR support:** Follows the pointer across monitors with different resolutions, scaling, and refresh rates, keeping brightness and transparency accurate on both HDR and standard SDR displays.
- **Automatic pause on unstable displays:** Pauses trail effects on a monitor during variable refresh rate (VRR) shifts or sustained frame drops. When the standard pointer is hidden, Trail keeps showing a crisp stationary cursor so you never lose sight of it.

## Quick Start

1. Download or [build](#building-from-source) `trail.exe`.
2. Double-click `trail.exe` to start.
   - Trail runs quietly in the background with no main window, showing a system tray icon that dynamically mirrors the current pointer image (including animated `.ani` frames).
   - Only one instance can run at a time.
3. Right-click the tray icon to toggle the effect, switch modes, restore system cursors, open the config folder, toggle Run at Startup, or exit; you can also press **`Ctrl+Alt+Q`** to quit and restore your normal Windows pointer.

> **Requirements:** Windows 11 (21H2 or later) and a DirectX 11-capable graphics card.

## Modes

Choose how the cursor trail looks using `mode` in `trail.ini` or `--mode` on the command line:

| Mode | Effect | Default System Pointer |
| --- | --- | --- |
| `blur` *(default)* | Continuous, camera-like motion blur along the cursor's path. | Hidden (Trail draws both the crisp cursor and its blur) |
| `array` | Discrete cursor copies placed at each sampled point within the latest refresh interval (not faded over time). | Visible |
| `both` | Continuous motion blur layered on top of discrete cursor copies. | Hidden |

## Configuration

Trail works right out of the box with no setup. If you want to customize it, you can use **either** a config file or command-line options (command-line options take priority).

### Option 1: Config file (`trail.ini`)

Create a text file named `trail.ini` in the same folder as `trail.exe`:

```ini
[Trail]
mode=blur
hide_cursor=auto
blur_opacity=1.0
window_scale=1.0
sprites=64
opacity_base=1.618
log=false
```

### Option 2: Command-line options

Launch `trail.exe` from a terminal or a Windows shortcut with any combination of flags:

```bat
trail.exe --mode both --blur-opacity 1.2
trail.exe --mode array --sprites 96
trail.exe --restore-cursors
```

### All Settings

| Command-line flag | `trail.ini` key | Default | What it does |
| --- | --- | --- | --- |
| `--mode <blur\|array\|both>` | `mode` | `blur` | Visual style (see [Modes](#modes)). |
| `--hide-cursor` / `--no-hide-cursor` | `hide_cursor` (`auto` / `true` / `false`) | `auto` | Whether to hide the standard Windows pointer. `auto` hides it in `blur`/`both` and keeps it visible in `array`. |
| `--blur-opacity <num>` | `blur_opacity` | `1.0` | How strong the motion blur streak looks (`0.0`–`8.0`). `1.0` is natural; higher values make fast streaks more prominent without changing the stationary cursor's opacity above normal. |
| `--window-scale <num>` | `window_scale` | `1.0` | Length of the motion blur relative to one monitor refresh (`0.1`–`4.0`). Smaller values (e.g. `0.5`) give a shorter, tighter blur; larger values make streaks longer. |
| `--sprites <num>` | `sprites` | `64` | Maximum number of cursor copies shown at once in `array`/`both` mode (`1`–`512`). |
| `--opacity-base <num>` | `opacity_base` | `1.618` | Controls opacity contrast among copies in `array`/`both` mode (`1.0`–`100.0`). Gives copies a repeating pattern of stronger and fainter opacity; set to `1.0` to draw all copies at full opacity. |
| `--log` | `log` | `false` | Writes diagnostic info to `trail.log` next to `trail.exe` (useful for troubleshooting). |
| `--restore-cursors` | — | — | Immediately restores default Windows pointers and exits. |
| `--help` | — | — | Prints the command-line help message and exits. |

## Notes & Troubleshooting

- **Missing or stuck pointer:** Trail restores your normal pointers automatically on exit or crash, and you can safely recover them at any time by running:
  ```bat
  trail.exe --restore-cursors
  ```
- **Tray icon and menu:** Right-click the tray icon to open the menu (left-click does nothing). The icon mirrors your active cursor and animated frames, and shows a dimmed icon with a pause badge when paused. Switching modes from the tray applies to the current session only and does not overwrite `trail.ini`.
- **Shortcut conflict:** If `Ctrl+Alt+Q` is already used by another app, Trail displays a message and exits instead of starting.
- **Custom app or game cursors:** Trail can only hide standard Windows pointers. Apps or games that draw their own custom pointer may keep displaying it alongside the overlay trail.
- **Switching between monitors:** The trail clears briefly when you cross to another screen to avoid keeping extra overlays active on idle monitors.

## Building from Source

If you do not have a prebuilt `trail.exe`, you can build it yourself:

- **Tools needed:** Visual Studio 2022 or newer (with the *"Desktop development with C++"* workload and Windows 11 SDK) and CMake 3.16 or newer.
- **Build:**
  ```bat
  build.bat            REM Release build
  build.bat Debug      REM Debug build
  ```
- **Output:** `build\trail.exe` (or `build\Release\trail.exe` if Ninja is not installed).
