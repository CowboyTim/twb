#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 fromCenter;
layout(location = 2) flat in vec2 halfSize;
layout(location = 3) flat in vec4 color;
layout(location = 4) flat in float radius;
layout(location = 5) flat in uint kind;

layout(location = 0) out vec4 outColor;  // premultiplied

void main() {
  vec4 straight = vec4(color.rgb * color.a, color.a);
  if (kind == 1u) {
    outColor = texture(tex, uv);
  } else if (kind == 2u) {
    outColor = straight * texture(tex, uv).r;
  } else {
    // Signed distance to the rounded rectangle's edge, negative inside.
    vec2 q = abs(fromCenter) - halfSize + radius;
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
    outColor = straight * clamp(0.5 - d, 0.0, 1.0);
  }
}
