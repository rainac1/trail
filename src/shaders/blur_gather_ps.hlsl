Texture2D<float4> g_cursorTex : register(t0);
SamplerState g_cursorSampler : register(s0);

cbuffer GatherCB : register(b0) {
  float4 g_bounds;          // (left, top, right, bottom)
  float4 g_cursorSizeInv;   // (w, h, 1/w, 1/h)
  float4 g_hotspotHead;     // (hotX, hotY, headX, headY)
  float4 g_params;          // (opacity, dwellWeight, asfloat(segCount), asfloat(advancedColor))
  float4 g_segments[64];    // (ax, ay, bx, by)
  float4 g_segWeights[64];  // (segWeight, segLenPx, 0, 0)
};

float3 LinearToSrgb3(float3 l) {
  l = saturate(l);
  float3 lo = l * 12.92;
  float3 hi = 1.055 * pow(max(l, 0.0), 1.0 / 2.4) - 0.055;
  return (l <= 0.0031308) ? lo : hi;
}

float4 EncodeOutput(float4 accum, float opacity, int advancedColor) {
  if (accum.a <= 0.0001 || opacity <= 0.0) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  float a = saturate(accum.a * opacity);
  if (a <= 0.001) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  float3 fLin = saturate(accum.rgb / max(accum.a, 1e-6));

  if (advancedColor != 0) {
    // HDR / Windows 11 ACM: DWM decodes sRGB premultiplied surface into linear scRGB.
    float3 srgb = LinearToSrgb3(fLin);
    return float4(min(srgb * a, a), a);
  }

  // SDR: two-endpoint inverse-gamma compensation matching OverlayRenderer::BakeLevelPixels.
  float3 c0 = LinearToSrgb3(a * fLin);
  float3 c1 = LinearToSrgb3(a * fLin + (1.0 - a));
  float trans = dot(c1 - c0, float3(0.2126, 0.7152, 0.0722));
  float aEff = clamp(max(1.0 - trans, max(c0.r, max(c0.g, c0.b))), 0.0, 1.0);
  if (aEff <= 0.001) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  return float4(min(c0, aEff), aEff);
}

struct PSIn {
  float4 pos : SV_POSITION;
  float2 localPos : TEXCOORD0;
};

float4 main(PSIn input) : SV_TARGET {
  float opacity = g_params.x;
  float dwellWeight = g_params.y;
  int segCount = asint(g_params.z);
  int advancedColor = asint(g_params.w);

  // Clear-only mode (segCount < 0) used once to initialize a newly created bucketed surface.
  if (segCount < 0 || opacity <= 0.0) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }

  float2 p = input.localPos;
  float2 cursorSize = g_cursorSizeInv.xy;
  float2 cursorInv = g_cursorSizeInv.zw;
  float2 hotspot = g_hotspotHead.xy;
  float2 headPos = g_hotspotHead.zw;

  float2 boxMin = p + hotspot - cursorSize;
  float2 boxMax = p + hotspot;

  float4 accum = float4(0.0, 0.0, 0.0, 0.0);

  // KWin-faithful Slab-Clipped Local Multi-Tap Gather across all active segments.
  for (int j = 0; j < 63; ++j) {
    if (j >= segCount) break;

    float4 seg = g_segments[j];
    float2 A = seg.xy;
    float2 B = seg.zw;
    float2 D = B - A;

    float uMin = 0.0;
    float uMax = 1.0;

    if (abs(D.x) > 1e-4) {
      float invDx = 1.0 / D.x;
      float t0 = (boxMin.x - A.x) * invDx;
      float t1 = (boxMax.x - A.x) * invDx;
      uMin = max(uMin, min(t0, t1));
      uMax = min(uMax, max(t0, t1));
    } else if (A.x < boxMin.x || A.x > boxMax.x) {
      continue;
    }

    if (abs(D.y) > 1e-4) {
      float invDy = 1.0 / D.y;
      float t0 = (boxMin.y - A.y) * invDy;
      float t1 = (boxMax.y - A.y) * invDy;
      uMin = max(uMin, min(t0, t1));
      uMax = min(uMax, max(t0, t1));
    } else if (A.y < boxMin.y || A.y > boxMax.y) {
      continue;
    }

    if (uMax <= uMin) continue;

    float segWeight = g_segWeights[j].x;
    if (segWeight <= 0.0) continue;

    float overlapDu = uMax - uMin;
    float overlapPx = overlapDu * g_segWeights[j].y;
    int taps = clamp(int(ceil(overlapPx)), 1, 128);
    float invTaps = 1.0 / float(taps);
    float tapWeight = segWeight * overlapDu * invTaps;
    float duStep = overlapDu * invTaps;

    for (int t = 0; t < 128; ++t) {
      if (t >= taps) break;
      float u = uMin + (float(t) + 0.5) * duStep;
      float2 pos = A + u * D;
      float2 uv = (p - (pos - hotspot)) * cursorInv;
      if (uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0) {
        accum += g_cursorTex.SampleLevel(g_cursorSampler, uv, 0) * tapWeight;
      }
    }
  }

  // Head dwell contribution (seamless convergence from motion blur to crisp stationary cursor).
  if (dwellWeight > 0.0) {
    float2 headUv = (p - (headPos - hotspot)) * cursorInv;
    if (headUv.x >= 0.0 && headUv.x <= 1.0 && headUv.y >= 0.0 && headUv.y <= 1.0) {
      accum += g_cursorTex.SampleLevel(g_cursorSampler, headUv, 0) * dwellWeight;
    }
  }

  return EncodeOutput(accum, opacity, advancedColor);
}
