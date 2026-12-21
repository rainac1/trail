# Trail

[English](README.md) | 中文

Windows 透明叠加层：提供连续单帧光标动态模糊（默认）与离散光标尾迹，完整保留帧内鼠标采样点而不丢弃中间运动信息，无需与 DWM 同步 vsync 节奏。

- **三种渲染模式**：`blur`（默认，单通 Slab-Clipped Multi-Tap Gather 动态模糊 + `.ani` 动态光标支持）、`array`（原版离散尾迹，尾随零分级亮度）与 `both`（共用单套 D3D11/DComp 设备与单次 `Commit`，离散尾迹在下、动态模糊在上）。
- **隐藏系统光标与安全恢复**：`blur` / `both` 模式默认隐藏标准系统光标并由叠加层完整绘制（静止为清晰 1-tap，移动为连续线性光积分），附带退出/异常恢复与轻量守护子进程，防止意外丢失光标；`array` 模式默认保留零延迟硬件光标。
- **多屏、混合 DPI 与动态拓扑**：全系统始终只维护一个叠加层窗口并跟随光标所在显示器移动；按屏通过 DirectComposition 帧统计被动监测 VRR / 持续掉帧（未隐藏系统光标时暂停并隐藏该屏叠加层，隐藏系统光标时仅清空拖影并保留清晰静止光标）。
- **色彩空间**：HDR / Windows 11 ACM 屏自动走线性 scRGB 合成，普通 SDR 屏在着色器/预烘焙阶段施加黑白双端点逆 gamma 补偿，无需读回桌面背景。

## 构建

前置：Windows 11（21H2 及以上）、Visual Studio 2022+（“使用 C++ 的桌面开发”工作负载，含 Windows 11 SDK `fxc.exe`）、CMake 3.16+。

```bat
build.bat            REM Release
build.bat Debug      REM Debug
```

产物：`build\trail.exe`（Ninja）或 `build\Release\trail.exe`（MSBuild）。HLSL 着色器在构建期由 `fxc.exe` 预编译嵌入，无运行时编译依赖。

## 配置与运行

支持 **可选 `trail.ini`**（位于 `trail.exe` 同目录）与 **命令行参数**，命令行参数覆盖 `trail.ini`。

```bat
build\trail.exe
build\trail.exe --mode both --blur-opacity 1.2 --log
build\trail.exe --mode array --sprites 96
build\trail.exe --restore-cursors
```

| 命令行参数 | `trail.ini` 键（`[Trail]`） | 默认值 | 说明 |
| --- | --- | --- | --- |
| `--mode <array\|blur\|both>` | `mode` | `blur` | 渲染模式 |
| `--hide-cursor` / `--no-hide-cursor` | `hide_cursor`（`auto`/`true`/`false`） | 随模式 | 显式指定优先；未指定时 `blur`/`both` 默认隐藏，`array` 默认不隐藏 |
| `--blur-opacity <val>` | `blur_opacity` | `1.0` | 动态模糊不透明度倍率（`0.0 ~ 8.0`，静止态自动钳制 `<= 1.0`） |
| `--window-scale <val>` | `window_scale` | `1.0` | 快门时间窗相对显示器单帧周期 `T_base` 的倍率（`0.1 ~ 4.0`，如 `0.5` ≈ 180° 快门） |
| `--sprites <n>` | `sprites` | `64` | 离散尾迹最多同时显示的精灵数（`1 ~ 512`） |
| `--opacity-base <val>` | `opacity_base` | `1.618` | 离散尾迹基于尾随零分级亮度的几何级数底数（`1.0 ~ 100.0`，`1` = 关闭分级） |
| `--log` | `log` | 关闭 | 开启诊断日志，写入 exe 同目录 `trail.log` |
| `--restore-cursors` | — | — | 立即执行 `SPI_SETCURSORS` 恢复系统光标并退出 |
| `--help` | — | — | 显示帮助信息 |

示例 `trail.ini`：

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

按 `Ctrl+Alt+Q` 退出（若热键已被占用则直接退出；不支持多实例同时运行）。

## 已知限制

- **自定义应用光标**：`SetSystemCursor` 仅隐藏标准 OEM 系统光标；部分应用/游戏自行创建的自定义光标仍会保留原样，叠加层会自动回退抓取绘制。
- **跨屏瞬间清空旧屏残影**：为避免在多个显示器上常驻置顶窗口拖慢视频合成，始终只维护一个跟随光标移动的叠加层窗口。
- **需要支持 DirectX 11 的显卡与开启的桌面合成**。
