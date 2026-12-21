#pragma once
#include <windows.h>

#include <cstdint>

enum class TrailMode {
  Array,  // 原版离散光标尾迹（OverlayRenderer）
  Blur,   // 单通 Gather 动态模糊（BlurRenderer，默认）
  Both,   // 叠加：离散尾迹在下，动态模糊在上
};

struct AppConfig {
  TrailMode mode = TrailMode::Blur;
  // -1 = 随模式自动（blur/both 默认隐藏系统光标，array 默认不隐藏）；0 = 强制不隐藏；1 = 强制隐藏
  int hideCursorOverride = -1;

  // 动态模糊参数（blur / both 模式生效）
  double blurOpacity = 1.0;  // [0.0, 8.0]
  double windowScale = 1.0;  // [0.1, 4.0]

  // 离散尾迹参数（array / both 模式生效）
  int maxSprites = 64;        // [1, 512]
  double opacityBase = 1.618; // [1.0, 100.0]

  // 通用与特殊模式
  bool enableLog = false;
  bool showHelp = false;
  bool restoreCursors = false;
  bool watchParent = false;
  DWORD parentPid = 0;
  wchar_t watchEvent[96]{};

  // 诊断元数据
  bool loadedIni = false;
  wchar_t iniPath[MAX_PATH]{};

  bool usesArray() const { return mode == TrailMode::Array || mode == TrailMode::Both; }
  bool usesBlur() const { return mode == TrailMode::Blur || mode == TrailMode::Both; }
  bool hideSystemCursor() const {
    if (hideCursorOverride == 0) return false;
    if (hideCursorOverride == 1) return true;
    return usesBlur();  // blur / both 默认隐藏系统光标，array 默认不隐藏
  }
  const wchar_t* modeName() const {
    switch (mode) {
      case TrailMode::Array:
        return L"array";
      case TrailMode::Both:
        return L"both";
      case TrailMode::Blur:
      default:
        return L"blur";
    }
  }
};

// 从 exe 同目录可选 trail.ini 加载默认配置，再应用命令行参数（CLI 覆盖 INI）。
void LoadAppConfig(int argc, wchar_t** argv, AppConfig& out);

// 在控制台打印帮助信息。
void PrintUsage();
