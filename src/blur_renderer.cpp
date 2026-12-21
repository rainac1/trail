#include "blur_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "blur_gather_ps.h"
#include "blur_gather_vs.h"
#include "diag.h"

namespace {

constexpr int kMinSurfaceExtent = 256;
constexpr int kSurfaceBucketAlign = 64;

struct alignas(16) GatherCBData {
  float bounds[4];
  float cursorSizeInv[4];
  float hotspotHead[4];
  float params[4];
  float segments[64][4];
  float segWeights[64][4];
};

bool IsDeviceLost(HRESULT hr) {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

uint64_t QpcNow() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<uint64_t>(t.QuadPart);
}

int AlignUp(int v, int align) {
  return ((v + align - 1) / align) * align;
}

void LogHr(const wchar_t* step, HRESULT hr) {
  DiagLog(L"[BlurGather] %ls failed: 0x%08X", step, static_cast<unsigned>(hr));
}

void LogAdapterDiagnostics(ID3D11Device* device) {
  if (!DiagLogEnabled() || !device) return;
  Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) &&
      SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
      DiagLog(L"[diag] adapter: %ls (vendor 0x%04X, device 0x%04X, VRAM %llu MB)", desc.Description,
              desc.VendorId, desc.DeviceId,
              static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024 * 1024));
    }
  }
}

double SrgbToLinear(double c) {
  if (c <= 0.0) return 0.0;
  if (c >= 1.0) return 1.0;
  return (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
}

uint16_t FloatToHalf(float f) {
  // IEEE 754 float32 -> float16 (clamped to [0, 1] for cursor pixels).
  if (f <= 0.0f) return 0;
  if (f >= 1.0f) return 0x3C00;
  uint32_t x = 0;
  std::memcpy(&x, &f, sizeof(x));
  const uint32_t sign = (x >> 16) & 0x8000u;
  int exp = static_cast<int>((x >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = x & 0x007FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    mant |= 0x00800000u;
    const uint32_t shift = static_cast<uint32_t>(14 - exp);
    const uint32_t halfMant = mant >> shift;
    return static_cast<uint16_t>(sign | halfMant);
  }
  if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

// 将 straight sRGB BGRA 光标在线性光预乘空间缩放到 (tw, th) 并编码为 R16G16B16A16_FLOAT。
void BuildLinearPremulCursorHalf(const CursorBitmap& src, int tw, int th, int& outHotX,
                                 int& outHotY, std::vector<uint16_t>& outHalf) {
  outHalf.assign(static_cast<size_t>(tw) * th * 4, 0);
  outHotX = (src.width > 0)
                ? static_cast<int>(std::lround(static_cast<double>(src.hotX) * tw / src.width))
                : 0;
  outHotY = (src.height > 0)
                ? static_cast<int>(std::lround(static_cast<double>(src.hotY) * th / src.height))
                : 0;
  if (src.width <= 0 || src.height <= 0 ||
      src.pixels.size() < static_cast<size_t>(src.width) * src.height * 4) {
    return;
  }

  const size_t srcCount = static_cast<size_t>(src.width) * src.height;
  std::vector<float> srcPremul(srcCount * 4, 0.0f);
  for (size_t i = 0; i < srcCount; ++i) {
    const uint8_t* p = &src.pixels[i * 4];
    const double a = static_cast<double>(p[3]) / 255.0;
    if (a <= 0.0) continue;
    float* q = &srcPremul[i * 4];
    // Texture format is R,G,B,A while source CursorBitmap is B,G,R,A.
    q[0] = static_cast<float>(SrgbToLinear(static_cast<double>(p[2]) / 255.0) * a);
    q[1] = static_cast<float>(SrgbToLinear(static_cast<double>(p[1]) / 255.0) * a);
    q[2] = static_cast<float>(SrgbToLinear(static_cast<double>(p[0]) / 255.0) * a);
    q[3] = static_cast<float>(a);
  }

  if (src.width == tw && src.height == th) {
    for (size_t i = 0; i < srcCount * 4; ++i) {
      outHalf[i] = FloatToHalf(srcPremul[i]);
    }
    return;
  }

  const double sx = static_cast<double>(src.width) / tw;
  const double sy = static_cast<double>(src.height) / th;
  for (int y = 0; y < th; ++y) {
    const double y0 = y * sy;
    const double y1 = y0 + sy;
    const int yyBegin = static_cast<int>(std::floor(y0));
    const int yyEnd = std::min(src.height, static_cast<int>(std::ceil(y1)));
    for (int x = 0; x < tw; ++x) {
      const double x0 = x * sx;
      const double x1 = x0 + sx;
      const int xxBegin = static_cast<int>(std::floor(x0));
      const int xxEnd = std::min(src.width, static_cast<int>(std::ceil(x1)));
      double r = 0.0, g = 0.0, b = 0.0, a = 0.0, wsum = 0.0;
      for (int yy = yyBegin; yy < yyEnd; ++yy) {
        const double wy =
            std::min(y1, static_cast<double>(yy + 1)) - std::max(y0, static_cast<double>(yy));
        if (wy <= 0.0) continue;
        for (int xx = xxBegin; xx < xxEnd; ++xx) {
          const double wx =
              std::min(x1, static_cast<double>(xx + 1)) - std::max(x0, static_cast<double>(xx));
          if (wx <= 0.0) continue;
          const double w = wx * wy;
          const float* p = &srcPremul[(static_cast<size_t>(yy) * src.width + xx) * 4];
          r += p[0] * w;
          g += p[1] * w;
          b += p[2] * w;
          a += p[3] * w;
          wsum += w;
        }
      }
      if (wsum > 0.0) {
        const size_t idx = (static_cast<size_t>(y) * tw + x) * 4;
        outHalf[idx + 0] = FloatToHalf(static_cast<float>(r / wsum));
        outHalf[idx + 1] = FloatToHalf(static_cast<float>(g / wsum));
        outHalf[idx + 2] = FloatToHalf(static_cast<float>(b / wsum));
        outHalf[idx + 3] = FloatToHalf(static_cast<float>(a / wsum));
      }
    }
  }
}

}  // namespace

bool BlurRenderer::Initialize(HWND hwnd, const RECT& windowRect, UINT dpi, uint64_t qpcFreq,
                              bool advancedColor, double opacity) {
  Shutdown();
  if (!hwnd || qpcFreq == 0) return false;

  auto fail = [&]() {
    Shutdown();
    return false;
  };

  const UINT deviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, deviceFlags, nullptr,
                                 0, D3D11_SDK_VERSION, &d3dDevice_, &fl, &d3dCtx_);
  if (FAILED(hr)) {
    LogHr(L"D3D11CreateDevice", hr);
    return fail();
  }
  LogAdapterDiagnostics(d3dDevice_.Get());

  Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
  hr = d3dDevice_.As(&dxgiDevice);
  if (FAILED(hr)) return fail();

  hr = DCompositionCreateDevice3(dxgiDevice.Get(), IID_PPV_ARGS(&dcompDevice_));
  if (FAILED(hr)) {
    LogHr(L"DCompositionCreateDevice3", hr);
    return fail();
  }
  hr = dcompDevice_->CreateTargetForHwnd(hwnd, TRUE, &target_);
  if (FAILED(hr)) return fail();
  ownsDevice_ = true;

  return InitializeShared(d3dDevice_.Get(), d3dCtx_.Get(), dcompDevice_.Get(), nullptr, windowRect,
                          dpi, qpcFreq, advancedColor, opacity);
}

bool BlurRenderer::InitializeShared(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dCtx,
                                    IDCompositionDesktopDevice* dcompDevice,
                                    IDCompositionVisual2* parentRoot, const RECT& windowRect,
                                    UINT dpi, uint64_t qpcFreq, bool advancedColor,
                                    double opacity) {
  const bool standaloneInit = (parentRoot == nullptr && target_ != nullptr);
  if (!standaloneInit) Shutdown();
  if (!d3dDevice || !d3dCtx || !dcompDevice || qpcFreq == 0) return false;

  d3dDevice_ = d3dDevice;
  d3dCtx_ = d3dCtx;
  dcompDevice_ = dcompDevice;
  parentRoot_ = parentRoot;
  ownsDevice_ = standaloneInit;

  rect_ = windowRect;
  dpi_ = dpi ? dpi : 96;
  qpcFreq_ = qpcFreq;
  advancedColor_ = advancedColor;
  opacity_ = (std::isfinite(opacity) && opacity >= 0.0) ? std::min(opacity, 8.0) : 1.0;

  spriteW_ = GetSystemMetricsForDpi(SM_CXCURSOR, dpi_);
  spriteH_ = GetSystemMetricsForDpi(SM_CYCURSOR, dpi_);
  if (spriteW_ <= 0 || spriteH_ <= 0) return false;
  cursorMetrics_ = MotionBlur::CursorMetrics{static_cast<float>(spriteW_),
                                             static_cast<float>(spriteH_), 0.0f, 0.0f};

  auto fail = [&]() {
    Shutdown();
    return false;
  };

  HRESULT hr = CreateShadersAndStates();
  if (FAILED(hr)) {
    LogHr(L"CreateShadersAndStates", hr);
    return fail();
  }

  hr = dcompDevice_->CreateVisual(&root_);
  if (FAILED(hr)) return fail();
  if (parentRoot_) {
    hr = parentRoot_->AddVisual(root_.Get(), FALSE, nullptr);
  } else {
    hr = target_->SetRoot(root_.Get());
  }
  if (FAILED(hr)) return fail();

  Microsoft::WRL::ComPtr<IDCompositionVisual2> baseVis;
  hr = dcompDevice_->CreateVisual(&baseVis);
  if (FAILED(hr)) return fail();
  hr = baseVis.As(&blurVisual_);
  if (FAILED(hr)) return fail();

  blurVisual_->SetOpacityMode(DCOMPOSITION_OPACITY_MODE_MULTIPLY);
  blurVisual_->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
  blurVisual_->SetVisible(FALSE);
  hr = root_->AddVisual(blurVisual_.Get(), FALSE, nullptr);
  if (FAILED(hr)) return fail();

  hr = EnsureSurface(kMinSurfaceExtent, kMinSurfaceExtent);
  if (FAILED(hr)) {
    LogHr(L"EnsureSurface(init)", hr);
    return fail();
  }

  if (ownsDevice_) {
    hr = dcompDevice_->Commit();
    if (FAILED(hr)) return fail();
  }

  initialized_ = true;
  visible_ = false;
  hasCursorBitmap_ = false;
  loggedFailure_ = false;
  DiagLog(L"[BlurGather] initialized: cursor=%dx%d dpi=%u opacity=%.2f color=%ls shared=%d",
          spriteW_, spriteH_, dpi_, opacity_,
          advancedColor_ ? L"linear(HDR/ACM)" : L"sRGB(SDR)", ownsDevice_ ? 0 : 1);
  return true;
}

void BlurRenderer::Shutdown() {
  if (ownsDevice_ && target_) {
    target_->SetRoot(nullptr);
  } else if (parentRoot_ && root_) {
    parentRoot_->RemoveVisual(root_.Get());
  }
  blurVisual_.Reset();
  root_.Reset();
  parentRoot_.Reset();
  target_.Reset();
  surface_.Reset();
  cursorFrames_.clear();
  cursorFrameIdx_ = 0;
  nextCursorFrameQpc_ = 0;
  blendOff_.Reset();
  rasterState_.Reset();
  sampler_.Reset();
  cb_.Reset();
  ps_.Reset();
  vs_.Reset();
  dcompDevice_.Reset();
  d3dCtx_.Reset();
  d3dDevice_.Reset();
  ownsDevice_ = true;

  surfCapW_ = 0;
  surfCapH_ = 0;
  spriteW_ = 0;
  spriteH_ = 0;
  cursorMetrics_ = MotionBlur::CursorMetrics{};
  visible_ = false;
  hasCursorBitmap_ = false;
  initialized_ = false;
  stats_ = Stats{};
}

HRESULT BlurRenderer::CreateShadersAndStates() {
  HRESULT hr = d3dDevice_->CreateVertexShader(g_blurGatherVS, sizeof(g_blurGatherVS), nullptr, &vs_);
  if (FAILED(hr)) return hr;
  hr = d3dDevice_->CreatePixelShader(g_blurGatherPS, sizeof(g_blurGatherPS), nullptr, &ps_);
  if (FAILED(hr)) return hr;

  D3D11_BUFFER_DESC cbDesc{};
  cbDesc.ByteWidth = sizeof(GatherCBData);
  cbDesc.Usage = D3D11_USAGE_DYNAMIC;
  cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  hr = d3dDevice_->CreateBuffer(&cbDesc, nullptr, &cb_);
  if (FAILED(hr)) return hr;

  D3D11_SAMPLER_DESC sampDesc{};
  sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
  hr = d3dDevice_->CreateSamplerState(&sampDesc, &sampler_);
  if (FAILED(hr)) return hr;

  D3D11_RASTERIZER_DESC rsDesc{};
  rsDesc.FillMode = D3D11_FILL_SOLID;
  rsDesc.CullMode = D3D11_CULL_NONE;
  rsDesc.ScissorEnable = TRUE;
  hr = d3dDevice_->CreateRasterizerState(&rsDesc, &rasterState_);
  if (FAILED(hr)) return hr;

  D3D11_BLEND_DESC blendDesc{};
  blendDesc.RenderTarget[0].BlendEnable = FALSE;
  blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  hr = d3dDevice_->CreateBlendState(&blendDesc, &blendOff_);
  return hr;
}

bool BlurRenderer::InitializeSurfaceClear(int capW, int capH) {
  POINT offset{0, 0};
  Microsoft::WRL::ComPtr<IDXGISurface> dxgiSurf;
  // 新建 IDCompositionSurface 的首次 BeginDraw 必须传 nullptr 覆盖全表面。
  HRESULT hr = surface_->BeginDraw(nullptr, IID_PPV_ARGS(&dxgiSurf), &offset);
  if (FAILED(hr)) {
    LogHr(L"surface BeginDraw(init clear)", hr);
    return false;
  }

  Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
  hr = dxgiSurf.As(&tex);
  if (SUCCEEDED(hr)) hr = d3dDevice_->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
  if (SUCCEEDED(hr)) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(d3dCtx_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      auto* cb = reinterpret_cast<GatherCBData*>(mapped.pData);
      std::memset(cb, 0, sizeof(GatherCBData));
      const int negOne = -1;
      std::memcpy(&cb->params[2], &negOne, sizeof(negOne));
      d3dCtx_->Unmap(cb_.Get(), 0);
    }

    ID3D11RenderTargetView* rtvPtr = rtv.Get();
    d3dCtx_->OMSetRenderTargets(1, &rtvPtr, nullptr);
    d3dCtx_->OMSetBlendState(blendOff_.Get(), nullptr, 0xFFFFFFFF);
    d3dCtx_->RSSetState(rasterState_.Get());

    const D3D11_VIEWPORT vp{static_cast<float>(offset.x), static_cast<float>(offset.y),
                            static_cast<float>(capW),     static_cast<float>(capH),
                            0.0f,                         1.0f};
    const D3D11_RECT sc{offset.x, offset.y, offset.x + capW, offset.y + capH};
    d3dCtx_->RSSetViewports(1, &vp);
    d3dCtx_->RSSetScissorRects(1, &sc);
    d3dCtx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx_->IASetInputLayout(nullptr);
    d3dCtx_->VSSetShader(vs_.Get(), nullptr, 0);
    d3dCtx_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    d3dCtx_->PSSetShader(ps_.Get(), nullptr, 0);
    d3dCtx_->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    d3dCtx_->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    d3dCtx_->OMSetRenderTargets(1, &nullRtv, nullptr);
  }

  rtv.Reset();
  tex.Reset();
  dxgiSurf.Reset();
  const HRESULT endHr = surface_->EndDraw();
  return SUCCEEDED(hr) && SUCCEEDED(endHr);
}

HRESULT BlurRenderer::EnsureSurface(int needW, int needH) {
  const int maxW = std::max(1, static_cast<int>(rect_.right - rect_.left));
  const int maxH = std::max(1, static_cast<int>(rect_.bottom - rect_.top));
  needW = std::min(needW, maxW);
  needH = std::min(needH, maxH);
  if (surface_ && surfCapW_ >= needW && surfCapH_ >= needH) return S_OK;

  // 单调只扩不缩，避免横/竖交替快甩时反复缩小另一边导致高频 CreateSurface 重建。
  const int targetW = std::max(surfCapW_, needW);
  const int targetH = std::max(surfCapH_, needH);
  const int newW = std::min(maxW, std::max(kMinSurfaceExtent, AlignUp(targetW, kSurfaceBucketAlign)));
  const int newH = std::min(maxH, std::max(kMinSurfaceExtent, AlignUp(targetH, kSurfaceBucketAlign)));

  Microsoft::WRL::ComPtr<IDCompositionSurface> created;
  const HRESULT hr = dcompDevice_->CreateSurface(static_cast<UINT>(newW), static_cast<UINT>(newH),
                                                 DXGI_FORMAT_B8G8R8A8_UNORM,
                                                 DXGI_ALPHA_MODE_PREMULTIPLIED, &created);
  if (FAILED(hr)) return hr;

  surface_ = std::move(created);
  surfCapW_ = newW;
  surfCapH_ = newH;
  ++stats_.surfaceAllocs;

  if (!InitializeSurfaceClear(newW, newH)) {
    surface_.Reset();
    surfCapW_ = 0;
    surfCapH_ = 0;
    return E_FAIL;
  }

  return blurVisual_->SetContent(surface_.Get());
}

MotionBlur::CursorMetrics BlurRenderer::cursorMetrics() const {
  if (!cursorFrames_.empty() && cursorFrameIdx_ < cursorFrames_.size()) {
    return cursorFrames_[cursorFrameIdx_].metrics;
  }
  return cursorMetrics_;
}

uint64_t BlurRenderer::NextCursorFrameQpc() const {
  if (!initialized_ || !visible_ || cursorFrames_.size() <= 1) return 0;
  return nextCursorFrameQpc_;
}

bool BlurRenderer::AdvanceCursorFrame(uint64_t now) {
  if (!initialized_ || !visible_ || cursorFrames_.size() <= 1 || nextCursorFrameQpc_ == 0) {
    return false;
  }
  if (now < nextCursorFrameQpc_) return false;

  cursorFrameIdx_ = (cursorFrameIdx_ + 1) % cursorFrames_.size();
  const uint64_t dur = std::max<uint64_t>(1, cursorFrames_[cursorFrameIdx_].durationTicks);
  // 若休眠/隐藏导致错过多个周期，直接对齐到 now + dur，避免连续追赶闪烁。
  nextCursorFrameQpc_ =
      (now >= nextCursorFrameQpc_ + dur) ? (now + dur) : (nextCursorFrameQpc_ + dur);
  return true;
}

bool BlurRenderer::DeviceValid() {
  if (!initialized_ || !d3dDevice_) return false;
  const HRESULT reason = d3dDevice_->GetDeviceRemovedReason();
  if (FAILED(reason)) {
    DiagLog(L"[BlurGather] device removed: 0x%08X", static_cast<unsigned>(reason));
    return false;
  }
  return true;
}

BlurRenderer::FrameResult BlurRenderer::SetMonitorGeometry(const RECT& windowRect, UINT dpi,
                                                           bool advancedColor,
                                                           bool* needCursorReupload,
                                                           bool autoCommit) {
  if (needCursorReupload) *needCursorReupload = false;
  if (!initialized_ || !dcompDevice_) return FrameResult::RecreateDevice;

  rect_ = windowRect;
  dpi_ = dpi ? dpi : 96;
  advancedColor_ = advancedColor;

  const int newW = GetSystemMetricsForDpi(SM_CXCURSOR, dpi_);
  const int newH = GetSystemMetricsForDpi(SM_CYCURSOR, dpi_);
  if (newW <= 0 || newH <= 0) return FrameResult::Failed;

  if (newW != spriteW_ || newH != spriteH_) {
    spriteW_ = newW;
    spriteH_ = newH;
    cursorMetrics_ = MotionBlur::CursorMetrics{static_cast<float>(spriteW_),
                                               static_cast<float>(spriteH_), 0.0f, 0.0f};
    cursorFrames_.clear();
    cursorFrameIdx_ = 0;
    nextCursorFrameQpc_ = 0;
    hasCursorBitmap_ = false;
    if (needCursorReupload) *needCursorReupload = true;
  }

  // 若旧桶超过新显示器尺寸则释放重建。
  const int maxW = std::max(1, static_cast<int>(rect_.right - rect_.left));
  const int maxH = std::max(1, static_cast<int>(rect_.bottom - rect_.top));
  if (surfCapW_ > maxW || surfCapH_ > maxH) {
    surface_.Reset();
    surfCapW_ = 0;
    surfCapH_ = 0;
    const HRESULT hr = EnsureSurface(std::min(kMinSurfaceExtent, maxW),
                                     std::min(kMinSurfaceExtent, maxH));
    if (FAILED(hr)) return IsDeviceLost(hr) ? FrameResult::RecreateDevice : FrameResult::Failed;
  }

  if (visible_) {
    blurVisual_->SetVisible(FALSE);
    visible_ = false;
    return autoCommit ? CommitNow(nullptr) : FrameResult::Ok;
  }
  return FrameResult::Ok;
}

bool BlurRenderer::SetCursorBitmap(const CursorBitmap& bmp) {
  CursorAnimation anim;
  anim.frames.push_back(CursorFrame{bmp, 0u});
  return SetCursorAnimation(anim, 0);
}

bool BlurRenderer::SetCursorAnimation(const CursorAnimation& anim, uint64_t now) {
  if (!initialized_ || !d3dDevice_ || anim.empty()) return false;

  std::vector<CursorGpuFrame> uploaded;
  uploaded.reserve(anim.frames.size());
  std::vector<uint16_t> halfPixels;

  for (const CursorFrame& frame : anim.frames) {
    if (frame.bitmap.width <= 0 || frame.bitmap.height <= 0) continue;

    int hotX = 0;
    int hotY = 0;
    BuildLinearPremulCursorHalf(frame.bitmap, spriteW_, spriteH_, hotX, hotY, halfPixels);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(spriteW_);
    desc.Height = static_cast<UINT>(spriteH_);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = halfPixels.data();
    init.SysMemPitch = static_cast<UINT>(spriteW_) * 8;

    CursorGpuFrame gpuFrame;
    HRESULT hr = d3dDevice_->CreateTexture2D(&desc, &init, &gpuFrame.tex);
    if (FAILED(hr)) {
      LogHr(L"CreateTexture2D(cursor)", hr);
      return false;
    }
    hr = d3dDevice_->CreateShaderResourceView(gpuFrame.tex.Get(), nullptr, &gpuFrame.srv);
    if (FAILED(hr)) {
      LogHr(L"CreateSRV(cursor)", hr);
      return false;
    }
    gpuFrame.metrics = MotionBlur::CursorMetrics{static_cast<float>(spriteW_),
                                                 static_cast<float>(spriteH_),
                                                 static_cast<float>(hotX),
                                                 static_cast<float>(hotY)};
    const uint32_t ms = (frame.durationMs > 0) ? frame.durationMs : 67u;
    gpuFrame.durationTicks =
        std::max<uint64_t>(1, static_cast<uint64_t>(ms) * qpcFreq_ / 1000ULL);
    uploaded.push_back(std::move(gpuFrame));
  }

  if (uploaded.empty()) return false;
  cursorFrames_ = std::move(uploaded);
  cursorFrameIdx_ = 0;
  cursorMetrics_ = cursorFrames_[0].metrics;
  if (cursorFrames_.size() > 1) {
    const uint64_t baseNow = now ? now : QpcNow();
    nextCursorFrameQpc_ = baseNow + cursorFrames_[0].durationTicks;
  } else {
    nextCursorFrameQpc_ = 0;
  }
  hasCursorBitmap_ = true;
  return true;
}

BlurRenderer::FrameResult BlurRenderer::Render(const MotionBlur::Path& path, bool* committed,
                                               bool autoCommit) {
  if (committed) *committed = false;
  if (!initialized_ || !dcompDevice_) return FrameResult::RecreateDevice;
  ResetFrameStats();

  if (!hasCursorBitmap_ || cursorFrames_.empty() || !path.valid) {
    if (visible_) {
      blurVisual_->SetVisible(FALSE);
      visible_ = false;
      if (!autoCommit) {
        if (committed) *committed = true;
        return FrameResult::Ok;
      }
      return CommitNow(committed);
    }
    return FrameResult::Ok;
  }
  const CursorGpuFrame& activeFrame = cursorFrames_[cursorFrameIdx_ % cursorFrames_.size()];
  cursorMetrics_ = activeFrame.metrics;

  const int monW = static_cast<int>(rect_.right - rect_.left);
  const int monH = static_cast<int>(rect_.bottom - rect_.top);
  RECT b = path.bounds;
  b.left = std::max<LONG>(0, b.left);
  b.top = std::max<LONG>(0, b.top);
  b.right = std::min<LONG>(monW, b.right);
  b.bottom = std::min<LONG>(monH, b.bottom);
  const int w = static_cast<int>(b.right - b.left);
  const int h = static_cast<int>(b.bottom - b.top);
  if (w <= 0 || h <= 0) {
    if (visible_) {
      blurVisual_->SetVisible(FALSE);
      visible_ = false;
      if (!autoCommit) {
        if (committed) *committed = true;
        return FrameResult::Ok;
      }
      return CommitNow(committed);
    }
    return FrameResult::Ok;
  }

  const uint64_t rasterStart = QpcNow();
  HRESULT hr = EnsureSurface(w, h);
  if (FAILED(hr)) {
    LogHr(L"EnsureSurface", hr);
    return IsDeviceLost(hr) ? FrameResult::RecreateDevice : FrameResult::Failed;
  }

  // 上传常量缓冲（单次 Draw）。
  const int segCount =
      path.stationary ? 0 : static_cast<int>(std::min(path.vertices.size() - 1,
                                                      MotionBlur::kMaxSegments));
  D3D11_MAPPED_SUBRESOURCE mapped{};
  hr = d3dCtx_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
  if (FAILED(hr)) {
    return IsDeviceLost(hr) ? FrameResult::RecreateDevice : FrameResult::Failed;
  }
  auto* cb = reinterpret_cast<GatherCBData*>(mapped.pData);
  cb->bounds[0] = static_cast<float>(b.left);
  cb->bounds[1] = static_cast<float>(b.top);
  cb->bounds[2] = static_cast<float>(b.right);
  cb->bounds[3] = static_cast<float>(b.bottom);
  cb->cursorSizeInv[0] = cursorMetrics_.width;
  cb->cursorSizeInv[1] = cursorMetrics_.height;
  cb->cursorSizeInv[2] = 1.0f / cursorMetrics_.width;
  cb->cursorSizeInv[3] = 1.0f / cursorMetrics_.height;
  cb->hotspotHead[0] = cursorMetrics_.hotX;
  cb->hotspotHead[1] = cursorMetrics_.hotY;
  cb->hotspotHead[2] = path.headX;
  cb->hotspotHead[3] = path.headY;
  cb->params[0] = static_cast<float>(path.stationary ? std::min(opacity_, 1.0) : opacity_);
  cb->params[1] = path.dwellWeight;
  std::memcpy(&cb->params[2], &segCount, sizeof(segCount));
  const int adv = advancedColor_ ? 1 : 0;
  std::memcpy(&cb->params[3], &adv, sizeof(adv));

  for (int j = 0; j < segCount; ++j) {
    const MotionBlur::Vertex& va = path.vertices[static_cast<size_t>(j)];
    const MotionBlur::Vertex& vb = path.vertices[static_cast<size_t>(j + 1)];
    cb->segments[j][0] = va.x;
    cb->segments[j][1] = va.y;
    cb->segments[j][2] = vb.x;
    cb->segments[j][3] = vb.y;
    cb->segWeights[j][0] = va.segWeight;
    cb->segWeights[j][1] = va.segLenPx;
    cb->segWeights[j][2] = 0.0f;
    cb->segWeights[j][3] = 0.0f;
  }
  d3dCtx_->Unmap(cb_.Get(), 0);

  // 直接渲染至 DComp 表面子矩形（Blend=OFF，免额外 Clear 和 GPU 拷贝）。
  const RECT updateRect{0, 0, w, h};
  POINT offset{0, 0};
  Microsoft::WRL::ComPtr<IDXGISurface> dxgiSurf;
  hr = surface_->BeginDraw(&updateRect, IID_PPV_ARGS(&dxgiSurf), &offset);
  if (FAILED(hr)) {
    LogHr(L"surface BeginDraw", hr);
    return IsDeviceLost(hr) ? FrameResult::RecreateDevice : FrameResult::Failed;
  }

  Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
  hr = dxgiSurf.As(&tex);
  if (SUCCEEDED(hr)) hr = d3dDevice_->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
  if (SUCCEEDED(hr)) {
    ID3D11RenderTargetView* rtvPtr = rtv.Get();
    d3dCtx_->OMSetRenderTargets(1, &rtvPtr, nullptr);
    d3dCtx_->OMSetBlendState(blendOff_.Get(), nullptr, 0xFFFFFFFF);
    d3dCtx_->RSSetState(rasterState_.Get());

    const D3D11_VIEWPORT vp{static_cast<float>(offset.x), static_cast<float>(offset.y),
                            static_cast<float>(w),        static_cast<float>(h),
                            0.0f,                         1.0f};
    const D3D11_RECT sc{offset.x, offset.y, offset.x + w, offset.y + h};
    d3dCtx_->RSSetViewports(1, &vp);
    d3dCtx_->RSSetScissorRects(1, &sc);
    d3dCtx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx_->IASetInputLayout(nullptr);
    d3dCtx_->VSSetShader(vs_.Get(), nullptr, 0);
    d3dCtx_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    d3dCtx_->PSSetShader(ps_.Get(), nullptr, 0);
    d3dCtx_->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    ID3D11ShaderResourceView* srvPtr = activeFrame.srv.Get();
    d3dCtx_->PSSetShaderResources(0, 1, &srvPtr);
    ID3D11SamplerState* sampPtr = sampler_.Get();
    d3dCtx_->PSSetSamplers(0, 1, &sampPtr);
    d3dCtx_->Draw(3, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx_->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    d3dCtx_->OMSetRenderTargets(1, &nullRtv, nullptr);
  }
  rtv.Reset();
  tex.Reset();
  dxgiSurf.Reset();

  const HRESULT endHr = surface_->EndDraw();
  stats_.lastRasterTicks = QpcNow() - rasterStart;
  stats_.lastBboxPixels = static_cast<uint32_t>(w) * static_cast<uint32_t>(h);
  stats_.lastSegments = static_cast<uint32_t>(segCount);

  if (FAILED(hr) || FAILED(endHr)) {
    const HRESULT err = FAILED(hr) ? hr : endHr;
    LogFailureOnce(L"Render BeginDraw/EndDraw", err);
    return IsDeviceLost(err) ? FrameResult::RecreateDevice : FrameResult::Failed;
  }

  // 在同一次 Commit() 中原子更新偏移、裁剪矩形与可见性。
  blurVisual_->SetOffsetX(static_cast<float>(b.left));
  blurVisual_->SetOffsetY(static_cast<float>(b.top));
  const D2D_RECT_F clip{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
  blurVisual_->SetClip(clip);
  if (!visible_) {
    blurVisual_->SetVisible(TRUE);
    visible_ = true;
  }
  if (!autoCommit) {
    if (committed) *committed = true;
    return FrameResult::Ok;
  }
  return CommitNow(committed);
}

BlurRenderer::FrameResult BlurRenderer::CommitNow(bool* committed) {
  if (committed) *committed = false;
  if (!initialized_ || !dcompDevice_) return FrameResult::RecreateDevice;

  const uint64_t commitStart = QpcNow();
  const HRESULT hr = dcompDevice_->Commit();
  stats_.lastCommitTicks = QpcNow() - commitStart;

  if (IsDeviceLost(hr)) {
    LogHr(L"Commit (device lost)", hr);
    return FrameResult::RecreateDevice;
  }
  if (FAILED(hr)) {
    LogFailureOnce(L"Commit", hr);
    return FrameResult::Failed;
  }
  loggedFailure_ = false;
  if (committed) *committed = true;
  return FrameResult::Ok;
}

void BlurRenderer::LogFailureOnce(const wchar_t* step, HRESULT hr) {
  if (loggedFailure_) return;
  loggedFailure_ = true;
  DiagLog(L"[BlurGather] %ls failed: 0x%08X (further suppressed)", step,
          static_cast<unsigned>(hr));
}

void BlurRenderer::Hide(bool autoCommit) {
  if (!initialized_ || !dcompDevice_ || !visible_) return;
  blurVisual_->SetVisible(FALSE);
  visible_ = false;
  if (autoCommit) CommitNow(nullptr);
}
