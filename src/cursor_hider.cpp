#define OEMRESOURCE
#include "cursor_hider.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#include "diag.h"

namespace {

struct SystemCursorEntry {
  UINT oemId;
  const wchar_t* regValueName;
};

constexpr SystemCursorEntry kSystemCursors[] = {
    {OCR_NORMAL, L"Arrow"},
    {OCR_IBEAM, L"IBeam"},
    {OCR_WAIT, L"Wait"},
    {OCR_CROSS, L"Crosshair"},
    {OCR_UP, L"UpArrow"},
    {OCR_SIZENWSE, L"SizeNWSE"},
    {OCR_SIZENESW, L"SizeNESW"},
    {OCR_SIZEWE, L"SizeWE"},
    {OCR_SIZENS, L"SizeNS"},
    {OCR_SIZEALL, L"SizeAll"},
    {OCR_NO, L"No"},
    {OCR_HAND, L"Hand"},
    {OCR_APPSTARTING, L"AppStarting"},
    {32651, L"Help"},    // IDC_HELP (OCR_HELP)
    {32631, L"NWPen"},   // Hand-writing pen cursor
    {32671, L"Pin"},     // Windows 10/11 Pin cursor
    {32672, L"Person"},  // Windows 10/11 Person cursor
};

bool EndsWithAniInsensitive(const wchar_t* path) {
  if (!path) return false;
  const size_t len = std::wcslen(path);
  return len >= 4 && _wcsicmp(path + len - 4, L".ani") == 0;
}

// 若注册表中对应系统光标指向 .ani 文件（且直接查询 OEM 共享句柄未返回多帧），
// 则临时 LoadCursorFromFileW 加载并抓取全部动画帧。
bool TryLoadAniFromRegistry(const wchar_t* regValueName, CursorAnimation& out) {
  if (!regValueName) return false;
  wchar_t rawPath[MAX_PATH]{};
  DWORD rawBytes = sizeof(rawPath);
  DWORD type = 0;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", regValueName,
                   RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, rawPath,
                   &rawBytes) != ERROR_SUCCESS) {
    return false;
  }
  wchar_t expanded[MAX_PATH]{};
  const DWORD n = ExpandEnvironmentStringsW(rawPath, expanded, MAX_PATH);
  const wchar_t* finalPath = (n > 0 && n <= MAX_PATH) ? expanded : rawPath;
  if (!EndsWithAniInsensitive(finalPath)) return false;

  HCURSOR hAni = LoadCursorFromFileW(finalPath);
  if (!hAni) return false;
  CursorAnimation tmp;
  const bool ok = CaptureCursorAnimation(hAni, tmp) && tmp.isAnimated();
  DestroyCursor(hAni);
  if (ok) out = std::move(tmp);
  return ok;
}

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

  // 第一步：在修改任何系统光标之前，抓取并缓存每个标准 OEM 光标的句柄和原始帧序列（含动态 .ani）。
  originalAnims_.clear();
  replacedOemIds_.clear();
  std::vector<std::pair<UINT, HCURSOR>> targets;
  targets.reserve(sizeof(kSystemCursors) / sizeof(kSystemCursors[0]));
  size_t aniCount = 0;
  size_t aniFramesTotal = 0;

  for (const SystemCursorEntry& item : kSystemCursors) {
    HCURSOR hCur = static_cast<HCURSOR>(
        LoadImageW(nullptr, MAKEINTRESOURCEW(item.oemId), IMAGE_CURSOR, 0, 0, LR_SHARED));
    if (!hCur) continue;
    CursorAnimation anim;
    CaptureCursorAnimation(hCur, anim);
    if (!anim.isAnimated()) {
      CursorAnimation regAni;
      if (TryLoadAniFromRegistry(item.regValueName, regAni)) {
        anim = std::move(regAni);
      }
    }
    if (!anim.empty()) {
      if (anim.isAnimated()) {
        ++aniCount;
        aniFramesTotal += anim.frames.size();
      }
      originalAnims_[hCur] = std::move(anim);
    }
    targets.emplace_back(item.oemId, hCur);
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
      replacedOemIds_.push_back(entry.first);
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
  suspended_ = false;
  DiagLog(L"[cursor_hider] hidden %zu system cursors (%zu cached, %zu animated / %zu frames)",
          replaced, originalAnims_.size(), aniCount, aniFramesTotal);
  return true;
}

void SystemCursorHider::ReapplyBlank() {
  if (!hidden_ || suspended_ || restoring_ || !blankCursor_ || replacedOemIds_.empty()) return;

  size_t count = 0;
  for (UINT oemId : replacedOemIds_) {
    HCURSOR copy = static_cast<HCURSOR>(CopyIcon(blankCursor_));
    if (!copy) continue;
    if (SetSystemCursor(copy, oemId)) {
      ++count;
    } else {
      DestroyIcon(copy);
    }
  }
  DiagLog(L"[cursor_hider] reapplied blank cursor to %zu/%zu slots", count, replacedOemIds_.size());
}

void SystemCursorHider::Suspend() {
  if (!hidden_ || suspended_ || restoring_) return;
  suspended_ = true;
  RestoreSystemCursorsNow();
  DiagLog(L"[cursor_hider] suspended (higher-band UI)");
}

void SystemCursorHider::Resume() {
  if (!hidden_ || !suspended_ || restoring_) return;
  suspended_ = false;
  ReapplyBlank();
  DiagLog(L"[cursor_hider] resumed");
}

bool SystemCursorHider::IsBlankStillApplied() const {
  if (!hidden_ || suspended_ || restoring_) return true;
  HCURSOR hNorm = static_cast<HCURSOR>(
      LoadImageW(nullptr, MAKEINTRESOURCEW(OCR_NORMAL), IMAGE_CURSOR, 0, 0, LR_SHARED));
  if (!hNorm) return true;

  ICONINFO ii{};
  if (!GetIconInfo(hNorm, &ii)) return true;

  bool isBlank = false;
  if (ii.hbmColor == nullptr && ii.hbmMask != nullptr) {
    BITMAP bm{};
    if (GetObjectW(ii.hbmMask, sizeof(bm), &bm) && bm.bmWidth == 32 && bm.bmHeight == 64 &&
        bm.bmBitsPixel == 1) {
      struct MonoInfo {
        BITMAPINFOHEADER hdr;
        RGBQUAD colors[2];
      } bi{};
      bi.hdr.biSize = sizeof(BITMAPINFOHEADER);
      bi.hdr.biWidth = 32;
      bi.hdr.biHeight = -64;
      bi.hdr.biPlanes = 1;
      bi.hdr.biBitCount = 1;
      bi.hdr.biCompression = BI_RGB;
      uint8_t bits[4 * 64]{};
      HDC mem = CreateCompatibleDC(nullptr);
      if (mem) {
        const int lines = static_cast<int>(GetDIBits(mem, ii.hbmMask, 0, 64, bits,
                                                     reinterpret_cast<BITMAPINFO*>(&bi),
                                                     DIB_RGB_COLORS));
        DeleteDC(mem);
        if (lines == 64) {
          isBlank = true;
          for (int i = 0; i < 4 * 32; ++i) {
            if (bits[i] != 0xFF) {
              isBlank = false;
              break;
            }
          }
          for (int i = 4 * 32; isBlank && i < 4 * 64; ++i) {
            if (bits[i] != 0x00) {
              isBlank = false;
              break;
            }
          }
        }
      }
    }
  }

  if (ii.hbmColor) DeleteObject(ii.hbmColor);
  if (ii.hbmMask) DeleteObject(ii.hbmMask);
  return isBlank;
}

void SystemCursorHider::Restore() {
  const bool needRestore = hidden_ || (InterlockedExchange(&g_needGlobalRestore, 0) != 0);
  // 先置位 restoring_/hidden_=false，防止自身的 SPI_SETCURSORS 广播触发重入 ReapplyBlank()。
  restoring_ = true;
  hidden_ = false;
  suspended_ = false;
  InterlockedExchange(&g_needGlobalRestore, 0);
  if (needRestore) {
    RestoreSystemCursorsNow();
    DiagLog(L"[cursor_hider] system cursors restored");
  }
  replacedOemIds_.clear();
  originalAnims_.clear();
  StopWatchdog();
  if (blankCursor_) {
    DestroyCursor(blankCursor_);
    blankCursor_ = nullptr;
  }
  restoring_ = false;
}

bool SystemCursorHider::LookupOriginalAnimation(HCURSOR hCursor, CursorAnimation& out) const {
  if (!hidden_ || !hCursor) return false;
  auto it = originalAnims_.find(hCursor);
  if (it == originalAnims_.end()) return false;
  out = it->second;
  return true;
}

bool SystemCursorHider::IsReplacedSystemCursor(HCURSOR hCursor) const {
  if (!hidden_ || !hCursor) return false;
  return originalAnims_.find(hCursor) != originalAnims_.end();
}
