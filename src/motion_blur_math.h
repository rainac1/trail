#pragma once
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <vector>

// 运动模糊纯数学模块（无 D3D/DComp 依赖）：
//   - 定长采样历史环形缓冲（按单调 QPC 维护最近滑动窗口）。
//   - 非 vsync 同步下的物理快门窗 [now - windowTicks, now]：
//       * 左边界线性插值截断，避免整段弹出闪烁；
//       * 启动时不给旧静止点分配驻留权重（消除起步残影）；
//       * 停止过程中自动计算头部驻留权重 dwellWeight，实现“拖影 -> 清晰静止光标”的
//         能量守恒平滑收敛；
//       * 超过 maxPoints (64) 的折线用 RDP 简化并保留精确端点与时间戳；
//       * 输出紧包围盒及每段扫掠凸六边形（Minkowski 和）供 Instanced Scatter 使用。
namespace MotionBlur {

constexpr size_t kMaxVertices = 64;
constexpr size_t kMaxSegments = kMaxVertices - 1;
constexpr float kMinTrailDistancePx = 0.5f;

struct RawSample {
  float x = 0.0f;
  float y = 0.0f;
  uint64_t qpc = 0;
  bool warp = false;
};

struct CursorMetrics {
  float width = 0.0f;
  float height = 0.0f;
  float hotX = 0.0f;
  float hotY = 0.0f;

  bool isValid() const { return width > 0.0f && height > 0.0f; }
};

struct Vertex {
  float x = 0.0f;
  float y = 0.0f;
  float segWeight = 0.0f;  // 从本顶点到下一顶点的时间权重（末顶点为 0）
  float segLenPx = 0.0f;   // 对应段长度（物理像素）
};

struct Path {
  std::vector<Vertex> vertices;  // size >= 2 表示有移动段；size == 0 表示纯静止或无光标
  float headX = 0.0f;
  float headY = 0.0f;
  float dwellWeight = 0.0f;      // 头部光标的驻留时间权重 [0, 1]
  RECT bounds{};                 // 紧包围盒（显示器本地物理像素坐标，右/下开区间）
  bool valid = false;
  bool stationary = false;       // true 表示仅需绘制清晰静止光标（无拖影，无需过期定时器）

  bool hasMotion() const { return valid && !stationary && vertices.size() >= 2; }
};

// 定长环形采样历史（容量固定 512，足以在 1000 Hz 下覆盖 >500ms）。
class SampleHistory {
 public:
  static constexpr size_t kCapacity = 512;

  void Clear();
  void Push(float x, float y, uint64_t qpc, bool warp);

  // 返回最近一个采样点的 QPC 时间戳（无样本时返回 0）。
  uint64_t LatestQpc() const;
  // 返回最早可能仍影响快门窗的过期截止时刻（若仍有移动拖影）；完全静止返回 0。
  // 对低回报率设备（如 125Hz 触控板）自动附带轻微平滑宽限，避免两帧间隔抖动期间闪回静止点。
  uint64_t NextExpiryQpc(uint64_t now, uint64_t windowTicks) const;

  // 低回报率自适应连续期长度（高回报率鼠标下严格等于 windowTicks）。
  uint64_t EffectiveWindowTicks(uint64_t windowTicks) const;

  size_t size() const { return count_; }
  uint64_t smoothedIntervalTicks() const { return smoothedIntervalTicks_; }
  const RawSample& at(size_t logicalIdx) const {
    return buf_[(head_ + logicalIdx) % kCapacity];
  }

 private:
  RawSample buf_[kCapacity]{};
  size_t head_ = 0;
  size_t count_ = 0;
  uint64_t smoothedIntervalTicks_ = 0;
};

// 构建基于物理快门窗 [now - windowTicks, now] 的 1 帧运动模糊路径。
// 所有坐标均为显示器本地物理像素坐标（已减去 monitorRect.left/top）。
Path BuildPath(const SampleHistory& history, uint64_t now, uint64_t windowTicks,
               bool hasHead, float headX, float headY, const CursorMetrics& cursor);

// 计算单段直线运动扫掠出的精确凸六边形（Minkowski 和），输出 6 个逆时针/顺时针顶点
//（三角形扇：(v[0],v[1],v[2]), (v[0],v[2],v[3]), (v[0],v[3],v[4]), (v[0],v[4],v[5])）。
void BuildSegmentHexagon(float ax, float ay, float bx, float by, const CursorMetrics& cursor,
                         float outXY[12]);

}  // namespace MotionBlur
