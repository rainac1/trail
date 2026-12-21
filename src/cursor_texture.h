#pragma once
#include <windows.h>

#include <cstdint>
#include <vector>

// 光标位图：straight alpha BGRA（32bpp，sRGB 编码）。
//
// 保持直通 alpha 以便渲染器在线性光空间完成 DPI 缩放与分级不透明度预烘焙；
// 运行期热路径上没有任何像素操作，只有 visual 的 offset / visible / level 切换。
struct CursorBitmap {
  int width = 0;
  int height = 0;
  int hotX = 0;  // 热点（相对位图左上角）
  int hotY = 0;
  std::vector<uint8_t> pixels;  // width*height*4，B,G,R,A，straight alpha（sRGB）
};

// 动态光标单帧（含该帧播放时长，毫秒）。
struct CursorFrame {
  CursorBitmap bitmap;
  uint32_t durationMs = 67;
};

// 静态或动态光标帧序列（静态光标含 1 帧，动态 .ani 光标含多帧）。
struct CursorAnimation {
  std::vector<CursorFrame> frames;
  bool isAnimated() const { return frames.size() > 1; }
  bool empty() const { return frames.empty(); }
};

// 通过 Windows API（CopyIcon + GetIconInfo + GetDIBits）抓取 hCursor 的像素与热点。
// 失败返回 false（out 不变）。只在光标句柄变化时调用。
bool CaptureCursorBitmap(HCURSOR hCursor, CursorBitmap& out);

// 抓取光标的完整帧序列与每帧时长：
//   - 优先通过 user32!GetCursorFrameInfo 解析 .ani 动态光标的全部步骤与 jiffy 时长；
//   - 若为静态光标或接口不可用，则退回单帧 CaptureCursorBitmap。
bool CaptureCursorAnimation(HCURSOR hCursor, CursorAnimation& out);
