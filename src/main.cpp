// 连续动态模糊鼠标叠加层（隐藏系统光标 + 滑动快门窗 + 无 vsync 同步）
//
// 变体标识由 BlurRenderer 实现决定（各分支独立对比）。
// 设计要点：
//   - 默认通过 SystemCursorHider 备份原始位图并隐藏标准系统光标，由本叠加层承担完整光标
//     渲染（静止时清晰 1-tap，移动时连续时间积分运动模糊）；配备退出钩子 + 异常恢复 +
//     轻量守护子进程防止意外丢失光标。
//   - 完全不与 DWM 同步 vsync 节奏：纯事件驱动（WH_MOUSE_LL + 高分辨率到期定时器）。
//   - 无需考虑 1kHz 以上回报率，每次消息唤醒即刻批量重绘最新滑窗以追求最低延迟与抖动。
#include <windows.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

#include "blur_renderer.h"
#include "cursor_hider.h"
#include "cursor_texture.h"
#include "diag.h"
#include "frame_guard.h"
#include "motion_blur_math.h"
#include "mouse_sample.h"

namespace {

constexpr UINT kQuitHotkeyId = 1;
constexpr UINT kHealthCheckMs = 500;
constexpr UINT kStatsIntervalMs = 2000;
constexpr UINT kCursorRetryMs = 100;
constexpr UINT kTopologyDebounceMs = 150;
constexpr UINT kRecreateInitialBackoffMs = 500;
constexpr UINT kRecreateMaxBackoffMs = 15000;
constexpr uint32_t kPendingCapacity = 256;
const wchar_t* const kWindowClass = L"TrailBlurOverlay";
const wchar_t* const kInstanceMutex = L"Local\\TrailOverlaySingleInstance";

enum class CreateOverlayStatus {
  Ok,
  HotkeyBusy,
  Failed,
};

BlurRenderer g_renderer;
DisplayGuardManager g_displayGuard;
SystemCursorHider g_cursorHider;
MotionBlur::SampleHistory g_history;

HCURSOR g_cursorHandle = nullptr;
uint64_t g_nextCursorRetryTicks = 0;
bool g_cursorCaptureFailureLogged = false;

bool g_hideSystemCursor = true;
double g_opacity = 1.0;
double g_windowScale = 1.0;

// ---- 输入状态（钩子与主循环同线程，无需锁）----
Sample g_pendingSamples[kPendingCapacity]{};
uint32_t g_pendingHead = 0;
uint32_t g_pendingCount = 0;

int g_lastCursorX = INT_MIN;
int g_lastCursorY = INT_MIN;
bool g_haveLastCursor = false;
bool g_cursorVisible = false;
bool g_needRenderStationary = false;  // 暂停态切换 / 光标形状变化时触发一次重绘

// ---- 叠加层窗口与活动显示器状态 ----
HWND g_hwnd = nullptr;
RECT g_windowRect{};
UINT g_windowDpi = 96;
int g_activeMonitor = -1;
bool g_windowVisible = false;
bool g_movingWindow = false;

bool g_topologyDirty = false;
uint64_t g_topologyRebuildAt = 0;

HHOOK g_mouseHook = nullptr;
bool g_mouseHookReady = false;
bool g_deviceLost = false;
bool g_tearingDownWindow = false;

uint64_t g_qpcFreq = 0;
HANDLE g_timer = nullptr;
uint64_t g_armedDeadline = 0;
HINSTANCE g_instance = nullptr;

// ---- 可选诊断统计（--log 时每 2s 输出一行）----
uint64_t g_statWindowStart = 0;
uint64_t g_statEvents = 0;
uint64_t g_statRenders = 0;
double g_statRasterUsSum = 0.0;
double g_statRasterUsMax = 0.0;
double g_statCommitUsSum = 0.0;
double g_statCommitUsMax = 0.0;
uint64_t g_statBboxSum = 0;
uint64_t g_statSegSum = 0;

uint64_t QpcNow() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<uint64_t>(t.QuadPart);
}

double TicksToUs(uint64_t ticks) {
  return static_cast<double>(ticks) * 1000000.0 / static_cast<double>(g_qpcFreq);
}

uint64_t MsToTicks(uint64_t ms) {
  return g_qpcFreq * ms / 1000ULL;
}

void PrintUsage() {
  if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN &&
      AttachConsole(ATTACH_PARENT_PROCESS)) {
    FILE* f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
  }
  wprintf(
      L"Trail Motion Blur (Gather + DComp Surface)\n"
      L"Usage: trail.exe [options]\n"
      L"  --opacity <val>       motion blur opacity multiplier (default 1.0)\n"
      L"  --window-scale <val>  shutter window scale vs frame period (default 1.0)\n"
      L"  --no-hide-cursor      keep system cursor visible\n"
      L"  --restore-cursors     restore default system cursors and exit\n"
      L"  --log                 write diagnostic log to trail.log next to trail.exe\n"
      L"  --help                show this help\n"
      L"Quit: Ctrl+Alt+Q\n");
}

const DisplayGuardManager::MonitorSlot* ActiveMonitorSlot() {
  if (g_activeMonitor < 0 || g_activeMonitor >= g_displayGuard.monitorCount()) return nullptr;
  return &g_displayGuard.monitor(g_activeMonitor);
}

bool ActiveMonitorPaused() {
  const auto* slot = ActiveMonitorSlot();
  return !slot || slot->guard.paused();
}

uint64_t ActiveWindowTicks() {
  const auto* slot = ActiveMonitorSlot();
  if (!slot) return g_qpcFreq / 60ULL;
  const double scaled = static_cast<double>(slot->guard.baselineTicks()) * g_windowScale;
  return (scaled > 1.0) ? static_cast<uint64_t>(scaled) : 1ULL;
}

HWND CreateOverlayWindow(const RECT& rect) {
  const int width = rect.right - rect.left;
  const int height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return nullptr;

  HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
                                  WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP,
                              kWindowClass, L"Trail Blur  (Ctrl+Alt+Q 退出)", WS_POPUP, rect.left,
                              rect.top, width, height, nullptr, nullptr, g_instance, nullptr);
  if (!hwnd) return nullptr;
  SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
  return hwnd;
}

void MoveAndShowOverlayWindow(const RECT& rect, UINT dpi) {
  if (!g_hwnd) return;
  const int width = rect.right - rect.left;
  const int height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;

  g_movingWindow = true;
  SetWindowPos(g_hwnd, HWND_TOPMOST, rect.left, rect.top, width, height,
               SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOREDRAW);
  g_movingWindow = false;

  g_windowRect = rect;
  g_windowDpi = dpi ? dpi : 96;
  g_windowVisible = true;
}

void HideCursorVisuals() {
  g_renderer.Hide();
  g_history.Clear();
  g_cursorVisible = false;
  g_haveLastCursor = false;
  g_lastCursorX = INT_MIN;
  g_lastCursorY = INT_MIN;
}

void SyncOverlayVisibility(bool shouldShow) {
  if (!g_hwnd) return;
  if (shouldShow) {
    if (!g_windowVisible) {
      const auto* slot = ActiveMonitorSlot();
      if (slot) MoveAndShowOverlayWindow(slot->desc.rect, slot->desc.dpi);
    }
  } else {
    HideCursorVisuals();
    if (g_windowVisible) {
      ShowWindow(g_hwnd, SW_HIDE);
      g_windowVisible = false;
    }
  }
}

int PickInitialMonitor() {
  if (g_displayGuard.monitorCount() == 0) return -1;
  POINT pt{};
  if (GetCursorPos(&pt)) {
    const int idx = g_displayGuard.FindMonitorOrNearest(pt.x, pt.y);
    if (idx >= 0) return idx;
  }
  return g_displayGuard.primaryMonitorIndex();
}

bool InitRenderer(const RECT& rect, UINT dpi, bool advancedColor) {
  g_renderer.Shutdown();
  g_history.Clear();
  g_cursorHandle = nullptr;
  g_nextCursorRetryTicks = 0;
  g_cursorCaptureFailureLogged = false;
  g_cursorVisible = false;
  g_haveLastCursor = false;
  g_lastCursorX = INT_MIN;
  g_lastCursorY = INT_MIN;
  g_needRenderStationary = true;

  return g_renderer.Initialize(g_hwnd, rect, dpi, g_qpcFreq, advancedColor, g_opacity);
}

CreateOverlayStatus CreateOverlay() {
  g_activeMonitor = PickInitialMonitor();
  const auto* slot = ActiveMonitorSlot();
  if (!slot) return CreateOverlayStatus::Failed;

  g_windowRect = slot->desc.rect;
  g_windowDpi = slot->desc.dpi;
  g_hwnd = CreateOverlayWindow(g_windowRect);
  if (!g_hwnd) return CreateOverlayStatus::Failed;

  if (!RegisterHotKey(g_hwnd, kQuitHotkeyId, MOD_CONTROL | MOD_ALT, 'Q')) {
    g_tearingDownWindow = true;
    DestroyWindow(g_hwnd);
    g_hwnd = nullptr;
    g_tearingDownWindow = false;
    return CreateOverlayStatus::HotkeyBusy;
  }

  if (!InitRenderer(g_windowRect, g_windowDpi, slot->desc.advancedColor)) {
    UnregisterHotKey(g_hwnd, kQuitHotkeyId);
    g_tearingDownWindow = true;
    DestroyWindow(g_hwnd);
    g_hwnd = nullptr;
    g_tearingDownWindow = false;
    return CreateOverlayStatus::Failed;
  }

  MoveAndShowOverlayWindow(g_windowRect, g_windowDpi);
  return CreateOverlayStatus::Ok;
}

void EnsureTopmost(HWND hwnd) {
  if (!hwnd || !g_windowVisible) return;
  if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) return;
  g_movingWindow = true;
  SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
  g_movingWindow = false;
}

void RecordRender(uint64_t now) {
  ++g_statRenders;
  g_displayGuard.NotifyCommit(g_activeMonitor, now);
  if (!DiagLogEnabled()) return;
  const auto& st = g_renderer.stats();
  const double rasterUs = TicksToUs(st.lastRasterTicks);
  const double commitUs = TicksToUs(st.lastCommitTicks);
  g_statRasterUsSum += rasterUs;
  if (rasterUs > g_statRasterUsMax) g_statRasterUsMax = rasterUs;
  g_statCommitUsSum += commitUs;
  if (commitUs > g_statCommitUsMax) g_statCommitUsMax = commitUs;
  g_statBboxSum += st.lastBboxPixels;
  g_statSegSum += st.lastSegments;
}

void SwitchActiveMonitor(int monIdx, bool forceGeometrySync) {
  if (monIdx < 0 || monIdx >= g_displayGuard.monitorCount()) return;
  if (!forceGeometrySync && monIdx == g_activeMonitor) return;

  g_renderer.Hide();
  g_history.Clear();
  g_haveLastCursor = false;
  g_activeMonitor = monIdx;

  const auto& slot = g_displayGuard.monitor(monIdx);
  g_windowRect = slot.desc.rect;
  g_windowDpi = slot.desc.dpi;

  if (g_renderer.ready()) {
    bool needReupload = false;
    const auto fr = g_renderer.SetMonitorGeometry(slot.desc.rect, slot.desc.dpi,
                                                  slot.desc.advancedColor, &needReupload);
    if (fr == BlurRenderer::FrameResult::RecreateDevice) {
      g_deviceLost = true;
      return;
    }
    if (needReupload) {
      g_cursorHandle = nullptr;
      g_nextCursorRetryTicks = 0;
      g_cursorCaptureFailureLogged = false;
    }
  }

  // 隐藏系统光标模式下，即便该屏暂停也要保留叠加层以呈现静止清晰光标。
  if (!g_cursorHider.hidden() && slot.guard.paused()) {
    SyncOverlayVisibility(false);
  } else {
    MoveAndShowOverlayWindow(slot.desc.rect, slot.desc.dpi);
  }
  g_needRenderStationary = true;
}

void RequestTopologyRebuild(const wchar_t* reason) {
  const bool first = !g_topologyDirty;
  g_topologyDirty = true;
  g_topologyRebuildAt = QpcNow() + MsToTicks(kTopologyDebounceMs);
  if (first) {
    DiagLog(L"[watch] display topology/DPI change (%ls) -> scheduling refresh", reason);
  }
}

void ApplyTopologyChange() {
  g_topologyDirty = false;
  g_topologyRebuildAt = 0;
  g_renderer.Hide();
  g_history.Clear();
  g_displayGuard.RefreshTopology();
  if (g_displayGuard.monitorCount() == 0) {
    g_activeMonitor = -1;
    SyncOverlayVisibility(false);
    return;
  }
  SwitchActiveMonitor(PickInitialMonitor(), /*forceGeometrySync=*/true);
  g_displayGuard.ResetSession();
}

bool EnsureCursorBitmap(HCURSOR hCursor, uint64_t now) {
  if (hCursor == g_cursorHandle) return true;
  if (now < g_nextCursorRetryTicks) return false;

  CursorAnimation anim;
  bool captured = g_cursorHider.LookupOriginalAnimation(hCursor, anim);
  if (!captured) {
    captured = CaptureCursorAnimation(hCursor, anim);
  }
  if (captured && g_renderer.SetCursorAnimation(anim, now)) {
    g_cursorHandle = hCursor;
    g_nextCursorRetryTicks = 0;
    g_cursorCaptureFailureLogged = false;
    g_needRenderStationary = true;
    if (anim.isAnimated()) {
      DiagLog(L"[cursor] animated cursor %p loaded (%zu frames)",
              reinterpret_cast<void*>(hCursor), anim.frames.size());
    }
    return true;
  }

  if (!g_cursorCaptureFailureLogged) {
    g_cursorCaptureFailureLogged = true;
    DiagLog(L"[cursor] capture/upload failed for %p; retrying every %u ms",
            reinterpret_cast<void*>(hCursor), kCursorRetryMs);
  }
  g_cursorHandle = nullptr;
  g_nextCursorRetryTicks = now + MsToTicks(kCursorRetryMs);
  if (!g_renderer.DeviceValid()) g_deviceLost = true;
  return false;
}

void RenderCurrentPath(uint64_t now, bool allowTrail) {
  if (!g_renderer.ready() || g_deviceLost || !g_cursorVisible) return;
  const float localX = static_cast<float>(g_lastCursorX - g_windowRect.left);
  const float localY = static_cast<float>(g_lastCursorY - g_windowRect.top);
  const uint64_t windowTicks = allowTrail ? ActiveWindowTicks() : 0ULL;
  const MotionBlur::Path path = MotionBlur::BuildPath(
      g_history, now, windowTicks, g_haveLastCursor, localX, localY, g_renderer.cursorMetrics());

  bool committed = false;
  const auto fr = g_renderer.Render(path, &committed);
  if (committed) RecordRender(now);
  if (fr == BlurRenderer::FrameResult::RecreateDevice) g_deviceLost = true;
  g_needRenderStationary = false;
}

void FlushPendingSamples(uint64_t now) {
  if (g_pendingCount == 0) return;

  Sample batch[kPendingCapacity];
  uint32_t rawCount = 0;
  while (g_pendingCount > 0) {
    batch[rawCount++] = g_pendingSamples[g_pendingHead];
    g_pendingHead = (g_pendingHead + 1) % kPendingCapacity;
    --g_pendingCount;
  }

  if (!g_renderer.ready() || g_deviceLost || g_topologyDirty ||
      g_displayGuard.monitorCount() == 0) {
    return;
  }

  const Sample& latest = batch[rawCount - 1];
  const int targetMon = g_displayGuard.FindMonitorOrNearest(latest.x, latest.y);
  if (targetMon < 0) return;
  if (targetMon != g_activeMonitor) {
    SwitchActiveMonitor(targetMon, /*forceGeometrySync=*/false);
    if (g_deviceLost) return;
  }

  const bool paused = ActiveMonitorPaused();
  if (paused && !g_cursorHider.hidden()) {
    SyncOverlayVisibility(false);
    return;
  }
  SyncOverlayVisibility(true);

  CURSORINFO ci{};
  ci.cbSize = sizeof(ci);
  if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) {
    HideCursorVisuals();
    return;
  }
  g_cursorVisible = true;
  EnsureCursorBitmap(ci.hCursor, now);

  bool moved = false;
  for (uint32_t i = 0; i < rawCount; ++i) {
    const Sample& s = batch[i];
    if (s.x < g_windowRect.left || s.x >= g_windowRect.right || s.y < g_windowRect.top ||
        s.y >= g_windowRect.bottom) {
      continue;
    }
    if (g_haveLastCursor && s.x == g_lastCursorX && s.y == g_lastCursorY) {
      continue;
    }
    const bool warp = g_haveLastCursor &&
                      (std::abs(s.x - g_lastCursorX) > 600 || std::abs(s.y - g_lastCursorY) > 600);
    g_lastCursorX = s.x;
    g_lastCursorY = s.y;
    g_haveLastCursor = true;
    const float lx = static_cast<float>(s.x - g_windowRect.left);
    const float ly = static_cast<float>(s.y - g_windowRect.top);
    g_history.Push(lx, ly, s.qpc ? s.qpc : now, warp);
    moved = true;
  }

  if (paused) g_history.Clear();
  if (moved || g_needRenderStationary) {
    RenderCurrentPath(now, /*allowTrail=*/!paused);
  }
}

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
  if (nCode == HC_ACTION && wParam == WM_MOUSEMOVE && g_mouseHookReady) {
    const MSLLHOOKSTRUCT* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
    const Sample s{static_cast<int32_t>(info->pt.x), static_cast<int32_t>(info->pt.y), QpcNow()};
    if (g_pendingCount < kPendingCapacity) {
      g_pendingSamples[(g_pendingHead + g_pendingCount) % kPendingCapacity] = s;
      ++g_pendingCount;
    } else {
      g_pendingSamples[g_pendingHead] = s;
      g_pendingHead = (g_pendingHead + 1) % kPendingCapacity;
    }
    ++g_statEvents;
  }
  return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

bool InstallMouseHook() {
  g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, g_instance, 0);
  if (!g_mouseHook) return false;
  g_mouseHookReady = true;
  return true;
}

void ReconcileCursor(uint64_t now) {
  if (!g_renderer.ready() || g_deviceLost || g_topologyDirty ||
      g_displayGuard.monitorCount() == 0) {
    return;
  }
  CURSORINFO ci{};
  ci.cbSize = sizeof(ci);
  if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) {
    HideCursorVisuals();
    return;
  }

  const int x = ci.ptScreenPos.x;
  const int y = ci.ptScreenPos.y;
  const int targetMon = g_displayGuard.FindMonitorOrNearest(x, y);
  if (targetMon >= 0 && targetMon != g_activeMonitor) {
    SwitchActiveMonitor(targetMon, /*forceGeometrySync=*/false);
    if (g_deviceLost) return;
  }

  const bool paused = ActiveMonitorPaused();
  if (paused && !g_cursorHider.hidden()) {
    SyncOverlayVisibility(false);
    return;
  }

  SyncOverlayVisibility(true);
  g_cursorVisible = true;
  const HCURSOR prevHandle = g_cursorHandle;
  EnsureCursorBitmap(ci.hCursor, now);
  const bool shapeChanged = (g_cursorHandle != prevHandle);
  const bool posChanged = (!g_haveLastCursor || x != g_lastCursorX || y != g_lastCursorY);

  if (posChanged) {
    const float lx = static_cast<float>(x - g_windowRect.left);
    const float ly = static_cast<float>(y - g_windowRect.top);
    g_lastCursorX = x;
    g_lastCursorY = y;
    g_haveLastCursor = true;
    g_history.Push(lx, ly, now, /*warp=*/true);
  }
  if (paused) g_history.Clear();
  if (posChanged || shapeChanged || g_needRenderStationary) {
    RenderCurrentPath(now, /*allowTrail=*/!paused);
  }
}

void WaitForWork(uint64_t deadline) {
  const uint64_t now = QpcNow();
  if (deadline <= now) return;
  const uint64_t remain = deadline - now;

  bool timerArmed = false;
  if (g_timer) {
    if (g_armedDeadline == deadline) {
      timerArmed = true;
    } else {
      uint64_t rel100ns = remain * 10000000ULL / g_qpcFreq;
      if (rel100ns < 1) rel100ns = 1;
      LARGE_INTEGER due;
      due.QuadPart = -static_cast<LONGLONG>(rel100ns);
      if (SetWaitableTimerEx(g_timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
        g_armedDeadline = deadline;
        timerArmed = true;
      } else {
        g_armedDeadline = 0;
      }
    }
  }

  DWORD result = 0;
  if (timerArmed) {
    HANDLE timer = g_timer;
    result = MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (result == WAIT_OBJECT_0) g_armedDeadline = 0;
  } else {
    uint64_t ms = (remain * 1000ULL + g_qpcFreq - 1) / g_qpcFreq;
    if (ms == 0) ms = 1;
    result = MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(ms), QS_ALLINPUT,
                                         MWMO_INPUTAVAILABLE);
  }
  if (result == WAIT_FAILED) {
    g_armedDeadline = 0;
    Sleep(1);
  }
}

void LogStats(uint64_t now) {
  if (g_statEvents == 0 && g_statRenders == 0) {
    g_statWindowStart = now;
    return;
  }
  const double secs = static_cast<double>(now - g_statWindowStart) / static_cast<double>(g_qpcFreq);
  if (secs <= 0.0) return;

  const auto* slot = ActiveMonitorSlot();
  const double frameMs = slot ? slot->guard.lastMeasuredMs() : 0.0;
  const int paused = (!slot || slot->guard.paused()) ? 1 : 0;
  const double r = static_cast<double>(g_statRenders);

  DiagLog(L"[gather] mon#%d events=%.1f/s renders=%.1f/s | raster mean=%.1f max=%.1f us | "
          L"commit mean=%.1f max=%.1f us | bbox_avg=%.0f px segs_avg=%.1f | "
          L"surf_allocs=%u frame=%.2f ms paused=%d",
          g_activeMonitor, static_cast<double>(g_statEvents) / secs, r / secs,
          r > 0.0 ? g_statRasterUsSum / r : 0.0, g_statRasterUsMax,
          r > 0.0 ? g_statCommitUsSum / r : 0.0, g_statCommitUsMax,
          r > 0.0 ? static_cast<double>(g_statBboxSum) / r : 0.0,
          r > 0.0 ? static_cast<double>(g_statSegSum) / r : 0.0,
          g_renderer.stats().surfaceAllocs, frameMs, paused);

  g_statWindowStart = now;
  g_statEvents = 0;
  g_statRenders = 0;
  g_statRasterUsSum = 0.0;
  g_statRasterUsMax = 0.0;
  g_statCommitUsSum = 0.0;
  g_statCommitUsMax = 0.0;
  g_statBboxSum = 0;
  g_statSegSum = 0;
}

void ShutdownApp() {
  g_mouseHookReady = false;
  if (g_mouseHook) {
    UnhookWindowsHookEx(g_mouseHook);
    g_mouseHook = nullptr;
  }
  g_cursorHider.Restore();
  g_pendingHead = 0;
  g_pendingCount = 0;
  if (g_timer) {
    CloseHandle(g_timer);
    g_timer = nullptr;
  }
  g_armedDeadline = 0;
  if (g_hwnd) {
    UnregisterHotKey(g_hwnd, kQuitHotkeyId);
    g_tearingDownWindow = true;
    ShowWindow(g_hwnd, SW_HIDE);
    g_windowVisible = false;
    g_renderer.Shutdown();
    DestroyWindow(g_hwnd);
    g_hwnd = nullptr;
    g_tearingDownWindow = false;
  }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    case WM_PAINT:
      ValidateRect(hwnd, nullptr);
      if (g_renderer.ready() && !g_renderer.DeviceValid()) g_deviceLost = true;
      return 0;
    case WM_DISPLAYCHANGE:
      RequestTopologyRebuild(L"WM_DISPLAYCHANGE");
      return 0;
    case WM_DPICHANGED:
      if (!g_movingWindow) RequestTopologyRebuild(L"WM_DPICHANGED");
      return 0;
    case WM_SETTINGCHANGE:
      if (wParam == SPI_SETLOGICALDPIOVERRIDE ||
          (lParam != 0 && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"WindowMetrics") == 0)) {
        RequestTopologyRebuild(L"WM_SETTINGCHANGE");
      }
      return 0;
    case WM_HOTKEY:
      PostQuitMessage(0);
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_DESTROY:
      if (!g_tearingDownWindow) PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrev*/, PWSTR /*cmdLine*/, int /*show*/) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  // ---- 早期特殊模式：守护子进程 / 急救恢复系统光标 ----
  for (int i = 1; i < __argc; ++i) {
    if (wcscmp(__wargv[i], L"--watch-parent") == 0 && i + 1 < __argc) {
      const DWORD parentPid = static_cast<DWORD>(wcstoul(__wargv[i + 1], nullptr, 10));
      const wchar_t* eventName = (i + 2 < __argc) ? __wargv[i + 2] : nullptr;
      return SystemCursorHider::RunWatchdog(parentPid, eventName);
    }
    if (wcscmp(__wargv[i], L"--restore-cursors") == 0) {
      SystemCursorHider::RestoreGlobal();
      return 0;
    }
  }

  bool enableLog = false;
  for (int i = 1; i < __argc; ++i) {
    const wchar_t* a = __wargv[i];
    const wchar_t* value = (i + 1 < __argc) ? __wargv[i + 1] : nullptr;
    if (wcscmp(a, L"--help") == 0) {
      PrintUsage();
      return 0;
    } else if (wcscmp(a, L"--opacity") == 0 && value) {
      wchar_t* end = nullptr;
      const double parsed = wcstod(value, &end);
      if (end != value && std::isfinite(parsed)) g_opacity = std::clamp(parsed, 0.0, 8.0);
      ++i;
    } else if (wcscmp(a, L"--window-scale") == 0 && value) {
      wchar_t* end = nullptr;
      const double parsed = wcstod(value, &end);
      if (end != value && std::isfinite(parsed)) g_windowScale = std::clamp(parsed, 0.1, 4.0);
      ++i;
    } else if (wcscmp(a, L"--no-hide-cursor") == 0) {
      g_hideSystemCursor = false;
    } else if (wcscmp(a, L"--log") == 0) {
      enableLog = true;
    }
  }

  HANDLE instanceMutex = CreateMutexW(nullptr, FALSE, kInstanceMutex);
  if (instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(instanceMutex);
    DiagInit(false);
    DiagFatal(L"Trail", L"Trail 已在运行中，请勿重复启动。\n如需退出已有实例，请按 Ctrl+Alt+Q。");
    DiagClose();
    return 1;
  }

  DiagInit(enableLog);
  auto cleanupExit = [&](int code) {
    ShutdownApp();
    DiagClose();
    if (instanceMutex) CloseHandle(instanceMutex);
    return code;
  };

  LARGE_INTEGER freq{};
  if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return cleanupExit(1);
  g_qpcFreq = static_cast<uint64_t>(freq.QuadPart);
  g_instance = hInstance;

  if (!g_displayGuard.Initialize(g_qpcFreq)) {
    DiagFatal(L"Trail", L"未检测到可用的活动显示器。");
    return cleanupExit(1);
  }

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInstance;
  wc.hCursor = nullptr;
  wc.lpszClassName = kWindowClass;
  if (!RegisterClassExW(&wc)) return cleanupExit(1);

  const CreateOverlayStatus status = CreateOverlay();
  if (status == CreateOverlayStatus::HotkeyBusy) {
    DiagFatal(L"Trail", L"退出热键 Ctrl+Alt+Q 已被其他程序占用，程序退出。");
    return cleanupExit(1);
  }
  if (status != CreateOverlayStatus::Ok) {
    DiagFatal(L"Trail", L"叠加层初始化失败：需要硬件 D3D11 设备与可用的 DirectComposition。");
    return cleanupExit(1);
  }

  g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                   TIMER_ALL_ACCESS);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

  if (g_hideSystemCursor) {
    g_cursorHider.Hide();
  }

  if (!InstallMouseHook()) {
    DiagFatal(L"Trail", L"WH_MOUSE_LL 低级鼠标钩子安装失败。");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    return cleanupExit(1);
  }

  g_displayGuard.ResetSession();
  const uint64_t loopStart = QpcNow();
  g_statWindowStart = loopStart;
  uint64_t nextHealth = loopStart + MsToTicks(kHealthCheckMs);
  uint64_t nextStats = loopStart + MsToTicks(kStatsIntervalMs);
  uint64_t nextRecreate = 0;
  UINT recreateBackoffMs = kRecreateInitialBackoffMs;
  uint64_t activeExpiry = 0;

  // 首帧立即同步光标位置，确保隐藏系统光标后立即呈现清晰光标。
  ReconcileCursor(loopStart);

  MSG msg{};
  bool running = true;
  while (running) {
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) {
        running = false;
        break;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (!running) break;

    const uint64_t now = QpcNow();

    if (g_topologyDirty) {
      if (now >= g_topologyRebuildAt) ApplyTopologyChange();
    }

    if (!g_topologyDirty && g_displayGuard.Poll()) {
      if (ActiveMonitorPaused()) {
        g_history.Clear();
        if (g_cursorHider.hidden()) {
          g_needRenderStationary = true;
        } else {
          SyncOverlayVisibility(false);
        }
      }
    }

    FlushPendingSamples(now);

    // 动态光标帧推进（零 GPU 上传，仅切换预上传帧 SRV 下标；由高分辨率定时器精确唤醒）。
    if (g_renderer.ready() && !g_deviceLost && !g_topologyDirty && g_cursorVisible) {
      if (g_renderer.AdvanceCursorFrame(now)) {
        RenderCurrentPath(now, /*allowTrail=*/!ActiveMonitorPaused());
      }
    }

    // 停顿到期后一次性将拖影收敛为清晰静止光标（无轮询 tick）。
    if (g_renderer.ready() && !g_deviceLost && !g_topologyDirty && g_cursorVisible) {
      if (activeExpiry != 0 && now >= activeExpiry) {
        activeExpiry = 0;
        if (g_cursorHider.hidden()) {
          RenderCurrentPath(now, /*allowTrail=*/false);
        } else {
          g_renderer.Hide();
          g_history.Clear();
        }
      } else {
        activeExpiry = g_history.NextExpiryQpc(now, ActiveWindowTicks());
      }
    } else {
      activeExpiry = 0;
    }

    if (g_deviceLost && !g_topologyDirty) {
      if (nextRecreate == 0 || now >= nextRecreate) {
        if (g_displayGuard.monitorCount() == 0 || g_displayGuard.TopologyChanged()) {
          g_displayGuard.RefreshTopology();
          g_activeMonitor = PickInitialMonitor();
        }
        const auto* slot = ActiveMonitorSlot();
        if (slot && InitRenderer(slot->desc.rect, slot->desc.dpi, slot->desc.advancedColor)) {
          g_windowRect = slot->desc.rect;
          g_windowDpi = slot->desc.dpi;
          g_displayGuard.ResetSession();
          MoveAndShowOverlayWindow(g_windowRect, g_windowDpi);
          g_deviceLost = false;
          nextRecreate = 0;
          recreateBackoffMs = kRecreateInitialBackoffMs;
          ReconcileCursor(now);
        } else {
          nextRecreate = now + MsToTicks(recreateBackoffMs);
          recreateBackoffMs = std::min(recreateBackoffMs * 2, kRecreateMaxBackoffMs);
        }
      }
    }
    if (!g_renderer.ready()) g_deviceLost = true;

    if (now >= nextHealth) {
      nextHealth = now + MsToTicks(kHealthCheckMs);
      if (!g_topologyDirty && g_displayGuard.TopologyChanged()) {
        ApplyTopologyChange();
      }
      EnsureTopmost(g_hwnd);
      if (g_renderer.ready() && !g_renderer.DeviceValid()) g_deviceLost = true;
      ReconcileCursor(now);
    }

    if (DiagLogEnabled() && now >= nextStats) {
      LogStats(now);
      nextStats = now + MsToTicks(kStatsIntervalMs);
    }

    uint64_t deadline = nextHealth;
    if (DiagLogEnabled() && nextStats < deadline) deadline = nextStats;
    if (g_topologyDirty && g_topologyRebuildAt < deadline) deadline = g_topologyRebuildAt;
    if (g_deviceLost && !g_topologyDirty) {
      deadline = (nextRecreate == 0) ? now : std::min(deadline, nextRecreate);
    }
    if (activeExpiry != 0 && activeExpiry < deadline) deadline = activeExpiry;
    const uint64_t nextAnimFrame = g_renderer.NextCursorFrameQpc();
    if (nextAnimFrame != 0 && nextAnimFrame < deadline) deadline = nextAnimFrame;
    WaitForWork(deadline);
  }

  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
  return cleanupExit(0);
}
