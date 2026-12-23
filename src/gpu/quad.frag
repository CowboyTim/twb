#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 fromCenter;
layout(location = 2) flat in vec2 halfSize;
layout(location = 3) flat in vec4 color;
layout(location = 4) flat in float radius;
layout(location = 5) flat in uint kind;
layout(location = 6) flat in float thickness;

layout(location = 0) out vec4 outColor;  // premultiplied

const uint kSolid = 0u, kImage = 1u, kCoverage = 2u, kTiled = 3u;

// Signed distance to the edge of a rounded rectangle, negative inside.
float distanceTo(vec2 halfExtent, float corner) {
  vec2 q = abs(fromCenter) - halfExtent + corner;
  return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - corner;
}

void main() {
  vec4 straight = vec4(color.rgb * color.a, color.a);
  float coverage = 1.0;
  if (kind == kSolid || radius > 0.0) {
    coverage = clamp(0.5 - distanceTo(halfSize, radius), 0.0, 1.0);
  }
  if (kind == kImage) {
    outColor = texture(tex, uv) * color.a * coverage;
  } else if (kind == kTiled) {
    // The gradients must not see the jump between tiles.
    outColor = textureGrad(tex, fract(uv), dFdx(uv), dFdy(uv)) * color.a * coverage;
  } else if (kind == kCoverage) {
    outColor = straight * texture(tex, uv).r;
  } else {
    if (thickness > 0.0) {
      vec2 inner = halfSize - thickness;
      if (min(inner.x, inner.y) > 0.0) {
        coverage -= clamp(0.5 - distanceTo(inner, max(radius - thickness, 0.0)), 0.0, 1.0);
      }
    }
    outColor = straight * max(coverage, 0.0);
  }
}
