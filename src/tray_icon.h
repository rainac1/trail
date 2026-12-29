#pragma once
#include <windows.h>

#include <cstdint>
#include <vector>

#include "config.h"
#include "cursor_texture.h"

enum class TrayAction {
  None,
  ToggleEnabled,
  SetModeBlur,
  SetModeArray,
  SetModeBoth,
  RestoreCursors,
  OpenConfigDir,
  ToggleAutoStart,
  Exit,
};

struct TrayState {
  bool enabled = true;
  TrailMode mode = TrailMode::Blur;
};

struct TrayCallbacks {
  void* userData = nullptr;
  TrayState (*getState)(void* userData) = nullptr;
  void (*onMenuOpening)(void* userData) = nullptr;
  void (*onMenuClosed)(void* userData, TrayAction action) = nullptr;
};

// 系统托盘图标与右键菜单（独立隐藏 WS_POPUP 窗口 + NOTIFYICON_VERSION_4）。
//   - 动态使用当前活动指针图像作为图标，支持 .ani 多帧动画播放（按全帧联合包围盒居中缩放）。
//   - 暂停态显示低不透明度 + 右下角暂停角标图标，保证黑白单色指针也能一眼区分状态。
//   - 左键无功能，仅右键弹出菜单；监听 TaskbarCreated 在 Explorer 重启后自动重建。
class TrayIcon {
 public:
  TrayIcon() = default;
  ~TrayIcon();

  TrayIcon(const TrayIcon&) = delete;
  TrayIcon& operator=(const TrayIcon&) = delete;

  bool Create(HINSTANCE hInstance, uint64_t qpcFreq, const TrayCallbacks& callbacks);
  void Destroy();
  bool created() const { return hwnd_ != nullptr; }

  // 更新启用/暂停状态与当前模式（切换对应图标态与 Tooltip）。
  void SetState(bool enabled, TrailMode mode);

  // 更新动态图标的光标帧序列（静态 1 帧或多帧 .ani）。
  void SetCursorAnimation(const CursorAnimation& anim, uint64_t now);

  // 动画帧调度（复用主循环高分辨率定时器，暂停态或单帧静态光标返回 0）。
  uint64_t NextFrameQpc() const;
  bool AdvanceFrame(uint64_t now);

  // 开机自启（HKCU\Software\Microsoft\CurrentVersion\Run\Trail）。
  static bool IsAutoStartEnabled();
  static bool SetAutoStartEnabled(bool enable);

  // 在资源管理器中打开 trail.exe 所在配置目录。
  static bool OpenExeDirectory();

 private:
  struct IconFrame {
    HICON enabledIcon = nullptr;
    HICON disabledIcon = nullptr;
    uint32_t durationMs = 0;
  };

  static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

  bool AddNotifyIcon();
  void RemoveNotifyIcon();
  bool UpdateNotifyIcon(UINT flags);
  void FormatTooltip(wchar_t out[128]) const;
  void ClearFrames();
  HICON CurrentIcon() const;
  void ShowContextMenu(POINT anchor);
  uint64_t MsToTicks(uint32_t ms) const;

  HWND hwnd_ = nullptr;
  HINSTANCE instance_ = nullptr;
  UINT msgTaskbarCreated_ = 0;
  uint64_t qpcFreq_ = 0;
  TrayCallbacks callbacks_{};

  bool iconAdded_ = false;
  bool enabled_ = true;
  TrailMode mode_ = TrailMode::Blur;

  int iconSize_ = 32;
  HICON fallbackEnabled_ = nullptr;
  HICON fallbackDisabled_ = nullptr;
  std::vector<IconFrame> frames_;
  size_t frameIdx_ = 0;
  uint64_t nextFrameQpc_ = 0;
};
