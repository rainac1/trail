# Trail

English | [中文](README.zh-CN.md)

Windows transparent overlay rendering single-frame intra-frame cursor motion blur (default) and/or discrete cursor trails without dropping intermediate mouse samples and without synchronizing to DWM's vsync cadence.

- **Three rendering modes**: `blur` (default single-pass Slab-Clipped Multi-Tap Gather motion blur with `.ani` animated cursor playback), `array` (original discrete cursor trail with trailing-zero geometric opacity), and `both` (shared D3D11/DComp device and single `Commit`, with `array` underneath and `blur` on top).
- **Safe system cursor hiding**: `blur` and `both` hide standard OEM system cursors by default and render the cursor cleanly via the overlay (crisp 1-tap at rest, continuous linear-light integral while moving). Original static/animated cursors are backed up before replacement, with restore safeguards on exit, `atexit`, unhandled exceptions, console Ctrl signals, and a lightweight watchdog child process (`--restore-cursors` is also available for manual recovery). `array` leaves the hardware cursor visible by default.
- **Multi-monitor, mixed DPI, and dynamic topology**: Maintains a single overlay window following the cursor across monitors. Per-monitor DirectComposition frame statistics passively detect VRR or sustained drops: when the system cursor is visible the overlay hides on the paused monitor; when hidden, the blur trail clears to a crisp stationary cursor so the pointer never disappears.
- **Color management**: HDR / Windows 11 ACM monitors blend natively in linear scRGB; SDR monitors apply two-endpoint inverse-gamma compensation directly in the shader/bake pass without desktop readback.

## Build

Prerequisites: Windows 11 (21H2+), Visual Studio 2022+ ("Desktop development with C++" workload with Windows 11 SDK including `fxc.exe`), CMake 3.16+.

```bat
build.bat            REM Release
build.bat Debug      REM Debug
```

Output: `build\trail.exe` (Ninja) or `build\Release\trail.exe` (MSBuild). HLSL shaders are precompiled at build time with `fxc.exe` and embedded into the binary.

## Configuration & Run

Supports an **optional `trail.ini`** next to `trail.exe` and **CLI flags** (CLI overrides `trail.ini`).

```bat
build\trail.exe
build\trail.exe --mode both --blur-opacity 1.2 --log
build\trail.exe --mode array --sprites 96
build\trail.exe --restore-cursors
```

| CLI Flag | `trail.ini` Key (`[Trail]`) | Default | Description |
| --- | --- | --- | --- |
| `--mode <array\|blur\|both>` | `mode` | `blur` | Rendering mode |
| `--hide-cursor` / `--no-hide-cursor` | `hide_cursor` (`auto`/`true`/`false`) | per mode | Explicit flag wins; default on in `blur`/`both`, off in `array` |
| `--blur-opacity <val>` | `blur_opacity` | `1.0` | Motion blur opacity multiplier (`0.0..8.0`, clamped `<= 1.0` when stationary) |
| `--window-scale <val>` | `window_scale` | `1.0` | Shutter window multiplier vs monitor frame period `T_base` (`0.1..4.0`) |
| `--sprites <n>` | `sprites` | `64` | Max concurrently visible discrete trail sprites (`1..512`) |
| `--opacity-base <val>` | `opacity_base` | `1.618` | Trailing-zero geometric opacity base (`1.0..100.0`, `1` disables) |
| `--log` | `log` | off | Write diagnostic log to `trail.log` next to `trail.exe` |
| `--restore-cursors` | — | — | Immediately restore system cursors via `SPI_SETCURSORS` and exit |
| `--help` | — | — | Show help text |

Example `trail.ini`:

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

Press `Ctrl+Alt+Q` to quit (exits immediately if the hotkey is already registered; single-instance only).

## Known Limitations

- **Custom application cursors**: `SetSystemCursor` only replaces standard OEM system cursors; custom cursors created by apps/games remain visible while the overlay falls back to capturing them.
- **Brief clear on monitor switch**: Only one overlay window follows the cursor to avoid pinning fullscreen topmost windows on idle monitors.
- **Requires DirectX 11 hardware GPU and Desktop Window Manager composition enabled**.
