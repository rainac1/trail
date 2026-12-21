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

  bool hidden() const { return hidden_; }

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
  HCURSOR blankCursor_ = nullptr;
  std::unordered_map<HCURSOR, CursorAnimation> originalAnims_;
  HANDLE watchdogProcess_ = nullptr;
  HANDLE watchdogDoneEvent_ = nullptr;
};
