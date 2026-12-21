#include "motion_blur_math.h"

#include <algorithm>
#include <cmath>

namespace MotionBlur {

namespace {

struct TimeVert {
  float x = 0.0f;
  float y = 0.0f;
  uint64_t qpc = 0;
};

constexpr float kDuplicateEpsilon = 1e-3f;
constexpr float kHeadAppendEpsilon = 0.01f;
constexpr float kInitialRdpTolerancePx = 0.25f;

float Dist(float ax, float ay, float bx, float by) {
  return std::hypot(bx - ax, by - ay);
}

float PointToSegDist(const TimeVert& p, const TimeVert& a, const TimeVert& b) {
  const float dx = b.x - a.x;
  const float dy = b.y - a.y;
  const float lenSq = dx * dx + dy * dy;
  if (lenSq <= 1e-8f) return Dist(p.x, p.y, a.x, a.y);
  const float t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / lenSq, 0.0f, 1.0f);
  return Dist(p.x, p.y, a.x + t * dx, a.y + t * dy);
}

void RdpMark(const std::vector<TimeVert>& verts, size_t first, size_t last, float tol,
             std::vector<uint8_t>& keep) {
  if (last <= first + 1) return;
  float maxDist = -1.0f;
  size_t split = first;
  for (size_t i = first + 1; i < last; ++i) {
    const float d = PointToSegDist(verts[i], verts[first], verts[last]);
    if (d > maxDist) {
      maxDist = d;
      split = i;
    }
  }
  if (maxDist > tol && split > first && split < last) {
    keep[split] = 1;
    RdpMark(verts, first, split, tol, keep);
    RdpMark(verts, split, last, tol, keep);
  }
}

std::vector<TimeVert> SimplifyPolyline(const std::vector<TimeVert>& verts, size_t maxPoints) {
  if (verts.size() <= maxPoints) return verts;

  std::vector<uint8_t> keep(verts.size(), 0);
  float tol = kInitialRdpTolerancePx;
  std::vector<TimeVert> reduced;
  reduced.reserve(maxPoints);

  for (int iter = 0; iter < 16; ++iter) {
    std::fill(keep.begin(), keep.end(), uint8_t{0});
    keep.front() = 1;
    keep.back() = 1;
    RdpMark(verts, 0, verts.size() - 1, tol, keep);

    reduced.clear();
    for (size_t i = 0; i < verts.size(); ++i) {
      if (keep[i]) reduced.push_back(verts[i]);
    }
    if (reduced.size() <= maxPoints) return reduced;
    tol *= 2.0f;
  }

  std::vector<TimeVert> capped;
  capped.reserve(maxPoints);
  capped.push_back(verts.front());
  const size_t interior = maxPoints - 2;
  for (size_t i = 1; i <= interior; ++i) {
    const size_t idx = (i * (verts.size() - 1)) / (maxPoints - 1);
    capped.push_back(verts[idx]);
  }
  capped.push_back(verts.back());
  return capped;
}

RECT CursorBox(float x, float y, const CursorMetrics& c) {
  const int l = static_cast<int>(std::floor(x - c.hotX));
  const int t = static_cast<int>(std::floor(y - c.hotY));
  const int r = static_cast<int>(std::ceil(x - c.hotX + c.width));
  const int b = static_cast<int>(std::ceil(y - c.hotY + c.height));
  return RECT{l, t, r, b};
}

void UnionRectInPlace(RECT& dst, const RECT& src) {
  dst.left = std::min(dst.left, src.left);
  dst.top = std::min(dst.top, src.top);
  dst.right = std::max(dst.right, src.right);
  dst.bottom = std::max(dst.bottom, src.bottom);
}

Path MakeStationary(float headX, float headY, const CursorMetrics& cursor) {
  Path p;
  p.valid = true;
  p.stationary = true;
  p.headX = headX;
  p.headY = headY;
  p.dwellWeight = 1.0f;
  p.bounds = CursorBox(headX, headY, cursor);
  return p;
}

}  // namespace

void SampleHistory::Clear() {
  head_ = 0;
  count_ = 0;
}

void SampleHistory::Push(float x, float y, uint64_t qpc, bool warp) {
  if (warp) {
    Clear();
  }
  if (count_ > 0) {
    RawSample& last = buf_[(head_ + count_ - 1) % kCapacity];
    if (qpc < last.qpc) qpc = last.qpc;
    // 同一像素连续重复事件仅推进时间戳，避免浪费环形槽位。
    if (!warp && Dist(last.x, last.y, x, y) < kDuplicateEpsilon) {
      last.qpc = qpc;
      return;
    }
  }
  if (count_ < kCapacity) {
    buf_[(head_ + count_) % kCapacity] = RawSample{x, y, qpc, warp};
    ++count_;
  } else {
    buf_[head_] = RawSample{x, y, qpc, warp};
    head_ = (head_ + 1) % kCapacity;
  }
}

uint64_t SampleHistory::LatestQpc() const {
  if (count_ == 0) return 0;
  return buf_[(head_ + count_ - 1) % kCapacity].qpc;
}

uint64_t SampleHistory::NextExpiryQpc(uint64_t now, uint64_t windowTicks) const {
  if (count_ < 2 || windowTicks == 0) return 0;
  const RawSample& newest = buf_[(head_ + count_ - 1) % kCapacity];
  // 一旦最后一次移动发生时间超过 windowTicks，整条拖影已经彻底收敛为静止光标。
  if (now >= newest.qpc + windowTicks) return 0;
  return newest.qpc + windowTicks;
}

Path BuildPath(const SampleHistory& history, uint64_t now, uint64_t windowTicks,
               bool hasHead, float headX, float headY, const CursorMetrics& cursor) {
  if (!hasHead || !cursor.isValid()) {
    return Path{};
  }
  if (windowTicks == 0 || history.size() < 2) {
    return MakeStationary(headX, headY, cursor);
  }

  const uint64_t newestQpc = history.LatestQpc();
  if (now >= newestQpc + windowTicks) {
    return MakeStationary(headX, headY, cursor);
  }

  const uint64_t cutoff = (now > windowTicks) ? (now - windowTicks) : 0;

  // 找到第一个 qpc >= cutoff 的样本下标；并留意它之前最近的一个样本（用于左边界插值）。
  const size_t n = history.size();
  size_t firstIn = n;
  for (size_t i = 0; i < n; ++i) {
    if (history.at(i).qpc >= cutoff) {
      firstIn = i;
      break;
    }
  }

  if (firstIn == n) {
    return MakeStationary(headX, headY, cursor);
  }

  std::vector<TimeVert> raw;
  raw.reserve((n - firstIn) + 2);

  // 左边界插值：若窗口前一个样本存在且紧邻连续，精确截断到 t = cutoff，
  // 这样拖影尾部在移动/停下时都是逐像素丝滑缩短，不会整段突变消失。
  if (firstIn > 0) {
    const RawSample& prev = history.at(firstIn - 1);
    const RawSample& curr = history.at(firstIn);
    if (!curr.warp && curr.qpc > prev.qpc && cutoff > prev.qpc && cutoff < curr.qpc) {
      // 若 prev 到 curr 停顿超过 2 * windowTicks，说明刚从静止起步，不要把旧静止点拉进拖影。
      if (curr.qpc - prev.qpc <= windowTicks * 2ULL) {
        const double u = static_cast<double>(cutoff - prev.qpc) /
                         static_cast<double>(curr.qpc - prev.qpc);
        raw.push_back(TimeVert{
            static_cast<float>(prev.x + (curr.x - prev.x) * u),
            static_cast<float>(prev.y + (curr.y - prev.y) * u),
            cutoff,
        });
      }
    }
  }

  for (size_t i = firstIn; i < n; ++i) {
    const RawSample& s = history.at(i);
    if (s.warp) raw.clear();
    if (!raw.empty() && Dist(raw.back().x, raw.back().y, s.x, s.y) < kDuplicateEpsilon) {
      raw.back().qpc = std::max(raw.back().qpc, s.qpc);
      continue;
    }
    raw.push_back(TimeVert{s.x, s.y, s.qpc});
  }

  if (raw.empty()) {
    return MakeStationary(headX, headY, cursor);
  }

  // 若 headPos 与最后一个样本存在细微偏差，补齐到最新时刻。
  if (Dist(raw.back().x, raw.back().y, headX, headY) > kHeadAppendEpsilon) {
    raw.push_back(TimeVert{headX, headY, std::max(raw.back().qpc, now)});
  }

  double totalLen = 0.0;
  for (size_t i = 0; i + 1 < raw.size(); ++i) {
    totalLen += static_cast<double>(Dist(raw[i].x, raw[i].y, raw[i + 1].x, raw[i + 1].y));
  }
  if (raw.size() < 2 || totalLen < static_cast<double>(kMinTrailDistancePx)) {
    return MakeStationary(headX, headY, cursor);
  }

  // 简化至 <= kMaxVertices 个顶点（保留精确首尾点与时间戳）。
  std::vector<TimeVert> verts = SimplifyPolyline(raw, kMaxVertices);
  if (verts.size() < 2) {
    return MakeStationary(headX, headY, cursor);
  }
  for (size_t i = 1; i < verts.size(); ++i) {
    if (verts[i].qpc < verts[i - 1].qpc) verts[i].qpc = verts[i - 1].qpc;
  }

  const size_t segCount = verts.size() - 1;
  std::vector<double> segDt(segCount, 0.0);
  double motionDtSum = 0.0;
  size_t posDtCount = 0;
  for (size_t j = 0; j < segCount; ++j) {
    const double dt = static_cast<double>(verts[j + 1].qpc - verts[j].qpc);
    segDt[j] = dt;
    if (dt > 0.0) {
      motionDtSum += dt;
      ++posDtCount;
    }
  }

  // 物理能量守恒权重分配：
  //   - 运动持续时间 motionDtSum + 停后头部驻留 dwellDt。
  //   - 若刚从静止起步（total < windowTicks），按 total 归一化以保证亮度饱满且无起步残影；
  //   - 稳态持续运动时 motionDtSum == windowTicks, dwellDt == 0；
  //   - 停止过程中 dwellDt 从 0 -> windowTicks，拖影权重平滑衰减、清晰头部平滑增强至 1.0。
  const uint64_t lastVertQpc = verts.back().qpc;
  const double dwellDt =
      (now > lastVertQpc) ? static_cast<double>(std::min(now - lastVertQpc, windowTicks)) : 0.0;

  if (motionDtSum > 0.0) {
    const double fallbackDt = 0.5 * (motionDtSum / static_cast<double>(posDtCount));
    double normMotion = 0.0;
    for (size_t j = 0; j < segCount; ++j) {
      if (segDt[j] <= 0.0) segDt[j] = fallbackDt;
      normMotion += segDt[j];
    }
    const double denom = std::max(normMotion + dwellDt, static_cast<double>(1.0));
    Path path;
    path.valid = true;
    path.stationary = false;
    path.headX = headX;
    path.headY = headY;
    path.dwellWeight = static_cast<float>(std::clamp(dwellDt / denom, 0.0, 1.0));
    path.vertices.reserve(verts.size());

    RECT bounds = CursorBox(verts[0].x, verts[0].y, cursor);
    for (size_t i = 0; i < verts.size(); ++i) {
      const float w = (i < segCount) ? static_cast<float>(segDt[i] / denom) : 0.0f;
      const float len = (i < segCount)
                            ? Dist(verts[i].x, verts[i].y, verts[i + 1].x, verts[i + 1].y)
                            : 0.0f;
      path.vertices.push_back(Vertex{verts[i].x, verts[i].y, w, len});
      UnionRectInPlace(bounds, CursorBox(verts[i].x, verts[i].y, cursor));
    }
    path.bounds = bounds;
    return path;
  }

  // 所有顶点时间戳相同（退化情形）：按弧长分配权重。
  double keptLen = 0.0;
  std::vector<double> lens(segCount, 0.0);
  for (size_t j = 0; j < segCount; ++j) {
    lens[j] = static_cast<double>(Dist(verts[j].x, verts[j].y, verts[j + 1].x, verts[j + 1].y));
    keptLen += lens[j];
  }
  const double denom = std::max(1.0, static_cast<double>(windowTicks));
  const float dwellW = static_cast<float>(std::clamp(dwellDt / denom, 0.0, 1.0));
  const float motionShare = 1.0f - dwellW;

  Path path;
  path.valid = true;
  path.stationary = false;
  path.headX = headX;
  path.headY = headY;
  path.dwellWeight = dwellW;
  path.vertices.reserve(verts.size());

  RECT bounds = CursorBox(verts[0].x, verts[0].y, cursor);
  for (size_t i = 0; i < verts.size(); ++i) {
    float w = 0.0f;
    float len = 0.0f;
    if (i < segCount) {
      len = static_cast<float>(lens[i]);
      w = (keptLen > 0.0) ? (motionShare * static_cast<float>(lens[i] / keptLen))
                          : (motionShare / static_cast<float>(segCount));
    }
    path.vertices.push_back(Vertex{verts[i].x, verts[i].y, w, len});
    UnionRectInPlace(bounds, CursorBox(verts[i].x, verts[i].y, cursor));
  }
  path.bounds = bounds;
  return path;
}

void BuildSegmentHexagon(float ax, float ay, float bx, float by, const CursorMetrics& cursor,
                         float outXY[12]) {
  const float l = -cursor.hotX;
  const float t = -cursor.hotY;
  const float r = cursor.width - cursor.hotX;
  const float b = cursor.height - cursor.hotY;

  const float dx = bx - ax;
  const float dy = by - ay;

  // 四角相对坐标：c0=(l,t), c1=(r,t), c2=(r,b), c3=(l,b)
  // Minkowski 和：按位移象限直接取出 6 个外轮廓顶点（无三角函数）。
  const float c0x = l, c0y = t;
  const float c1x = r, c1y = t;
  const float c2x = r, c2y = b;
  const float c3x = l, c3y = b;

  auto put = [&](int idx, float px, float py) {
    outXY[idx * 2 + 0] = px;
    outXY[idx * 2 + 1] = py;
  };

  if (dx >= 0.0f && dy >= 0.0f) {
    put(0, ax + c0x, ay + c0y);
    put(1, ax + c1x, ay + c1y);
    put(2, bx + c1x, by + c1y);
    put(3, bx + c2x, by + c2y);
    put(4, bx + c3x, by + c3y);
    put(5, ax + c3x, ay + c3y);
  } else if (dx >= 0.0f && dy < 0.0f) {
    put(0, ax + c3x, ay + c3y);
    put(1, ax + c0x, ay + c0y);
    put(2, bx + c0x, by + c0y);
    put(3, bx + c1x, by + c1y);
    put(4, bx + c2x, by + c2y);
    put(5, ax + c2x, ay + c2y);
  } else if (dx < 0.0f && dy >= 0.0f) {
    put(0, ax + c1x, ay + c1y);
    put(1, ax + c2x, ay + c2y);
    put(2, bx + c2x, by + c2y);
    put(3, bx + c3x, by + c3y);
    put(4, bx + c0x, by + c0y);
    put(5, ax + c0x, ay + c0y);
  } else {
    put(0, ax + c2x, ay + c2y);
    put(1, ax + c3x, ay + c3y);
    put(2, bx + c3x, by + c3y);
    put(3, bx + c0x, by + c0y);
    put(4, bx + c1x, by + c1y);
    put(5, ax + c1x, ay + c1y);
  }
}

}  // namespace MotionBlur
