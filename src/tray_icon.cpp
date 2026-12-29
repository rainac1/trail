#include "tray_icon.h"

#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

#include "diag.h"

namespace {

constexpr UINT kTrayIconId = 1;
constexpr UINT kTrayCallbackMsg = WM_APP + 101;
constexpr uint32_t kMinTrayFrameMs = 66;  // ~15 FPS 上限，避免极端 .ani 频繁 IPC 刷新 Explorer
const wchar_t* const kTrayWindowClass = L"TrailTrayHost";
const wchar_t* const kAutoStartKey = L"Software\\Microsoft\\CurrentVersion\\Run";
const wchar_t* const kAutoStartValue = L"Trail";

enum MenuCmd : UINT {
  kCmdToggleEnabled = 1001,
  kCmdModeBlur = 1002,
  kCmdModeArray = 1003,
  kCmdModeBoth = 1004,
  kCmdRestoreCursors = 1005,
  kCmdOpenConfigDir = 1006,
  kCmdToggleAutoStart = 1007,
  kCmdExit = 1008,
};

struct AlphaRect {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
  bool valid = false;
};

const wchar_t* ModeDisplayName(TrailMode mode) {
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

bool GetExePath(wchar_t outPath[MAX_PATH]) {
  const DWORD len = GetModuleFileNameW(nullptr, outPath, MAX_PATH);
  return len > 0 && len < MAX_PATH;
}

bool GetExeDirectory(wchar_t outDir[MAX_PATH]) {
  if (!GetExePath(outDir)) return false;
  wchar_t* sep = std::wcsrchr(outDir, L'\\');
  if (!sep) return false;
  *sep = L'\0';
  return outDir[0] != L'\0';
}

int ComputeTrayIconSize() {
  UINT dpi = GetDpiForSystem();
  if (dpi == 0) dpi = 96;
  const int sm = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
  // 2x 超采样，保证 Windows 11 任务栏高 DPI 缩放下边缘清晰。
  return std::clamp(sm * 2, 32, 64);
}

// 计算动画全帧的联合非透明包围盒（仅当所有帧尺寸一致时使用联合框，防止多帧跳动）。
AlphaRect ComputeUnionOpaqueBounds(const CursorAnimation& anim) {
  if (anim.empty()) return {};
  const int refW = anim.frames[0].bitmap.width;
  const int refH = anim.frames[0].bitmap.height;
  if (refW <= 0 || refH <= 0) return {};

  for (const auto& f : anim.frames) {
    if (f.bitmap.width != refW || f.bitmap.height != refH ||
        f.bitmap.pixels.size() < static_cast<size_t>(refW) * refH * 4) {
      return AlphaRect{0, 0, refW, refH, true};
    }
  }

  int minX = refW;
  int minY = refH;
  int maxX = -1;
  int maxY = -1;

  for (const auto& f : anim.frames) {
    const uint8_t* px = f.bitmap.pixels.data();
    for (int y = 0; y < refH; ++y) {
      for (int x = 0; x < refW; ++x) {
        if (px[(static_cast<size_t>(y) * refW + x) * 4 + 3] > 8) {
          if (x < minX) minX = x;
          if (y < minY) minY = y;
          if (x > maxX) maxX = x;
          if (y > maxY) maxY = y;
        }
      }
    }
  }

  if (maxX < minX || maxY < minY) return {};  // 全透明
  return AlphaRect{minX, minY, maxX + 1, maxY + 1, true};
}

// 双线性采样 straight-alpha BGRA，返回 premultiplied [0..1] (b,g,r,a)。
void SamplePremul(const CursorBitmap& bmp, float sx, float sy, float out[4]) {
  out[0] = out[1] = out[2] = out[3] = 0.0f;
  if (sx < -0.5f || sy < -0.5f || sx > static_cast<float>(bmp.width) - 0.5f ||
      sy > static_cast<float>(bmp.height) - 0.5f) {
    return;
  }
  const int x0 = static_cast<int>(std::floor(sx));
  const int y0 = static_cast<int>(std::floor(sy));
  const float fx = sx - static_cast<float>(x0);
  const float fy = sy - static_cast<float>(y0);

  auto fetch = [&](int x, int y, float p[4]) {
    if (x < 0 || y < 0 || x >= bmp.width || y >= bmp.height) {
      p[0] = p[1] = p[2] = p[3] = 0.0f;
      return;
    }
    const uint8_t* src = &bmp.pixels[(static_cast<size_t>(y) * bmp.width + x) * 4];
    const float a = static_cast<float>(src[3]) / 255.0f;
    p[0] = (static_cast<float>(src[0]) / 255.0f) * a;
    p[1] = (static_cast<float>(src[1]) / 255.0f) * a;
    p[2] = (static_cast<float>(src[2]) / 255.0f) * a;
    p[3] = a;
  };

  float p00[4], p10[4], p01[4], p11[4];
  fetch(x0, y0, p00);
  fetch(x0 + 1, y0, p10);
  fetch(x0, y0 + 1, p01);
  fetch(x0 + 1, y0 + 1, p11);

  const float w00 = (1.0f - fx) * (1.0f - fy);
  const float w10 = fx * (1.0f - fy);
  const float w01 = (1.0f - fx) * fy;
  const float w11 = fx * fy;
  for (int c = 0; c < 4; ++c) {
    out[c] = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
  }
}

void BlendOverPremul(uint8_t* dst, float sb, float sg, float sr, float sa) {
  if (sa <= 0.0f) return;
  const float invA = 1.0f - sa;
  const float db = static_cast<float>(dst[0]) / 255.0f;
  const float dg = static_cast<float>(dst[1]) / 255.0f;
  const float dr = static_cast<float>(dst[2]) / 255.0f;
  const float da = static_cast<float>(dst[3]) / 255.0f;

  dst[0] = static_cast<uint8_t>(std::clamp((sb * sa + db * invA) * 255.0f + 0.5f, 0.0f, 255.0f));
  dst[1] = static_cast<uint8_t>(std::clamp((sg * sa + dg * invA) * 255.0f + 0.5f, 0.0f, 255.0f));
  dst[2] = static_cast<uint8_t>(std::clamp((sr * sa + dr * invA) * 255.0f + 0.5f, 0.0f, 255.0f));
  dst[3] = static_cast<uint8_t>(std::clamp((sa + da * invA) * 255.0f + 0.5f, 0.0f, 255.0f));
}

// 在暂停态图标右下角绘制抗锯齿暂停角标（琥珀色圆点 + 双白竖线 ||）。
void ApplyPausedStyle(std::vector<uint8_t>& bgra, int size) {
  // 1) 轻度降饱和 + 降不透明度
  for (int i = 0; i < size * size; ++i) {
    uint8_t* p = &bgra[static_cast<size_t>(i) * 4];
    if (p[3] == 0) continue;
    const float a = static_cast<float>(p[3]) / 255.0f;
    const float b = (static_cast<float>(p[0]) / 255.0f) / a;
    const float g = (static_cast<float>(p[1]) / 255.0f) / a;
    const float r = (static_cast<float>(p[2]) / 255.0f) / a;
    const float lum = 0.114f * b + 0.587f * g + 0.299f * r;
    const float na = a * 0.62f;
    const float mix = 0.55f;
    const float nb = (b * (1.0f - mix) + lum * mix) * na;
    const float ng = (g * (1.0f - mix) + lum * mix) * na;
    const float nr = (r * (1.0f - mix) + lum * mix) * na;
    p[0] = static_cast<uint8_t>(std::clamp(nb * 255.0f + 0.5f, 0.0f, 255.0f));
    p[1] = static_cast<uint8_t>(std::clamp(ng * 255.0f + 0.5f, 0.0f, 255.0f));
    p[2] = static_cast<uint8_t>(std::clamp(nr * 255.0f + 0.5f, 0.0f, 255.0f));
    p[3] = static_cast<uint8_t>(std::clamp(na * 255.0f + 0.5f, 0.0f, 255.0f));
  }

  // 2) 右下角暂停角标
  const float rOuter = static_cast<float>(size) * 0.27f;
  const float rInner = rOuter - std::max(1.0f, static_cast<float>(size) * 0.04f);
  const float cx = static_cast<float>(size) - rOuter - 0.5f;
  const float cy = static_cast<float>(size) - rOuter - 0.5f;
  const float barHalfH = rInner * 0.52f;
  const float barHalfW = std::max(0.8f, rInner * 0.16f);
  const float barOffset = rInner * 0.30f;

  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      const float dx = static_cast<float>(x) + 0.5f - cx;
      const float dy = static_cast<float>(y) + 0.5f - cy;
      const float dist = std::sqrt(dx * dx + dy * dy);
      const float outerCov = std::clamp(rOuter + 0.5f - dist, 0.0f, 1.0f);
      if (outerCov <= 0.0f) continue;

      uint8_t* p = &bgra[(static_cast<size_t>(y) * size + x) * 4];
      // 深色描边增强浅色任务栏辨识度
      BlendOverPremul(p, 0.08f, 0.08f, 0.10f, outerCov * 0.90f);

      const float innerCov = std::clamp(rInner + 0.5f - dist, 0.0f, 1.0f);
      if (innerCov > 0.0f) {
        // 琥珀色填充 (BGR: 36, 152, 232)
        BlendOverPremul(p, 36.0f / 255.0f, 152.0f / 255.0f, 232.0f / 255.0f, innerCov);

        // 双竖线 ||
        const float ady = std::abs(dy);
        const float covY = std::clamp(barHalfH + 0.5f - ady, 0.0f, 1.0f);
        const float covL = std::clamp(barHalfW + 0.5f - std::abs(dx + barOffset), 0.0f, 1.0f);
        const float covR = std::clamp(barHalfW + 0.5f - std::abs(dx - barOffset), 0.0f, 1.0f);
        const float barCov = covY * std::max(covL, covR) * innerCov;
        if (barCov > 0.0f) {
          BlendOverPremul(p, 1.0f, 1.0f, 1.0f, barCov);
        }
      }
    }
  }
}

HICON CreateIconFromPremulBgra(const std::vector<uint8_t>& bgra, int size) {
  if (size <= 0 || bgra.size() < static_cast<size_t>(size) * size * 4) return nullptr;

  BITMAPV5HEADER bi{};
  bi.bV5Size = sizeof(BITMAPV5HEADER);
  bi.bV5Width = size;
  bi.bV5Height = -size;  // top-down
  bi.bV5Planes = 1;
  bi.bV5BitCount = 32;
  bi.bV5Compression = BI_BITFIELDS;
  bi.bV5RedMask = 0x00FF0000;
  bi.bV5GreenMask = 0x0000FF00;
  bi.bV5BlueMask = 0x000000FF;
  bi.bV5AlphaMask = 0xFF000000;

  void* bits = nullptr;
  HDC hdc = GetDC(nullptr);
  HBITMAP colorBmp = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS,
                                      &bits, nullptr, 0);
  ReleaseDC(nullptr, hdc);
  if (!colorBmp || !bits) {
    if (colorBmp) DeleteObject(colorBmp);
    return nullptr;
  }

  std::memcpy(bits, bgra.data(), static_cast<size_t>(size) * size * 4);

  const size_t maskRowBytes = static_cast<size_t>(((size + 15) / 16) * 2);
  std::vector<uint8_t> zeroMask(maskRowBytes * size, 0);
  HBITMAP maskBmp = CreateBitmap(size, size, 1, 1, zeroMask.data());

  HICON icon = nullptr;
  if (maskBmp) {
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = maskBmp;
    ii.hbmColor = colorBmp;
    icon = CreateIconIndirect(&ii);
    DeleteObject(maskBmp);
  }
  DeleteObject(colorBmp);
  return icon;
}

std::vector<uint8_t> RenderCursorFrameToBgra(const CursorBitmap& bmp, const AlphaRect& bbox,
                                             int iconSize) {
  std::vector<uint8_t> dst(static_cast<size_t>(iconSize) * iconSize * 4, 0);
  if (!bbox.valid || bmp.width <= 0 || bmp.height <= 0) return dst;

  const float bw = static_cast<float>(std::max(1, bbox.right - bbox.left));
  const float bh = static_cast<float>(std::max(1, bbox.bottom - bbox.top));
  const float pad = static_cast<float>(iconSize) * 0.06f;
  const float avail = std::max(1.0f, static_cast<float>(iconSize) - pad * 2.0f);
  const float scale = std::min(avail / bw, avail / bh);

  const float centerSrcX = (static_cast<float>(bbox.left) + static_cast<float>(bbox.right)) * 0.5f;
  const float centerSrcY = (static_cast<float>(bbox.top) + static_cast<float>(bbox.bottom)) * 0.5f;
  const float centerDst = static_cast<float>(iconSize) * 0.5f;

  // 若大幅缩小（> 1.5x），使用 2x2 超采样避免细线丢失或锯齿。
  const int sub = (scale < 0.67f) ? 2 : 1;
  const float invSub = 1.0f / static_cast<float>(sub);
  const float weight = 1.0f / static_cast<float>(sub * sub);

  for (int y = 0; y < iconSize; ++y) {
    for (int x = 0; x < iconSize; ++x) {
      float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      for (int sy = 0; sy < sub; ++sy) {
        const float dy = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * invSub;
        const float srcY = centerSrcY + (dy - centerDst) / scale - 0.5f;
        for (int sx = 0; sx < sub; ++sx) {
          const float dx = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * invSub;
          const float srcX = centerSrcX + (dx - centerDst) / scale - 0.5f;
          float sample[4];
          SamplePremul(bmp, srcX, srcY, sample);
          for (int c = 0; c < 4; ++c) acc[c] += sample[c] * weight;
        }
      }
      uint8_t* p = &dst[(static_cast<size_t>(y) * iconSize + x) * 4];
      p[0] = static_cast<uint8_t>(std::clamp(acc[0] * 255.0f + 0.5f, 0.0f, 255.0f));
      p[1] = static_cast<uint8_t>(std::clamp(acc[1] * 255.0f + 0.5f, 0.0f, 255.0f));
      p[2] = static_cast<uint8_t>(std::clamp(acc[2] * 255.0f + 0.5f, 0.0f, 255.0f));
      p[3] = static_cast<uint8_t>(std::clamp(acc[3] * 255.0f + 0.5f, 0.0f, 255.0f));
    }
  }
  return dst;
}

// 兜底箭头光标（防止初始尚未抓取到系统指针时托盘图标为空）。
std::vector<uint8_t> BuildFallbackArrowBgra(int size) {
  static constexpr const char* kGlyph[16] = {
      "X...............",
      "XX..............",
      "XOX.............",
      "XOOX............",
      "XOOOX...........",
      "XOOOOX..........",
      "XOOOOOX.........",
      "XOOOOOOX........",
      "XOOOOOOOX.......",
      "XOOOOXXXX.......",
      "XOOXOX..........",
      "XOX.XOX.........",
      "XX..XOX.........",
      "X....XOX........",
      ".....XOX........",
      "......XX........",
  };
  CursorBitmap bmp;
  bmp.width = 16;
  bmp.height = 16;
  bmp.pixels.assign(16 * 16 * 4, 0);
  for (int y = 0; y < 16; ++y) {
    for (int x = 0; x < 16; ++x) {
      const char ch = kGlyph[y][x];
      uint8_t* p = &bmp.pixels[(static_cast<size_t>(y) * 16 + x) * 4];
      if (ch == 'X') {
        p[0] = p[1] = p[2] = 20;
        p[3] = 255;
      } else if (ch == 'O') {
        p[0] = p[1] = p[2] = 255;
        p[3] = 255;
      }
    }
  }
  const AlphaRect bbox = {0, 0, 10, 16, true};
  return RenderCursorFrameToBgra(bmp, bbox, size);
}

}  // namespace

TrayIcon::~TrayIcon() {
  Destroy();
}

uint64_t TrayIcon::MsToTicks(uint32_t ms) const {
  return qpcFreq_ * static_cast<uint64_t>(ms) / 1000ULL;
}

bool TrayIcon::Create(HINSTANCE hInstance, uint64_t qpcFreq, const TrayCallbacks& callbacks) {
  Destroy();
  instance_ = hInstance;
  qpcFreq_ = qpcFreq;
  callbacks_ = callbacks;
  iconSize_ = ComputeTrayIconSize();
  msgTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

  std::vector<uint8_t> fb = BuildFallbackArrowBgra(iconSize_);
  fallbackEnabled_ = CreateIconFromPremulBgra(fb, iconSize_);
  ApplyPausedStyle(fb, iconSize_);
  fallbackDisabled_ = CreateIconFromPremulBgra(fb, iconSize_);

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = StaticWndProc;
  wc.hInstance = instance_;
  wc.lpszClassName = kTrayWindowClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    DiagLog(L"[tray] RegisterClassExW failed (error=%lu)", GetLastError());
    Destroy();
    return false;
  }

  // 使用普通隐藏 WS_POPUP 窗口而非 HWND_MESSAGE，以便接收 Explorer 重启的 TaskbarCreated 广播。
  hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kTrayWindowClass, L"TrailTray", WS_POPUP, 0, 0, 0, 0,
                          nullptr, nullptr, instance_, this);
  if (!hwnd_) {
    DiagLog(L"[tray] CreateWindowExW failed (error=%lu)", GetLastError());
    Destroy();
    return false;
  }

  if (!AddNotifyIcon()) {
    DiagLog(L"[tray] Shell_NotifyIconW(NIM_ADD) failed");
  }
  return true;
}

void TrayIcon::Destroy() {
  RemoveNotifyIcon();
  ClearFrames();
  if (fallbackEnabled_) {
    DestroyIcon(fallbackEnabled_);
    fallbackEnabled_ = nullptr;
  }
  if (fallbackDisabled_) {
    DestroyIcon(fallbackDisabled_);
    fallbackDisabled_ = nullptr;
  }
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  callbacks_ = {};
  nextFrameQpc_ = 0;
  frameIdx_ = 0;
}

void TrayIcon::ClearFrames() {
  for (auto& f : frames_) {
    if (f.enabledIcon) DestroyIcon(f.enabledIcon);
    if (f.disabledIcon) DestroyIcon(f.disabledIcon);
  }
  frames_.clear();
  frameIdx_ = 0;
  nextFrameQpc_ = 0;
}

HICON TrayIcon::CurrentIcon() const {
  if (!frames_.empty()) {
    const size_t idx = enabled_ ? (frameIdx_ % frames_.size()) : 0;
    const auto& f = frames_[idx];
    HICON icon = enabled_ ? f.enabledIcon : f.disabledIcon;
    if (icon) return icon;
  }
  return enabled_ ? fallbackEnabled_ : fallbackDisabled_;
}

void TrayIcon::FormatTooltip(wchar_t out[128]) const {
  swprintf_s(out, 128, L"Trail - %ls (%ls)", enabled_ ? L"已启用" : L"已暂停",
             ModeDisplayName(mode_));
}

bool TrayIcon::AddNotifyIcon() {
  if (!hwnd_) return false;
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof(nid);
  nid.hWnd = hwnd_;
  nid.uID = kTrayIconId;
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  nid.uCallbackMessage = kTrayCallbackMsg;
  nid.hIcon = CurrentIcon();
  FormatTooltip(nid.szTip);

  if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
    iconAdded_ = false;
    return false;
  }
  nid.uVersion = NOTIFYICON_VERSION_4;
  Shell_NotifyIconW(NIM_SETVERSION, &nid);
  iconAdded_ = true;
  return true;
}

void TrayIcon::RemoveNotifyIcon() {
  if (!hwnd_ || !iconAdded_) return;
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof(nid);
  nid.hWnd = hwnd_;
  nid.uID = kTrayIconId;
  Shell_NotifyIconW(NIM_DELETE, &nid);
  iconAdded_ = false;
}

bool TrayIcon::UpdateNotifyIcon(UINT flags) {
  if (!hwnd_) return false;
  if (!iconAdded_) return AddNotifyIcon();
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof(nid);
  nid.hWnd = hwnd_;
  nid.uID = kTrayIconId;
  nid.uFlags = flags | NIF_SHOWTIP;
  if (flags & NIF_ICON) nid.hIcon = CurrentIcon();
  if (flags & NIF_TIP) FormatTooltip(nid.szTip);
  return Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
}

void TrayIcon::SetState(bool enabled, TrailMode mode) {
  const bool changed = (enabled_ != enabled || mode_ != mode);
  enabled_ = enabled;
  mode_ = mode;
  if (!enabled_) {
    frameIdx_ = 0;
    nextFrameQpc_ = 0;
  } else if (frames_.size() > 1 && nextFrameQpc_ == 0 && qpcFreq_ > 0) {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const uint32_t ms = std::max(frames_[frameIdx_].durationMs, kMinTrayFrameMs);
    nextFrameQpc_ = static_cast<uint64_t>(now.QuadPart) + MsToTicks(ms);
  }
  if (changed || !iconAdded_) {
    UpdateNotifyIcon(NIF_ICON | NIF_TIP);
  }
}

void TrayIcon::SetCursorAnimation(const CursorAnimation& anim, uint64_t now) {
  if (!hwnd_ || anim.empty()) return;

  const AlphaRect bbox = ComputeUnionOpaqueBounds(anim);
  if (!bbox.valid) return;  // 全透明光标（避免托盘图标变成隐形）

  std::vector<IconFrame> built;
  built.reserve(anim.frames.size());

  for (const auto& f : anim.frames) {
    std::vector<uint8_t> enabledBgra = RenderCursorFrameToBgra(f.bitmap, bbox, iconSize_);
    HICON enabledIcon = CreateIconFromPremulBgra(enabledBgra, iconSize_);
    if (!enabledIcon) continue;

    ApplyPausedStyle(enabledBgra, iconSize_);
    HICON disabledIcon = CreateIconFromPremulBgra(enabledBgra, iconSize_);
    if (!disabledIcon) {
      DestroyIcon(enabledIcon);
      continue;
    }

    const uint32_t ms = anim.isAnimated() ? std::max(f.durationMs, kMinTrayFrameMs) : 0u;
    built.push_back(IconFrame{enabledIcon, disabledIcon, ms});
  }

  if (built.empty()) return;

  ClearFrames();
  frames_ = std::move(built);
  frameIdx_ = 0;
  if (enabled_ && frames_.size() > 1 && qpcFreq_ > 0) {
    nextFrameQpc_ = now + MsToTicks(std::max(frames_[0].durationMs, kMinTrayFrameMs));
  } else {
    nextFrameQpc_ = 0;
  }
  UpdateNotifyIcon(NIF_ICON);
}

uint64_t TrayIcon::NextFrameQpc() const {
  if (!enabled_ || frames_.size() <= 1) return 0;
  return nextFrameQpc_;
}

bool TrayIcon::AdvanceFrame(uint64_t now) {
  if (!enabled_ || frames_.size() <= 1 || nextFrameQpc_ == 0 || now < nextFrameQpc_) {
    return false;
  }
  frameIdx_ = (frameIdx_ + 1) % frames_.size();
  const uint32_t ms = std::max(frames_[frameIdx_].durationMs, kMinTrayFrameMs);
  nextFrameQpc_ = now + MsToTicks(ms);
  UpdateNotifyIcon(NIF_ICON);
  return true;
}

void TrayIcon::ShowContextMenu(POINT anchor) {
  if (!hwnd_) return;

  TrayState state{enabled_, mode_};
  if (callbacks_.getState) {
    state = callbacks_.getState(callbacks_.userData);
  }
  const bool autoStart = IsAutoStartEnabled();

  HMENU modeMenu = CreatePopupMenu();
  HMENU menu = CreatePopupMenu();
  if (!menu || !modeMenu) {
    if (modeMenu) DestroyMenu(modeMenu);
    if (menu) DestroyMenu(menu);
    return;
  }

  AppendMenuW(modeMenu, MF_STRING, kCmdModeBlur, L"动态模糊 (blur)");
  AppendMenuW(modeMenu, MF_STRING, kCmdModeArray, L"离散尾迹 (array)");
  AppendMenuW(modeMenu, MF_STRING, kCmdModeBoth, L"叠加 (both)");
  UINT selectedMode = kCmdModeBlur;
  if (state.mode == TrailMode::Array) selectedMode = kCmdModeArray;
  else if (state.mode == TrailMode::Both) selectedMode = kCmdModeBoth;
  CheckMenuRadioItem(modeMenu, kCmdModeBlur, kCmdModeBoth, selectedMode, MF_BYCOMMAND);

  AppendMenuW(menu, MF_STRING | (state.enabled ? MF_CHECKED : MF_UNCHECKED), kCmdToggleEnabled,
              L"启用效果");
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(modeMenu), L"模式");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCmdRestoreCursors, L"恢复系统光标");
  AppendMenuW(menu, MF_STRING, kCmdOpenConfigDir, L"打开配置目录");
  AppendMenuW(menu, MF_STRING | (autoStart ? MF_CHECKED : MF_UNCHECKED), kCmdToggleAutoStart,
              L"开机自启");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCmdExit, L"退出 (Ctrl+Alt+Q)");

  if (callbacks_.onMenuOpening) {
    callbacks_.onMenuOpening(callbacks_.userData);
  }

  SetForegroundWindow(hwnd_);
  const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                    anchor.x, anchor.y, hwnd_, nullptr);
  PostMessageW(hwnd_, WM_NULL, 0, 0);

  DestroyMenu(menu);  // modeMenu 作为子菜单会随父菜单一同销毁

  TrayAction action = TrayAction::None;
  switch (cmd) {
    case kCmdToggleEnabled:
      action = TrayAction::ToggleEnabled;
      break;
    case kCmdModeBlur:
      action = TrayAction::SetModeBlur;
      break;
    case kCmdModeArray:
      action = TrayAction::SetModeArray;
      break;
    case kCmdModeBoth:
      action = TrayAction::SetModeBoth;
      break;
    case kCmdRestoreCursors:
      action = TrayAction::RestoreCursors;
      break;
    case kCmdOpenConfigDir:
      action = TrayAction::OpenConfigDir;
      break;
    case kCmdToggleAutoStart:
      action = TrayAction::ToggleAutoStart;
      break;
    case kCmdExit:
      action = TrayAction::Exit;
      break;
    default:
      action = TrayAction::None;
      break;
  }

  if (callbacks_.onMenuClosed) {
    callbacks_.onMenuClosed(callbacks_.userData, action);
  }
}

LRESULT CALLBACK TrayIcon::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  TrayIcon* self = nullptr;
  if (msg == WM_NCCREATE) {
    const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
    self = static_cast<TrayIcon*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<TrayIcon*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (self) return self->HandleMessage(msg, wParam, lParam);
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TrayIcon::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == kTrayCallbackMsg) {
    const UINT evt = LOWORD(lParam);
    // 左键单击/双击（NIN_SELECT / WM_LBUTTONUP / WM_LBUTTONDBLCLK）按需求保持无功能。
    if (evt == WM_CONTEXTMENU) {
      POINT pt{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)};
      if (pt.x == 0 && pt.y == 0) GetCursorPos(&pt);
      ShowContextMenu(pt);
    }
    return 0;
  }
  if (msgTaskbarCreated_ != 0 && msg == msgTaskbarCreated_) {
    DiagLog(L"[tray] TaskbarCreated -> re-adding tray icon");
    AddNotifyIcon();
    return 0;
  }
  return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

bool TrayIcon::IsAutoStartEnabled() {
  wchar_t val[MAX_PATH + 16]{};
  DWORD bytes = sizeof(val);
  DWORD type = 0;
  const LSTATUS st =
      RegGetValueW(HKEY_CURRENT_USER, kAutoStartKey, kAutoStartValue, RRF_RT_REG_SZ, &type, val,
                   &bytes);
  return st == ERROR_SUCCESS && val[0] != L'\0';
}

bool TrayIcon::SetAutoStartEnabled(bool enable) {
  HKEY key = nullptr;
  const LSTATUS openSt = RegCreateKeyExW(HKEY_CURRENT_USER, kAutoStartKey, 0, nullptr, 0,
                                         KEY_SET_VALUE, nullptr, &key, nullptr);
  if (openSt != ERROR_SUCCESS) return false;

  LSTATUS st = ERROR_SUCCESS;
  if (enable) {
    wchar_t exePath[MAX_PATH]{};
    if (!GetExePath(exePath)) {
      RegCloseKey(key);
      return false;
    }
    wchar_t quoted[MAX_PATH + 4]{};
    const int n = swprintf_s(quoted, L"\"%ls\"", exePath);
    if (n <= 0) {
      RegCloseKey(key);
      return false;
    }
    const DWORD bytes = static_cast<DWORD>((n + 1) * sizeof(wchar_t));
    st = RegSetValueExW(key, kAutoStartValue, 0, REG_SZ,
                        reinterpret_cast<const BYTE*>(quoted), bytes);
  } else {
    st = RegDeleteValueW(key, kAutoStartValue);
    if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
  }

  RegCloseKey(key);
  return st == ERROR_SUCCESS;
}

bool TrayIcon::OpenExeDirectory() {
  wchar_t dir[MAX_PATH]{};
  if (!GetExeDirectory(dir)) return false;
  const HINSTANCE res = ShellExecuteW(nullptr, L"open", dir, nullptr, nullptr, SW_SHOWNORMAL);
  return reinterpret_cast<INT_PTR>(res) > 32;
}
