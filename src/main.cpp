// 事件驱动的鼠标尾迹与动态模糊透明叠加层（Windows 11+，WH_MOUSE_LL + DirectComposition）
//
// 支持三种渲染模式（--mode array|blur|both，默认 blur；可通过 exe 同目录 trail.ini 或命令行配置）：
//   - array：原版离散光标尾迹（OverlayRenderer，ctz 尾随零分级亮度）
//   - blur ：单通 Slab-Clipped Multi-Tap Gather 动态模糊（BlurRenderer，支持 .ani 动态光标轮播）
//   - both ：两者共用同一 D3D11/DComp 设备与根视觉树，array 在下、blur 在上，单次 Commit 原子提交
//
// 隐藏系统光标（--hide-cursor / --no-hide-cursor，默认随模式联动：blur/both 开启，array 关闭）：
//   - 启动前备份 14 个标准 OEM 光标（含 .ani 动态帧序列与时长），替换为透明空光标；
//   - 配备正常退出、atexit、未捕获异常、控制台 Ctrl 信号及轻量守护子进程多重恢复兜底。
//
// 全程不与 DWM 同步 vsync 节奏：纯输入事件驱动 + 高分辨率可等待定时器处理过期与动画帧推进。
#define OEMRESOURCE
#include <windows.h>
#include <wrl/client.h>

#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wtsapi32.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

#include "blur_renderer.h"
#include "config.h"
#include "cursor_hider.h"
#include "cursor_texture.h"
#include "diag.h"
#include "frame_guard.h"
#include "motion_blur_math.h"
#include "mouse_sample.h"
#include "overlay_renderer.h"
#include "tray_icon.h"

namespace {

constexpr UINT kQuitHotkeyId = 1;
constexpr UINT kHealthCheckMs = 500;
constexpr UINT kStatsIntervalMs = 2000;
constexpr UINT kCursorRetryMs = 100;
constexpr UINT kTopologyDebounceMs = 150;
constexpr UINT kRecreateInitialBackoffMs = 500;
constexpr UINT kRecreateMaxBackoffMs = 15000;
constexpr uint32_t kPendingCapacity = 256;
const wchar_t* const kWindowClass = L"TrailOverlay";
const wchar_t* const kInstanceMutex = L"Local\\TrailOverlaySingleInstance";

enum class CreateOverlayStatus {
  Ok,
  HotkeyBusy,
  Failed,
};

bool IsDeviceLost(HRESULT hr) {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

AppConfig g_cfg;

// ---- 共享 D3D11 / DirectComposition 宿主（所有模式共用单设备单目标单 Commit）----
Microsoft::WRL::ComPtr<ID3D11Device> g_d3dDevice;
Microsoft::WRL::ComPtr<ID3D11DeviceContext> g_d3dCtx;
Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> g_dcompDevice;
Microsoft::WRL::ComPtr<IDCompositionTarget> g_dcompTarget;
Microsoft::WRL::ComPtr<IDCompositionVisual2> g_dcompRoot;
bool g_hostReady = false;

OverlayRenderer g_arrayRenderer;
BlurRenderer g_blurRenderer;
DisplayGuardManager g_displayGuard;
SystemCursorHider g_cursorHider;
TrayIcon g_tray;
MotionBlur::SampleHistory g_history;

bool g_enabled = true;
bool g_inTrayMenu = false;

HCURSOR g_cursorHandle = nullptr;
uint64_t g_nextCursorRetryTicks = 0;
bool g_cursorCaptureFailureLogged = false;

// ---- 输入状态（钩子与主循环同线程，无需锁）----
Sample g_pendingSamples[kPendingCapacity]{};
uint32_t g_pendingHead = 0;
uint32_t g_pendingCount = 0;

int g_lastCursorX = INT_MIN;
int g_lastCursorY = INT_MIN;
bool g_haveLastCursor = false;
bool g_cursorVisible = false;
bool g_needRenderStationary = false;

// ---- 叠加层窗口与当前活动显示器状态 ----
HWND g_hwnd = nullptr;
RECT g_windowRect{};
UINT g_windowDpi = 96;
int g_activeMonitor = -1;
bool g_windowVisible = false;
bool g_movingWindow = false;

bool g_topologyDirty = false;
uint64_t g_topologyRebuildAt = 0;

HHOOK g_mouseHook = nullptr;
HWINEVENTHOOK g_desktopHook = nullptr;
bool g_mouseHookReady = false;
bool g_deviceLost = false;
bool g_tearingDownWindow = false;

uint64_t g_qpcFreq = 0;
HANDLE g_timer = nullptr;
uint64_t g_armedDeadline = 0;
HINSTANCE g_instance = nullptr;
UINT g_msgTaskbarCreated = 0;

// ---- 高 Z-Band 系统界面（开始菜单/通知中心/搜索/任务管理器等）临时让出状态 ----
HWND g_lastHoverRoot = nullptr;
bool g_lastHoverHigherBand = false;
bool g_onOtherDesktop = false;  // UAC / 锁屏等安全桌面切换时临时恢复系统光标
uint64_t g_reapplyBlankAt = 0;  // 延迟一小拍重刷透明光标，避免系统刚切回时竞争

// ---- 可选诊断统计（--log 启用且有活动时每 2 秒输出一行）----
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
  const double scaled = static_cast<double>(slot->guard.baselineTicks()) * g_cfg.windowScale;
  return (scaled > 1.0) ? static_cast<uint64_t>(scaled) : 1ULL;
}

bool CommitHost(uint64_t now, uint64_t* outCommitTicks = nullptr) {
  if (outCommitTicks) *outCommitTicks = 0;
  if (!g_hostReady || !g_dcompDevice) {
    g_deviceLost = true;
    return false;
  }

  const uint64_t start = QpcNow();
  const HRESULT hr = g_dcompDevice->Commit();
  const uint64_t elapsed = QpcNow() - start;
  if (outCommitTicks) *outCommitTicks = elapsed;

  if (IsDeviceLost(hr)) {
    DiagLog(L"[host] Commit device lost: 0x%08X", static_cast<unsigned>(hr));
    g_deviceLost = true;
    return false;
  }
  if (FAILED(hr)) {
    DiagLog(L"[host] Commit failed: 0x%08X", static_cast<unsigned>(hr));
    return false;
  }

  g_displayGuard.NotifyCommit(g_activeMonitor, now);
  return true;
}

bool HostDeviceValid() {
  if (!g_hostReady || !g_d3dDevice) return false;
  const HRESULT reason = g_d3dDevice->GetDeviceRemovedReason();
  if (FAILED(reason)) {
    DiagLog(L"[host] device removed: 0x%08X", static_cast<unsigned>(reason));
    return false;
  }
  return true;
}

void RecordFrameStats(uint64_t rasterTicks, uint64_t commitTicks, uint32_t bboxPx, uint32_t segs) {
  ++g_statRenders;
  if (!DiagLogEnabled()) return;
  const double rUs = TicksToUs(rasterTicks);
  const double cUs = TicksToUs(commitTicks);
  g_statRasterUsSum += rUs;
  if (rUs > g_statRasterUsMax) g_statRasterUsMax = rUs;
  g_statCommitUsSum += cUs;
  if (cUs > g_statCommitUsMax) g_statCommitUsMax = cUs;
  g_statBboxSum += bboxPx;
  g_statSegSum += segs;
}

void ShutdownRenderStack() {
  g_blurRenderer.Shutdown();
  g_arrayRenderer.Shutdown();
  if (g_dcompTarget) g_dcompTarget->SetRoot(nullptr);
  g_dcompRoot.Reset();
  g_dcompTarget.Reset();
  g_dcompDevice.Reset();
  g_d3dCtx.Reset();
  g_d3dDevice.Reset();
  g_hostReady = false;
}

bool InitRenderStack(const RECT& rect, UINT dpi, double trailMs, bool advancedColor) {
  ShutdownRenderStack();
  g_history.Clear();
  g_cursorHandle = nullptr;
  g_nextCursorRetryTicks = 0;
  g_cursorCaptureFailureLogged = false;
  g_cursorVisible = false;
  g_haveLastCursor = false;
  g_lastCursorX = INT_MIN;
  g_lastCursorY = INT_MIN;
  g_needRenderStationary = true;

  auto fail = [&]() {
    ShutdownRenderStack();
    return false;
  };

  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                 &g_d3dDevice, &fl, &g_d3dCtx);
  if (FAILED(hr)) {
    DiagLog(L"[host] D3D11CreateDevice failed: 0x%08X", static_cast<unsigned>(hr));
    return fail();
  }
  if (DiagLogEnabled()) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(g_d3dDevice.As(&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&adapter))) {
      DXGI_ADAPTER_DESC desc{};
      if (SUCCEEDED(adapter->GetDesc(&desc))) {
        DiagLog(L"[diag] adapter: %ls (vendor 0x%04X, device 0x%04X, VRAM %llu MB)",
                desc.Description, desc.VendorId, desc.DeviceId,
                static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024 * 1024));
      }
    }
  }

  Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
  hr = g_d3dDevice.As(&dxgiDevice);
  if (FAILED(hr)) return fail();

  hr = DCompositionCreateDevice3(dxgiDevice.Get(), IID_PPV_ARGS(&g_dcompDevice));
  if (FAILED(hr)) {
    DiagLog(L"[host] DCompositionCreateDevice3 failed: 0x%08X", static_cast<unsigned>(hr));
    return fail();
  }
  hr = g_dcompDevice->CreateTargetForHwnd(g_hwnd, TRUE, &g_dcompTarget);
  if (FAILED(hr)) return fail();
  hr = g_dcompDevice->CreateVisual(&g_dcompRoot);
  if (FAILED(hr)) return fail();
  hr = g_dcompTarget->SetRoot(g_dcompRoot.Get());
  if (FAILED(hr)) return fail();

  // 先挂离散尾迹（底层），再挂动态模糊（顶层），与 KWin paintScreen 绘制顺序一致。
  if (g_cfg.usesArray()) {
    if (!g_arrayRenderer.InitializeShared(g_d3dDevice.Get(), g_d3dCtx.Get(), g_dcompDevice.Get(),
                                          g_dcompRoot.Get(), rect, dpi, g_cfg.maxSprites, g_qpcFreq,
                                          advancedColor, g_cfg.opacityBase)) {
      return fail();
    }
    g_arrayRenderer.SetTrailLifetimeMs(trailMs);
    g_arrayRenderer.SetKeepHeadVisible(g_cfg.hideSystemCursor() && !g_cfg.usesBlur());
  }

  if (g_cfg.usesBlur()) {
    if (!g_blurRenderer.InitializeShared(g_d3dDevice.Get(), g_d3dCtx.Get(), g_dcompDevice.Get(),
                                         g_dcompRoot.Get(), rect, dpi, g_qpcFreq, advancedColor,
                                         g_cfg.blurOpacity)) {
      return fail();
    }
  }

  hr = g_dcompDevice->Commit();
  if (FAILED(hr)) {
    DiagLog(L"[host] Commit(init) failed: 0x%08X", static_cast<unsigned>(hr));
    return fail();
  }

  g_hostReady = true;
  return true;
}

HWND CreateOverlayWindow(const RECT& rect) {
  const int width = rect.right - rect.left;
  const int height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return nullptr;

  HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
                                  WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP,
                              kWindowClass, L"Trail  (Ctrl+Alt+Q 退出)", WS_POPUP, rect.left,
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

int PickInitialMonitor() {
  if (g_displayGuard.monitorCount() == 0) return -1;
  POINT pt{};
  if (GetCursorPos(&pt)) {
    const int idx = g_displayGuard.FindMonitorOrNearest(pt.x, pt.y);
    if (idx >= 0) return idx;
  }
  return g_displayGuard.primaryMonitorIndex();
}

void HideCursorVisuals(uint64_t now) {
  bool dirty = false;
  if (g_cfg.usesArray() && g_arrayRenderer.ready() && g_arrayRenderer.liveSprites() > 0) {
    g_arrayRenderer.HideAll(/*autoCommit=*/false);
    dirty = true;
  }
  if (g_cfg.usesBlur() && g_blurRenderer.ready()) {
    g_blurRenderer.Hide(/*autoCommit=*/false);
    dirty = true;
  }
  if (dirty) CommitHost(now);
  g_history.Clear();
  g_cursorVisible = false;
  g_haveLastCursor = false;
  g_lastCursorX = INT_MIN;
  g_lastCursorY = INT_MIN;
}

void SyncOverlayVisibility(bool shouldShow, uint64_t now) {
  if (!g_hwnd) return;
  if (shouldShow) {
    if (!g_windowVisible) {
      const auto* slot = ActiveMonitorSlot();
      if (slot) MoveAndShowOverlayWindow(slot->desc.rect, slot->desc.dpi);
    }
  } else {
    HideCursorVisuals(now);
    if (g_windowVisible) {
      ShowWindow(g_hwnd, SW_HIDE);
      g_windowVisible = false;
    }
  }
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

  WTSRegisterSessionNotification(g_hwnd, NOTIFY_FOR_THIS_SESSION);

  if (!InitRenderStack(g_windowRect, g_windowDpi, slot->guard.baselineMs(),
                       slot->desc.advancedColor)) {
    WTSUnRegisterSessionNotification(g_hwnd);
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

void SwitchActiveMonitor(int monIdx, bool forceGeometrySync, uint64_t now) {
  if (monIdx < 0 || monIdx >= g_displayGuard.monitorCount()) return;
  if (!forceGeometrySync && monIdx == g_activeMonitor) return;

  if (g_cfg.usesArray() && g_arrayRenderer.ready()) g_arrayRenderer.HideAll(/*autoCommit=*/false);
  if (g_cfg.usesBlur() && g_blurRenderer.ready()) g_blurRenderer.Hide(/*autoCommit=*/false);
  g_history.Clear();
  g_haveLastCursor = false;
  g_activeMonitor = monIdx;

  const auto& slot = g_displayGuard.monitor(monIdx);
  g_windowRect = slot.desc.rect;
  g_windowDpi = slot.desc.dpi;

  bool needReupload = false;
  if (g_cfg.usesArray() && g_arrayRenderer.ready()) {
    bool reup = false;
    const auto fr = g_arrayRenderer.SetMonitorGeometry(slot.desc.rect, slot.desc.dpi,
                                                       slot.guard.baselineMs(),
                                                       slot.desc.advancedColor, &reup,
                                                       /*autoCommit=*/false);
    if (fr == OverlayRenderer::FrameResult::RecreateDevice) {
      g_deviceLost = true;
      return;
    }
    if (reup) needReupload = true;
  }
  if (g_cfg.usesBlur() && g_blurRenderer.ready()) {
    bool reup = false;
    const auto fr = g_blurRenderer.SetMonitorGeometry(slot.desc.rect, slot.desc.dpi,
                                                      slot.desc.advancedColor, &reup,
                                                      /*autoCommit=*/false);
    if (fr == BlurRenderer::FrameResult::RecreateDevice) {
      g_deviceLost = true;
      return;
    }
    if (reup) needReupload = true;
  }

  CommitHost(now);

  if (needReupload) {
    g_cursorHandle = nullptr;
    g_nextCursorRetryTicks = 0;
    g_cursorCaptureFailureLogged = false;
  }

  // 隐藏系统光标模式下，即便该屏暂停也要保留叠加层以呈现静止清晰光标。
  if (!g_cursorHider.isEffectivelyHidden() && slot.guard.paused()) {
    SyncOverlayVisibility(false, now);
  } else {
    MoveAndShowOverlayWindow(slot.desc.rect, slot.desc.dpi);
  }
  g_needRenderStationary = true;
}

DWORD QueryWindowBand(HWND hwnd) {
  if (!hwnd) return 0;
  using PfnGetWindowBand = BOOL(WINAPI*)(HWND, PDWORD);
  static PfnGetWindowBand fn = []() -> PfnGetWindowBand {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    return u32 ? reinterpret_cast<PfnGetWindowBand>(GetProcAddress(u32, "GetWindowBand")) : nullptr;
  }();
  if (!fn) return 0;
  DWORD band = 0;
  return fn(hwnd, &band) ? band : 0;
}

bool IsWindowAboveOverlay(HWND target) {
  if (!g_hwnd || !target || target == g_hwnd) return false;

  const DWORD myBand = QueryWindowBand(g_hwnd);
  const DWORD targetBand = QueryWindowBand(target);
  if (myBand != 0 && targetBand > myBand) return true;

  // 同层（ZBID_DESKTOP）内若有弹出的快捷菜单或置顶窗压在叠加层之上，向上有限扫描捕获。
  HWND cur = g_hwnd;
  for (int i = 0; i < 16; ++i) {
    cur = GetWindow(cur, GW_HWNDPREV);
    if (!cur) break;
    if (cur == target) return true;
  }
  return false;
}

bool IsPointOverHigherBandUi(POINT pt) {
  if (!g_windowVisible) return false;
  HWND hit = WindowFromPoint(pt);
  if (!hit) return false;
  HWND root = GetAncestor(hit, GA_ROOT);
  if (!root || root == g_hwnd) return false;

  if (root == g_lastHoverRoot) return g_lastHoverHigherBand;
  const bool above = IsWindowAboveOverlay(root);
  g_lastHoverRoot = root;
  g_lastHoverHigherBand = above;
  return above;
}

bool IsInputDesktopDefault() {
  HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!desk) {
    // 无法打开当前输入桌面（典型情形：UAC / 锁屏安全桌面）——视为已离开 Default 桌面。
    return false;
  }
  wchar_t name[64]{};
  DWORD needed = 0;
  const bool ok = GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed) != FALSE;
  CloseDesktop(desk);
  return ok && _wcsicmp(name, L"Default") == 0;
}

void CheckInputDesktop(uint64_t now) {
  if (!g_cursorHider.hidden()) return;
  const bool away = !IsInputDesktopDefault();
  if (away == g_onOtherDesktop) return;
  g_onOtherDesktop = away;
  DiagLog(L"[watch] input desktop %ls",
          away ? L"switched away (e.g. UAC/lock)" : L"returned to Default");
  if (away) {
    if (!g_cursorHider.suspended()) {
      g_cursorHider.Suspend();
      HideCursorVisuals(now);
      if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
        g_arrayRenderer.SetKeepHeadVisible(false);
      }
    }
  } else {
    g_lastHoverRoot = nullptr;
    g_lastHoverHigherBand = false;
  }
}

void UpdateShellUiHover(POINT pt, uint64_t now) {
  if (!g_cursorHider.hidden()) return;

  const bool overHigher = g_onOtherDesktop || IsPointOverHigherBandUi(pt);
  if (overHigher) {
    if (!g_cursorHider.suspended()) {
      g_cursorHider.Suspend();
      HideCursorVisuals(now);
      if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
        g_arrayRenderer.SetKeepHeadVisible(false);
      }
    }
  } else if (g_cursorHider.suspended()) {
    g_cursorHider.Resume();
    if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
      g_arrayRenderer.SetKeepHeadVisible(true);
    }
    g_needRenderStationary = true;
  }
}

void CALLBACK DesktopSwitchProc(HWINEVENTHOOK /*hook*/, DWORD /*event*/, HWND /*hwnd*/,
                                LONG /*idObject*/, LONG /*idChild*/, DWORD /*eventThread*/,
                                DWORD /*eventTime*/) {
  if (!g_enabled || g_inTrayMenu) return;
  const uint64_t now = QpcNow();
  CheckInputDesktop(now);
  if (!g_onOtherDesktop) {
    POINT pt{};
    if (GetCursorPos(&pt)) UpdateShellUiHover(pt, now);
  }
}

void ScheduleReapplyBlank(uint64_t delayMs = 30) {
  if (!g_cursorHider.isEffectivelyHidden()) return;
  const uint64_t target = QpcNow() + MsToTicks(delayMs);
  if (g_reapplyBlankAt == 0 || target < g_reapplyBlankAt) g_reapplyBlankAt = target;
}

void RequestTopologyRebuild(const wchar_t* reason) {
  const bool first = !g_topologyDirty;
  g_topologyDirty = true;
  g_topologyRebuildAt = QpcNow() + MsToTicks(kTopologyDebounceMs);
  if (first) {
    DiagLog(L"[watch] display topology/DPI change (%ls) -> scheduling refresh", reason);
  }
}

void ApplyTopologyChange(uint64_t now) {
  g_topologyDirty = false;
  g_topologyRebuildAt = 0;
  HideCursorVisuals(now);
  g_displayGuard.RefreshTopology();
  if (g_displayGuard.monitorCount() == 0) {
    g_activeMonitor = -1;
    SyncOverlayVisibility(false, now);
    return;
  }
  SwitchActiveMonitor(PickInitialMonitor(), /*forceGeometrySync=*/true, now);
  g_displayGuard.ResetSession();
  g_lastHoverRoot = nullptr;
  g_lastHoverHigherBand = false;
  if (g_cursorHider.isEffectivelyHidden()) {
    g_cursorHider.ReapplyBlank();
  }
}

bool EnsureCursorAnimation(HCURSOR hCursor, uint64_t now) {
  if (hCursor == g_cursorHandle) return true;
  if (now < g_nextCursorRetryTicks) return false;

  CursorAnimation anim;
  bool captured = g_cursorHider.LookupOriginalAnimation(hCursor, anim);
  if (!captured) {
    captured = CaptureCursorAnimation(hCursor, anim);
  }

  bool ok = captured && !anim.empty();
  if (ok && g_cfg.usesArray() && g_arrayRenderer.ready()) {
    ok = g_arrayRenderer.SetCursorBitmap(anim.frames[0].bitmap, /*autoCommit=*/false);
  }
  if (ok && g_cfg.usesBlur() && g_blurRenderer.ready()) {
    ok = g_blurRenderer.SetCursorAnimation(anim, now);
  }

  if (ok) {
    g_cursorHandle = hCursor;
    g_nextCursorRetryTicks = 0;
    g_cursorCaptureFailureLogged = false;
    g_needRenderStationary = true;
    g_tray.SetCursorAnimation(anim, now);
    if (g_cfg.usesArray() && g_arrayRenderer.ready()) CommitHost(now);
    if (anim.isAnimated() && g_cfg.usesBlur()) {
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
  if (!HostDeviceValid()) g_deviceLost = true;
  return false;
}

void RenderBlur(uint64_t now, bool allowTrail, bool* dirtyOut) {
  if (!g_cfg.usesBlur() || !g_blurRenderer.ready() || g_deviceLost || !g_cursorVisible) return;
  const float localX = static_cast<float>(g_lastCursorX - g_windowRect.left);
  const float localY = static_cast<float>(g_lastCursorY - g_windowRect.top);
  const uint64_t windowTicks = allowTrail ? ActiveWindowTicks() : 0ULL;
  const MotionBlur::Path path = MotionBlur::BuildPath(
      g_history, now, windowTicks, g_haveLastCursor, localX, localY, g_blurRenderer.cursorMetrics());

  bool dirty = false;
  const auto fr = g_blurRenderer.Render(path, &dirty, /*autoCommit=*/false);
  if (fr == BlurRenderer::FrameResult::RecreateDevice) {
    g_deviceLost = true;
    return;
  }
  if (dirty && dirtyOut) *dirtyOut = true;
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

  if (!g_hostReady || g_deviceLost || g_topologyDirty || g_displayGuard.monitorCount() == 0) {
    return;
  }

  const Sample& latest = batch[rawCount - 1];
  UpdateShellUiHover(POINT{latest.x, latest.y}, now);
  if (g_cursorHider.suspended()) {
    return;
  }

  const int targetMon = g_displayGuard.FindMonitorOrNearest(latest.x, latest.y);
  if (targetMon < 0) return;
  if (targetMon != g_activeMonitor) {
    SwitchActiveMonitor(targetMon, /*forceGeometrySync=*/false, now);
    if (g_deviceLost) return;
  }

  const bool paused = ActiveMonitorPaused();
  if (paused && !g_cursorHider.isEffectivelyHidden()) {
    SyncOverlayVisibility(false, now);
    return;
  }
  SyncOverlayVisibility(true, now);

  CURSORINFO ci{};
  ci.cbSize = sizeof(ci);
  if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) {
    HideCursorVisuals(now);
    return;
  }
  g_cursorVisible = true;
  EnsureCursorAnimation(ci.hCursor, now);

  Sample filtered[kPendingCapacity];
  uint32_t count = 0;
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
    filtered[count++] = s;

    if (g_cfg.usesBlur()) {
      const float lx = static_cast<float>(s.x - g_windowRect.left);
      const float ly = static_cast<float>(s.y - g_windowRect.top);
      g_history.Push(lx, ly, s.qpc ? s.qpc : now, warp);
    }
  }

  if (paused) g_history.Clear();

  bool dirty = false;
  if (g_cfg.usesArray() && g_arrayRenderer.ready()) {
    if (paused) {
      if (g_arrayRenderer.liveSprites() > 0) {
        g_arrayRenderer.HideAll(/*autoCommit=*/false);
        dirty = true;
      }
      if (g_cursorHider.isEffectivelyHidden() && !g_cfg.usesBlur() && g_haveLastCursor) {
        const Sample head{g_lastCursorX, g_lastCursorY, now};
        bool ad = false;
        g_arrayRenderer.Update(&head, 1, now, &ad, /*autoCommit=*/false);
        if (ad) dirty = true;
      }
    } else if (count > 0) {
      bool ad = false;
      const auto fr = g_arrayRenderer.Update(filtered, count, now, &ad, /*autoCommit=*/false);
      if (fr == OverlayRenderer::FrameResult::RecreateDevice) {
        g_deviceLost = true;
        return;
      }
      if (ad) dirty = true;
    }
  }

  if (g_cfg.usesBlur() && (count > 0 || g_needRenderStationary)) {
    RenderBlur(now, /*allowTrail=*/!paused, &dirty);
    if (g_deviceLost) return;
    g_needRenderStationary = false;
  }

  if (dirty) {
    uint64_t commitTicks = 0;
    if (CommitHost(now, &commitTicks)) {
      const auto& bst = g_blurRenderer.stats();
      RecordFrameStats(g_cfg.usesBlur() ? bst.lastRasterTicks : 0, commitTicks,
                       g_cfg.usesBlur() ? bst.lastBboxPixels : 0,
                       g_cfg.usesBlur() ? bst.lastSegments : 0);
    }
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
  if (!g_hostReady || g_deviceLost || g_topologyDirty || g_displayGuard.monitorCount() == 0) {
    return;
  }
  CheckInputDesktop(now);
  if (g_onOtherDesktop) return;

  CURSORINFO ci{};
  ci.cbSize = sizeof(ci);
  if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) {
    HideCursorVisuals(now);
    return;
  }

  const int x = ci.ptScreenPos.x;
  const int y = ci.ptScreenPos.y;
  // 定期对账时强制清缓存，避免同窗口句柄 Z-order 变化未感知。
  g_lastHoverRoot = nullptr;
  UpdateShellUiHover(POINT{x, y}, now);
  if (g_cursorHider.suspended()) {
    return;
  }

  const int targetMon = g_displayGuard.FindMonitorOrNearest(x, y);
  if (targetMon >= 0 && targetMon != g_activeMonitor) {
    SwitchActiveMonitor(targetMon, /*forceGeometrySync=*/false, now);
    if (g_deviceLost) return;
  }

  const bool paused = ActiveMonitorPaused();
  if (paused && !g_cursorHider.isEffectivelyHidden()) {
    SyncOverlayVisibility(false, now);
    return;
  }

  SyncOverlayVisibility(true, now);
  g_cursorVisible = true;
  const HCURSOR prevHandle = g_cursorHandle;
  EnsureCursorAnimation(ci.hCursor, now);
  const bool shapeChanged = (g_cursorHandle != prevHandle);
  const bool posChanged = (!g_haveLastCursor || x != g_lastCursorX || y != g_lastCursorY);

  if (!g_haveLastCursor && !g_cursorHider.isEffectivelyHidden() && !g_cfg.usesBlur()) {
    // 非隐藏系统光标的纯 array 模式：启动首次对账只建立位置基准，不凭空画点。
    g_lastCursorX = x;
    g_lastCursorY = y;
    g_haveLastCursor = true;
    return;
  }

  if (posChanged) {
    g_lastCursorX = x;
    g_lastCursorY = y;
    g_haveLastCursor = true;
    if (g_cfg.usesBlur()) {
      const float lx = static_cast<float>(x - g_windowRect.left);
      const float ly = static_cast<float>(y - g_windowRect.top);
      g_history.Push(lx, ly, now, /*warp=*/true);
    }
  }
  if (paused) g_history.Clear();

  bool dirty = false;
  if (g_cfg.usesArray() && g_arrayRenderer.ready() &&
      (posChanged || shapeChanged || (g_needRenderStationary && g_cursorHider.isEffectivelyHidden()))) {
    if (paused && !g_cursorHider.isEffectivelyHidden()) {
      g_arrayRenderer.HideAll(/*autoCommit=*/false);
      dirty = true;
    } else if (paused || !g_cfg.usesBlur() || posChanged) {
      const Sample head{x, y, now};
      bool ad = false;
      g_arrayRenderer.Update(&head, 1, now, &ad, /*autoCommit=*/false);
      if (ad) dirty = true;
    }
  }

  if (g_cfg.usesBlur() && (posChanged || shapeChanged || g_needRenderStationary)) {
    RenderBlur(now, /*allowTrail=*/!paused, &dirty);
    g_needRenderStationary = false;
  }

  if (dirty) {
    uint64_t commitTicks = 0;
    if (CommitHost(now, &commitTicks)) {
      const auto& bst = g_blurRenderer.stats();
      RecordFrameStats(g_cfg.usesBlur() ? bst.lastRasterTicks : 0, commitTicks,
                       g_cfg.usesBlur() ? bst.lastBboxPixels : 0,
                       g_cfg.usesBlur() ? bst.lastSegments : 0);
    }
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

  if (g_cfg.usesBlur()) {
    DiagLog(L"[%ls] mon#%d events=%.1f/s renders=%.1f/s | raster mean=%.1f max=%.1f us | "
            L"commit mean=%.1f max=%.1f us | bbox_avg=%.0f px segs_avg=%.1f | "
            L"surf_allocs=%u live=%d frame=%.2f ms paused=%d",
            g_cfg.modeName(), g_activeMonitor, static_cast<double>(g_statEvents) / secs, r / secs,
            r > 0.0 ? g_statRasterUsSum / r : 0.0, g_statRasterUsMax,
            r > 0.0 ? g_statCommitUsSum / r : 0.0, g_statCommitUsMax,
            r > 0.0 ? static_cast<double>(g_statBboxSum) / r : 0.0,
            r > 0.0 ? static_cast<double>(g_statSegSum) / r : 0.0,
            g_blurRenderer.stats().surfaceAllocs, g_arrayRenderer.liveSprites(), frameMs, paused);
  } else {
    DiagLog(L"[array] mon#%d events=%.1f/s commits=%.1f/s live=%d | commit mean=%.1f max=%.1f us | "
            L"frame=%.2f ms paused=%d",
            g_activeMonitor, static_cast<double>(g_statEvents) / secs, r / secs,
            g_arrayRenderer.liveSprites(), r > 0.0 ? g_statCommitUsSum / r : 0.0,
            g_statCommitUsMax, frameMs, paused);
  }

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
  g_tray.Destroy();
  if (g_desktopHook) {
    UnhookWinEvent(g_desktopHook);
    g_desktopHook = nullptr;
  }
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
    WTSUnRegisterSessionNotification(g_hwnd);
    UnregisterHotKey(g_hwnd, kQuitHotkeyId);
    g_tearingDownWindow = true;
    ShowWindow(g_hwnd, SW_HIDE);
    g_windowVisible = false;
    ShutdownRenderStack();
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
      if (g_hostReady && !HostDeviceValid()) g_deviceLost = true;
      return 0;
    case WM_DISPLAYCHANGE:
      RequestTopologyRebuild(L"WM_DISPLAYCHANGE");
      return 0;
    case WM_DPICHANGED:
      if (!g_movingWindow) RequestTopologyRebuild(L"WM_DPICHANGED");
      return 0;
    case WM_SETTINGCHANGE:
      if (wParam == SPI_SETCURSORS ||
          (lParam != 0 && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"Cursors") == 0)) {
        ScheduleReapplyBlank(30);
      }
      if (wParam == SPI_SETLOGICALDPIOVERRIDE ||
          (lParam != 0 && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"WindowMetrics") == 0)) {
        RequestTopologyRebuild(L"WM_SETTINGCHANGE");
      }
      return 0;
    case WM_WTSSESSION_CHANGE:
      if (wParam == WTS_SESSION_UNLOCK) {
        ScheduleReapplyBlank(50);
      }
      return 0;
    case WM_POWERBROADCAST:
      if (wParam == PBT_APMRESUMEAUTOMATIC) {
        ScheduleReapplyBlank(100);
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
      if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated) {
        ScheduleReapplyBlank(100);
        return 0;
      }
      break;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void SeedInitialTrayCursor(uint64_t now) {
  HCURSOR hArrow = static_cast<HCURSOR>(
      LoadImageW(nullptr, MAKEINTRESOURCEW(OCR_NORMAL), IMAGE_CURSOR, 0, 0, LR_SHARED));
  if (!hArrow) return;
  CursorAnimation anim;
  if (!g_cursorHider.LookupOriginalAnimation(hArrow, anim)) {
    CaptureCursorAnimation(hArrow, anim);
  }
  if (!anim.empty()) {
    g_tray.SetCursorAnimation(anim, now);
  }
}

void SetEffectEnabled(bool enable, uint64_t now) {
  if (enable == g_enabled) return;

  if (!enable) {
    g_enabled = false;
    g_mouseHookReady = false;
    if (g_desktopHook) {
      UnhookWinEvent(g_desktopHook);
      g_desktopHook = nullptr;
    }
    if (g_mouseHook) {
      UnhookWindowsHookEx(g_mouseHook);
      g_mouseHook = nullptr;
    }
    g_pendingHead = 0;
    g_pendingCount = 0;
    g_cursorHider.Restore();
    g_reapplyBlankAt = 0;
    g_onOtherDesktop = false;
    g_lastHoverRoot = nullptr;
    g_lastHoverHigherBand = false;
    HideCursorVisuals(now);
    SyncOverlayVisibility(false, now);
    g_tray.SetState(false, g_cfg.mode);
    DiagLog(L"[tray] effect paused");
    return;
  }

  g_enabled = true;
  g_cursorHandle = nullptr;
  g_nextCursorRetryTicks = 0;
  g_cursorCaptureFailureLogged = false;
  g_needRenderStationary = true;
  g_lastHoverRoot = nullptr;
  g_lastHoverHigherBand = false;

  if (g_topologyDirty || g_displayGuard.TopologyChanged()) {
    ApplyTopologyChange(now);
  }
  if (g_cfg.hideSystemCursor()) {
    g_cursorHider.Hide();
    if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
      g_arrayRenderer.SetKeepHeadVisible(g_cursorHider.isEffectivelyHidden());
    }
    if (!g_desktopHook) {
      g_desktopHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
                                      nullptr, DesktopSwitchProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    }
  }
  if (!InstallMouseHook()) {
    DiagFatal(L"Trail", L"WH_MOUSE_LL 低级鼠标钩子安装失败，保持暂停状态。");
    SetEffectEnabled(false, now);
    return;
  }
  g_displayGuard.ResetSession();
  g_tray.SetState(true, g_cfg.mode);
  DiagLog(L"[tray] effect enabled (mode=%ls)", g_cfg.modeName());
  ReconcileCursor(now);
}

void SetTrailMode(TrailMode mode, uint64_t now) {
  if (mode == g_cfg.mode) return;
  g_cfg.mode = mode;
  DiagLog(L"[tray] mode switched to %ls (session-only)", g_cfg.modeName());

  if (!g_enabled) {
    g_tray.SetState(false, g_cfg.mode);
    return;
  }

  HideCursorVisuals(now);
  g_cursorHandle = nullptr;
  g_nextCursorRetryTicks = 0;
  g_cursorCaptureFailureLogged = false;
  g_needRenderStationary = true;
  g_lastHoverRoot = nullptr;
  g_lastHoverHigherBand = false;

  if (g_cfg.hideSystemCursor()) {
    if (!g_cursorHider.hidden()) {
      g_cursorHider.Hide();
    }
    if (!g_desktopHook) {
      g_desktopHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
                                      nullptr, DesktopSwitchProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    }
  } else {
    if (g_desktopHook) {
      UnhookWinEvent(g_desktopHook);
      g_desktopHook = nullptr;
    }
    g_cursorHider.Restore();
    g_onOtherDesktop = false;
    g_reapplyBlankAt = 0;
  }

  const auto* slot = ActiveMonitorSlot();
  if (slot && InitRenderStack(slot->desc.rect, slot->desc.dpi, slot->guard.baselineMs(),
                              slot->desc.advancedColor)) {
    if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
      g_arrayRenderer.SetKeepHeadVisible(g_cursorHider.isEffectivelyHidden());
    }
    MoveAndShowOverlayWindow(slot->desc.rect, slot->desc.dpi);
    g_deviceLost = false;
  } else {
    g_deviceLost = true;
  }

  g_tray.SetState(true, g_cfg.mode);
  ReconcileCursor(now);
}

TrayState QueryTrayState(void* /*userData*/) {
  return TrayState{g_enabled, g_cfg.mode};
}

void OnTrayMenuOpening(void* /*userData*/) {
  g_inTrayMenu = true;
  if (g_enabled && g_cursorHider.isEffectivelyHidden()) {
    g_cursorHider.Suspend();
    HideCursorVisuals(QpcNow());
    if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
      g_arrayRenderer.SetKeepHeadVisible(false);
    }
  }
}

void OnTrayMenuClosed(void* /*userData*/, TrayAction action) {
  g_inTrayMenu = false;
  const uint64_t now = QpcNow();
  switch (action) {
    case TrayAction::ToggleEnabled:
      SetEffectEnabled(!g_enabled, now);
      break;
    case TrayAction::SetModeBlur:
      SetTrailMode(TrailMode::Blur, now);
      break;
    case TrayAction::SetModeArray:
      SetTrailMode(TrailMode::Array, now);
      break;
    case TrayAction::SetModeBoth:
      SetTrailMode(TrailMode::Both, now);
      break;
    case TrayAction::RestoreCursors:
      SetEffectEnabled(false, now);
      SystemCursorHider::RestoreGlobal();
      DiagLog(L"[tray] system cursors restored globally");
      break;
    case TrayAction::OpenConfigDir:
      if (!TrayIcon::OpenExeDirectory()) {
        DiagLog(L"[tray] failed to open config directory");
      }
      break;
    case TrayAction::ToggleAutoStart: {
      const bool target = !TrayIcon::IsAutoStartEnabled();
      if (!TrayIcon::SetAutoStartEnabled(target)) {
        DiagLog(L"[tray] failed to update autostart (%d)", target ? 1 : 0);
      } else {
        DiagLog(L"[tray] autostart %ls", target ? L"enabled" : L"disabled");
      }
      break;
    }
    case TrayAction::Exit:
      PostQuitMessage(0);
      return;
    case TrayAction::None:
    default:
      break;
  }

  if (g_enabled) {
    CheckInputDesktop(now);
    if (!g_onOtherDesktop) {
      POINT pt{};
      if (GetCursorPos(&pt)) {
        g_lastHoverRoot = nullptr;
        UpdateShellUiHover(pt, now);
      }
    }
    ReconcileCursor(now);
  }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrev*/, PWSTR /*cmdLine*/, int /*show*/) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  LoadAppConfig(__argc, __wargv, g_cfg);
  if (g_cfg.watchParent) {
    return SystemCursorHider::RunWatchdog(g_cfg.parentPid, g_cfg.watchEvent);
  }
  if (g_cfg.restoreCursors) {
    SystemCursorHider::RestoreGlobal();
    return 0;
  }
  if (g_cfg.showHelp) {
    PrintUsage();
    return 0;
  }

  HANDLE instanceMutex = CreateMutexW(nullptr, FALSE, kInstanceMutex);
  if (instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(instanceMutex);
    DiagInit(false);
    DiagFatal(L"Trail", L"Trail 已在运行中，请勿重复启动。\n可通过系统托盘图标或按 Ctrl+Alt+Q 退出已有实例。");
    DiagClose();
    return 1;
  }

  DiagInit(g_cfg.enableLog);
  DiagLog(L"[config] mode=%ls hide_cursor=%d blur_opacity=%.2f window_scale=%.2f "
          L"sprites=%d opacity_base=%.3f ini=%ls",
          g_cfg.modeName(), g_cfg.hideSystemCursor() ? 1 : 0, g_cfg.blurOpacity, g_cfg.windowScale,
          g_cfg.maxSprites, g_cfg.opacityBase, g_cfg.loadedIni ? g_cfg.iniPath : L"(none)");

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

  g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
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

  if (g_cfg.hideSystemCursor()) {
    g_cursorHider.Hide();
    if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
      g_arrayRenderer.SetKeepHeadVisible(g_cursorHider.isEffectivelyHidden());
    }
    g_desktopHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
                                    nullptr, DesktopSwitchProc, 0, 0, WINEVENT_OUTOFCONTEXT);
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
  uint64_t blurExpiry = 0;

  TrayCallbacks trayCb{};
  trayCb.getState = QueryTrayState;
  trayCb.onMenuOpening = OnTrayMenuOpening;
  trayCb.onMenuClosed = OnTrayMenuClosed;
  if (g_tray.Create(hInstance, g_qpcFreq, trayCb)) {
    g_tray.SetState(g_enabled, g_cfg.mode);
    SeedInitialTrayCursor(loopStart);
  }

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

    if (!g_enabled) {
      MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
      continue;
    }

    const uint64_t now = QpcNow();

    g_tray.AdvanceFrame(now);

    if (g_topologyDirty) {
      if (now >= g_topologyRebuildAt) ApplyTopologyChange(now);
    }

    if (!g_topologyDirty && g_displayGuard.Poll()) {
      if (ActiveMonitorPaused()) {
        g_history.Clear();
        if (g_cursorHider.isEffectivelyHidden()) {
          g_needRenderStationary = true;
        } else {
          SyncOverlayVisibility(false, now);
        }
      }
    }

    // 处理系统事件触发的透明光标重刷（防重入 + 避开临时挂起期）。
    if (g_reapplyBlankAt != 0 && now >= g_reapplyBlankAt) {
      g_reapplyBlankAt = 0;
      if (g_cursorHider.isEffectivelyHidden()) {
        g_cursorHider.ReapplyBlank();
      }
    }

    FlushPendingSamples(now);

    // 动态光标帧推进（仅 blur/both 模式；零 GPU 上传，由高分辨率定时器精确唤醒）。
    if (g_cfg.usesBlur() && g_blurRenderer.ready() && !g_deviceLost && !g_topologyDirty &&
        g_cursorVisible && !g_cursorHider.suspended()) {
      if (g_blurRenderer.AdvanceCursorFrame(now)) {
        bool dirty = false;
        RenderBlur(now, /*allowTrail=*/!ActiveMonitorPaused(), &dirty);
        if (dirty) {
          uint64_t commitTicks = 0;
          if (CommitHost(now, &commitTicks)) {
            const auto& bst = g_blurRenderer.stats();
            RecordFrameStats(bst.lastRasterTicks, commitTicks, bst.lastBboxPixels,
                             bst.lastSegments);
          }
        }
      }
    }

    // 采样点 / 模糊尾迹到期收敛。
    if (g_hostReady && !g_deviceLost && !g_topologyDirty && g_cursorVisible) {
      bool expDirty = false;
      if (g_cfg.usesArray() && g_arrayRenderer.ready() && !ActiveMonitorPaused()) {
        const uint64_t arrExp = g_arrayRenderer.NextExpiryQpc();
        if (arrExp != 0 && now >= arrExp) {
          bool ad = false;
          const auto fr = g_arrayRenderer.Expire(now, &ad, /*autoCommit=*/false);
          if (fr == OverlayRenderer::FrameResult::RecreateDevice) g_deviceLost = true;
          if (ad) expDirty = true;
        }
      }
      if (g_cfg.usesBlur() && g_blurRenderer.ready()) {
        if (blurExpiry != 0 && now >= blurExpiry) {
          blurExpiry = 0;
          if (g_cursorHider.isEffectivelyHidden()) {
            RenderBlur(now, /*allowTrail=*/false, &expDirty);
          } else {
            g_blurRenderer.Hide(/*autoCommit=*/false);
            g_history.Clear();
            expDirty = true;
          }
        } else {
          blurExpiry = g_history.NextExpiryQpc(now, ActiveWindowTicks());
        }
      } else {
        blurExpiry = 0;
      }

      if (expDirty && !g_deviceLost) {
        uint64_t commitTicks = 0;
        if (CommitHost(now, &commitTicks)) {
          const auto& bst = g_blurRenderer.stats();
          RecordFrameStats(g_cfg.usesBlur() ? bst.lastRasterTicks : 0, commitTicks,
                           g_cfg.usesBlur() ? bst.lastBboxPixels : 0,
                           g_cfg.usesBlur() ? bst.lastSegments : 0);
        }
      }
    } else {
      blurExpiry = 0;
    }

    if (g_deviceLost && !g_topologyDirty) {
      if (nextRecreate == 0 || now >= nextRecreate) {
        if (g_displayGuard.monitorCount() == 0 || g_displayGuard.TopologyChanged()) {
          g_displayGuard.RefreshTopology();
          g_activeMonitor = PickInitialMonitor();
        }
        const auto* slot = ActiveMonitorSlot();
        if (slot && InitRenderStack(slot->desc.rect, slot->desc.dpi, slot->guard.baselineMs(),
                                    slot->desc.advancedColor)) {
          if (g_cfg.usesArray() && !g_cfg.usesBlur()) {
            g_arrayRenderer.SetKeepHeadVisible(g_cursorHider.isEffectivelyHidden());
          }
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
    if (!g_hostReady) g_deviceLost = true;

    if (now >= nextHealth) {
      nextHealth = now + MsToTicks(kHealthCheckMs);
      if (!g_topologyDirty && g_displayGuard.TopologyChanged()) {
        ApplyTopologyChange(now);
      }
      EnsureTopmost(g_hwnd);
      if (g_hostReady && !HostDeviceValid()) g_deviceLost = true;
      // 兜底捕获静默光标重置（例如从 UAC 安全桌面返回时系统未必广播 SPI_SETCURSORS）。
      if (g_cursorHider.isEffectivelyHidden() && !g_cursorHider.IsBlankStillApplied()) {
        DiagLog(L"[watch] system cursor reset detected silently -> reapplying blank");
        g_cursorHider.ReapplyBlank();
      }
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
    if (g_cfg.usesArray() && g_arrayRenderer.ready()) {
      const uint64_t arrExp = g_arrayRenderer.NextExpiryQpc();
      if (arrExp != 0 && arrExp < deadline) deadline = arrExp;
    }
    if (blurExpiry != 0 && blurExpiry < deadline) deadline = blurExpiry;
    if (g_reapplyBlankAt != 0 && g_reapplyBlankAt < deadline) deadline = g_reapplyBlankAt;
    if (g_cfg.usesBlur() && g_blurRenderer.ready() && !g_cursorHider.suspended()) {
      const uint64_t nextAnim = g_blurRenderer.NextCursorFrameQpc();
      if (nextAnim != 0 && nextAnim < deadline) deadline = nextAnim;
    }
    const uint64_t nextTray = g_tray.NextFrameQpc();
    if (nextTray != 0 && nextTray < deadline) deadline = nextTray;
    WaitForWork(deadline);
  }

  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
  return cleanupExit(0);
}
