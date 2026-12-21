#define OEMRESOURCE
#include "cursor_hider.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "diag.h"

namespace {

constexpr UINT kSystemCursorIds[] = {
    OCR_NORMAL,       // 32512
    OCR_IBEAM,        // 32513
    OCR_WAIT,         // 32514
    OCR_CROSS,        // 32515
    OCR_UP,           // 32516
    OCR_SIZENWSE,     // 32642
    OCR_SIZENESW,     // 32643
    OCR_SIZEWE,       // 32644
    OCR_SIZENS,       // 32645
    OCR_SIZEALL,      // 32646
    OCR_NO,           // 32648
    OCR_HAND,         // 32649
    OCR_APPSTARTING,  // 32650
    32651,            // IDC_HELP (OCR_HELP)
};

HCURSOR CreateBlankCursor() {
  // 32x32 1bpp 全透明光标：AND 全 1，XOR 全 0（兼容所有驱动与 DPI 路径）。
  constexpr int kSize = 32;
  constexpr size_t kPlaneBytes = (kSize * kSize) / 8;
  uint8_t andMask[kPlaneBytes];
  uint8_t xorMask[kPlaneBytes];
  std::memset(andMask, 0xFF, sizeof(andMask));
  std::memset(xorMask, 0x00, sizeof(xorMask));
  return CreateCursor(nullptr, 0, 0, kSize, kSize, andMask, xorMask);
}

void RestoreSystemCursorsNow() {
  // 不传 SPIF_UPDATEINIFILE：只通知系统从当前配置重新加载光标，不篡改用户注册表。
  SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
}

volatile LONG g_needGlobalRestore = 0;

void AtExitRestore() {
  if (InterlockedExchange(&g_needGlobalRestore, 0) != 0) {
    RestoreSystemCursorsNow();
  }
}

LONG WINAPI UnhandledExceptionRestore(EXCEPTION_POINTERS* /*info*/) {
  if (InterlockedExchange(&g_needGlobalRestore, 0) != 0) {
    RestoreSystemCursorsNow();
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI ConsoleCtrlRestore(DWORD /*ctrlType*/) {
  if (InterlockedExchange(&g_needGlobalRestore, 0) != 0) {
    RestoreSystemCursorsNow();
  }
  return FALSE;
}

void InstallEmergencyHandlers() {
  static bool installed = false;
  if (installed) return;
  installed = true;
  std::atexit(AtExitRestore);
  SetUnhandledExceptionFilter(UnhandledExceptionRestore);
  SetConsoleCtrlHandler(ConsoleCtrlRestore, TRUE);
}

}  // namespace

SystemCursorHider::~SystemCursorHider() {
  Restore();
}

void SystemCursorHider::RestoreGlobal() {
  InterlockedExchange(&g_needGlobalRestore, 0);
  RestoreSystemCursorsNow();
}

bool SystemCursorHider::StartWatchdog() {
  StopWatchdog();

  wchar_t eventName[96]{};
  swprintf_s(eventName, L"Local\\TrailCursorWatch_%lu_%llu", GetCurrentProcessId(),
             static_cast<unsigned long long>(GetTickCount64()));
  watchdogDoneEvent_ = CreateEventW(nullptr, TRUE, FALSE, eventName);
  if (!watchdogDoneEvent_) return false;

  wchar_t exePath[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    CloseHandle(watchdogDoneEvent_);
    watchdogDoneEvent_ = nullptr;
    return false;
  }

  wchar_t cmdLine[MAX_PATH + 160]{};
  swprintf_s(cmdLine, L"\"%ls\" --watch-parent %lu \"%ls\"", exePath, GetCurrentProcessId(),
             eventName);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exePath, cmdLine, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      nullptr, &si, &pi)) {
    DiagLog(L"[cursor_hider] watchdog spawn failed (error=%lu)", GetLastError());
    CloseHandle(watchdogDoneEvent_);
    watchdogDoneEvent_ = nullptr;
    return false;
  }

  CloseHandle(pi.hThread);
  watchdogProcess_ = pi.hProcess;
  return true;
}

void SystemCursorHider::StopWatchdog() {
  if (watchdogDoneEvent_) {
    SetEvent(watchdogDoneEvent_);
  }
  if (watchdogProcess_) {
    WaitForSingleObject(watchdogProcess_, 1000);
    CloseHandle(watchdogProcess_);
    watchdogProcess_ = nullptr;
  }
  if (watchdogDoneEvent_) {
    CloseHandle(watchdogDoneEvent_);
    watchdogDoneEvent_ = nullptr;
  }
}

int SystemCursorHider::RunWatchdog(DWORD parentPid, const wchar_t* doneEventName) {
  HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
  if (!parent) {
    // 父进程已退出，保守恢复一次。
    RestoreSystemCursorsNow();
    return 0;
  }

  HANDLE doneEvent = nullptr;
  if (doneEventName && doneEventName[0] != L'\0') {
    doneEvent = OpenEventW(SYNCHRONIZE, FALSE, doneEventName);
  }

  if (doneEvent) {
    HANDLE handles[2] = {doneEvent, parent};
    const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    if (wait == WAIT_OBJECT_0 + 1) {
      // 父进程未触发正常退出事件就结束了（崩溃或被强杀）：立即恢复系统光标。
      RestoreSystemCursorsNow();
    }
    CloseHandle(doneEvent);
  } else {
    WaitForSingleObject(parent, INFINITE);
    RestoreSystemCursorsNow();
  }

  CloseHandle(parent);
  return 0;
}

bool SystemCursorHider::Hide() {
  if (hidden_) return true;

  InstallEmergencyHandlers();

  if (!blankCursor_) {
    blankCursor_ = CreateBlankCursor();
    if (!blankCursor_) {
      DiagLog(L"[cursor_hider] CreateCursor(blank) failed (error=%lu)", GetLastError());
      return false;
    }
  }

  // 第一步：在修改任何系统光标之前，抓取并缓存每个标准 OEM 光标的句柄和原始位图。
  originalBitmaps_.clear();
  std::vector<std::pair<UINT, HCURSOR>> targets;
  targets.reserve(sizeof(kSystemCursorIds) / sizeof(kSystemCursorIds[0]));

  for (UINT id : kSystemCursorIds) {
    HCURSOR hCur = static_cast<HCURSOR>(
        LoadImageW(nullptr, MAKEINTRESOURCEW(id), IMAGE_CURSOR, 0, 0, LR_SHARED));
    if (!hCur) continue;
    CursorBitmap bmp;
    if (CaptureCursorBitmap(hCur, bmp)) {
      originalBitmaps_[hCur] = std::move(bmp);
    }
    targets.emplace_back(id, hCur);
  }

  if (targets.empty()) {
    DiagLog(L"[cursor_hider] no OEM system cursors found");
    return false;
  }

  // 先标记需要恢复并启动守护子进程，避免替换过程中被强杀导致光标丢失。
  InterlockedExchange(&g_needGlobalRestore, 1);
  StartWatchdog();

  size_t replaced = 0;
  for (const auto& entry : targets) {
    // SetSystemCursor 会销毁传入的句柄，因此每次必须传入 CopyIcon 副本。
    HCURSOR copy = static_cast<HCURSOR>(CopyIcon(blankCursor_));
    if (!copy) continue;
    if (SetSystemCursor(copy, entry.first)) {
      ++replaced;
    } else {
      DestroyIcon(copy);
    }
  }

  if (replaced == 0) {
    DiagLog(L"[cursor_hider] SetSystemCursor failed for all cursors (error=%lu)", GetLastError());
    Restore();
    return false;
  }

  hidden_ = true;
  DiagLog(L"[cursor_hider] hidden %zu system cursors (%zu bitmaps cached)", replaced,
          originalBitmaps_.size());
  return true;
}

void SystemCursorHider::Restore() {
  if (hidden_ || InterlockedExchange(&g_needGlobalRestore, 0) != 0) {
    RestoreSystemCursorsNow();
    DiagLog(L"[cursor_hider] system cursors restored");
  }
  hidden_ = false;
  originalBitmaps_.clear();
  StopWatchdog();
  if (blankCursor_) {
    DestroyCursor(blankCursor_);
    blankCursor_ = nullptr;
  }
}

bool SystemCursorHider::LookupOriginalBitmap(HCURSOR hCursor, CursorBitmap& out) const {
  if (!hidden_ || !hCursor) return false;
  auto it = originalBitmaps_.find(hCursor);
  if (it == originalBitmaps_.end()) return false;
  out = it->second;
  return true;
}

bool SystemCursorHider::IsReplacedSystemCursor(HCURSOR hCursor) const {
  if (!hidden_ || !hCursor) return false;
  return originalBitmaps_.find(hCursor) != originalBitmaps_.end();
}
