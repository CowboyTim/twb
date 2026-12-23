#version 450
// One instance per Quad; see textures.h.

layout(location = 0) in vec4 rect;
layout(location = 1) in vec4 uv;
layout(location = 2) in vec4 clip;
layout(location = 3) in vec4 color;
layout(location = 4) in float radius;
layout(location = 5) in uint kind;
layout(location = 6) in float thickness;

layout(push_constant) uniform Push { vec2 viewport; };

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec2 outFromCenter;
layout(location = 2) flat out vec2 outHalfSize;
layout(location = 3) flat out vec4 outColor;
layout(location = 4) flat out float outRadius;
layout(location = 5) flat out uint outKind;
layout(location = 6) flat out float outThickness;

void main() {
  vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
  // Clip here rather than per pixel. Edges of solid shapes get a pixel more, to
  // fade out across fractional positions.
  float grow = kind == 0u ? 1.0 : 0.0;
  vec2 lo = max(rect.xy - grow, clip.xy);
  vec2 hi = min(rect.xy + rect.zw + grow, clip.xy + clip.zw);
  vec2 p = mix(lo, max(lo, hi), corner);

  outUv = uv.xy + uv.zw * (p - rect.xy) / rect.zw;
  outHalfSize = rect.zw * 0.5;
  outFromCenter = p - rect.xy - outHalfSize;
  outColor = color;
  outRadius = min(radius, min(outHalfSize.x, outHalfSize.y));
  outKind = kind;
  outThickness = thickness;
  gl_Position = vec4(p / viewport * 2.0 - 1.0, 0.0, 1.0);
}
