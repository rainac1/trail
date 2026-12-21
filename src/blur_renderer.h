#pragma once
#include <windows.h>
#include <wrl/client.h>

#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <vector>

#include "cursor_texture.h"
#include "motion_blur_math.h"

// 方案 1：KWin 同款单通 Slab-Clipped Multi-Tap Gather + 分桶 IDCompositionSurface。
//   - 无 vsync 同步：完全由输入事件 + 到期定时器驱动，单个 Commit() 原子提交偏移与像素。
//   - 隐藏系统光标模式下，静止时自动收敛为 1-tap 清晰光标；移动时在单次 Draw 内对全部
//     活性段在线性光空间积分，再按 HDR(linear scRGB) / SDR(双端点逆 gamma) 编码输出。
class BlurRenderer {
 public:
  enum class FrameResult {
    Ok,
    Failed,
    RecreateDevice,
  };

  struct Stats {
    uint64_t lastRasterTicks = 0;
    uint64_t lastCommitTicks = 0;
    uint32_t lastBboxPixels = 0;
    uint32_t lastSegments = 0;
    uint32_t surfaceAllocs = 0;
  };

  bool Initialize(HWND hwnd, const RECT& windowRect, UINT dpi, uint64_t qpcFreq,
                  bool advancedColor, double opacity = 1.0);
  // 共享宿主的 D3D11/DComp 设备与根视觉（用于 both 模式：挂载于最顶层，位于离散尾迹之上）。
  bool InitializeShared(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dCtx,
                        IDCompositionDesktopDevice* dcompDevice, IDCompositionVisual2* parentRoot,
                        const RECT& windowRect, UINT dpi, uint64_t qpcFreq,
                        bool advancedColor, double opacity = 1.0);
  void Shutdown();

  bool ready() const { return initialized_; }
  bool DeviceValid();

  MotionBlur::CursorMetrics cursorMetrics() const;
  bool isCursorAnimated() const { return cursorFrames_.size() > 1; }
  uint64_t NextCursorFrameQpc() const;
  // 若当前已到下一动画帧时刻则切换索引并返回 true（零 GPU 上传）。
  bool AdvanceCursorFrame(uint64_t now);

  const Stats& stats() const { return stats_; }
  void ResetFrameStats() {
    stats_.lastRasterTicks = 0;
    stats_.lastCommitTicks = 0;
    stats_.lastBboxPixels = 0;
    stats_.lastSegments = 0;
  }

  FrameResult SetMonitorGeometry(const RECT& windowRect, UINT dpi, bool advancedColor,
                                 bool* needCursorReupload, bool autoCommit = true);
  bool SetCursorBitmap(const CursorBitmap& bmp);
  bool SetCursorAnimation(const CursorAnimation& anim, uint64_t now);

  // 根据已构建的运动模糊路径渲染到局部 Surface 并原子 Commit（autoCommit=false 时由宿主统一提交）。
  FrameResult Render(const MotionBlur::Path& path, bool* committed, bool autoCommit = true);

  // 立即隐藏叠加层视觉（例如光标被应用 HideCursor 隐藏时）。
  void Hide(bool autoCommit = true);

 private:
  HRESULT CreateShadersAndStates();
  HRESULT EnsureSurface(int needW, int needH);
  bool InitializeSurfaceClear(int capW, int capH);
  FrameResult CommitNow(bool* committed);
  void LogFailureOnce(const wchar_t* step, HRESULT hr);

  Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dCtx_;
  Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> dcompDevice_;
  Microsoft::WRL::ComPtr<IDCompositionTarget> target_;
  Microsoft::WRL::ComPtr<IDCompositionVisual2> parentRoot_;
  Microsoft::WRL::ComPtr<IDCompositionVisual2> root_;
  Microsoft::WRL::ComPtr<IDCompositionVisual3> blurVisual_;
  bool ownsDevice_ = true;
  Microsoft::WRL::ComPtr<IDCompositionSurface> surface_;

  Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> cb_;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterState_;
  Microsoft::WRL::ComPtr<ID3D11BlendState> blendOff_;

  struct CursorGpuFrame {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    MotionBlur::CursorMetrics metrics{};
    uint64_t durationTicks = 0;
  };
  std::vector<CursorGpuFrame> cursorFrames_;
  size_t cursorFrameIdx_ = 0;
  uint64_t nextCursorFrameQpc_ = 0;

  RECT rect_{};
  UINT dpi_ = 96;
  uint64_t qpcFreq_ = 0;
  double opacity_ = 1.0;
  bool advancedColor_ = false;
  bool initialized_ = false;
  bool visible_ = false;
  bool hasCursorBitmap_ = false;
  bool loggedFailure_ = false;

  int spriteW_ = 0;
  int spriteH_ = 0;
  int surfCapW_ = 0;
  int surfCapH_ = 0;
  MotionBlur::CursorMetrics cursorMetrics_{};
  Stats stats_{};
};
