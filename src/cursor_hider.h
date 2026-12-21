#pragma once
#include <windows.h>

#include <unordered_map>
#include <vector>

#include "cursor_texture.h"

// 全局隐藏标准系统光标（用透明空光标替换 OEM 光标槽位），同时在替换前完整备份每个
// 标准光标的原始位图，以便渲染器在 GetCursorInfo() 返回已置空的句柄时仍能取得真实图形。
//
// 安全恢复策略：
//   - 退出、未捕获异常、控制台 Ctrl 信号时调用 Restore()（SPI_SETCURSORS，不写注册表）。
//   - 可选启动极轻量级守护子进程（trail.exe --watch-parent <pid>）：若主进程被强制终止，
//     守护进程立即唤醒并执行 SPI_SETCURSORS 恢复系统光标。
class SystemCursorHider {
 public:
  SystemCursorHider() = default;
  ~SystemCursorHider();

  SystemCursorHider(const SystemCursorHider&) = delete;
  SystemCursorHider& operator=(const SystemCursorHider&) = delete;

  // 在替换前抓取并备份所有标准系统光标，然后替换为全透明光标。
  bool Hide();

  // 恢复所有系统光标到系统默认/主题状态（幂等）。
  void Restore();

  // 当系统因解锁、主题/DPI 刷新、Explorer 重启或从 UAC 返回而重载了光标时，
  // 保留已缓存的原始光标位图，仅重新把透明光标写回 OEM 槽位。
  void ReapplyBlank();

  // 悬停在高于普通桌面窗口带的系统界面（开始菜单、通知中心、搜索、任务管理器等）时，
  // 临时恢复系统光标但不销毁备份与守护进程，离开后再由 Resume() 重新隐藏。
  void Suspend();
  void Resume();

  // 轻量检测 OCR_NORMAL 当前是否仍为我们的 32x32 全透明单色光标（兜底捕获静默重置）。
  bool IsBlankStillApplied() const;

  bool hidden() const { return hidden_; }
  bool suspended() const { return suspended_; }
  bool restoring() const { return restoring_; }
  bool isEffectivelyHidden() const { return hidden_ && !suspended_; }

  // 尝试获取 hCursor 对应的原始光标动画/位图（若是已隐藏的标准系统光标则返回缓存的
  // 原始帧序列，否则返回 false 表示需要调用方自行 CaptureCursorAnimation）。
  bool LookupOriginalAnimation(HCURSOR hCursor, CursorAnimation& out) const;

  // 判断 hCursor 是否为已被本类隐藏的标准系统光标句柄。
  bool IsReplacedSystemCursor(HCURSOR hCursor) const;

  // 全局急救恢复（无需实例，供异常处理器/退出钩子/CLI --restore-cursors 调用）。
  static void RestoreGlobal();

  // 守护子进程入口：等待父进程退出后若未被正常通知则执行 SPI_SETCURSORS。
  static int RunWatchdog(DWORD parentPid, const wchar_t* doneEventName);

 private:
  bool StartWatchdog();
  void StopWatchdog();

  bool hidden_ = false;
  bool suspended_ = false;
  bool restoring_ = false;
  HCURSOR blankCursor_ = nullptr;
  std::vector<UINT> replacedOemIds_;
  std::unordered_map<HCURSOR, CursorAnimation> originalAnims_;
  HANDLE watchdogProcess_ = nullptr;
  HANDLE watchdogDoneEvent_ = nullptr;
};
