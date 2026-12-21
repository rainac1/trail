struct VSOut {
  float4 pos : SV_POSITION;
  float2 localPos : TEXCOORD0;
};

cbuffer GatherCB : register(b0) {
  float4 g_bounds;          // (left, top, right, bottom) in monitor-local physical pixels
  float4 g_cursorSizeInv;   // (w, h, 1/w, 1/h)
  float4 g_hotspotHead;     // (hotX, hotY, headX, headY)
  float4 g_params;          // (opacity, dwellWeight, asfloat(segCount), asfloat(advancedColor))
  float4 g_segments[64];    // (ax, ay, bx, by) for each segment
  float4 g_segWeights[64];  // (segWeight, segLenPx, 0, 0)
};

VSOut main(uint vid : SV_VertexID) {
  // Full-rect triangle covering [0, 1]^2 (no vertex buffer needed).
  float2 uv = float2((vid == 2) ? 2.0 : 0.0, (vid == 1) ? 2.0 : 0.0);
  VSOut o;
  o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
  o.localPos = lerp(g_bounds.xy, g_bounds.zw, uv);
  return o;
}
