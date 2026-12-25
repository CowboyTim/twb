#version 450
// One instance per Quad; see textures.h.

layout(location = 0) in vec4 rect;
layout(location = 1) in vec4 uv;
layout(location = 2) in vec4 clip;
layout(location = 3) in vec4 color;
layout(location = 4) in uint kind;
layout(location = 5) in uint transform;
layout(location = 6) in uint shape;
layout(location = 7) in uint paint;
layout(location = 8) in uint clips;

layout(push_constant) uniform Push { vec2 origin; vec2 viewport; };
layout(std430, set = 2, binding = 0) readonly buffer Data { vec4 data[]; };

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec2 outAt;
layout(location = 2) flat out vec4 outRect;
layout(location = 3) flat out vec4 outColor;
layout(location = 4) flat out vec4 outClip;
layout(location = 5) flat out uvec4 outMore;
layout(location = 6) flat out uint outClips;

const uint kSolid = 0u, kCoverage = 2u, kLinear = 5u, kConic = 7u;

void main() {
  vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
  vec2 p;
  if (transform == 0u) {
    // Clip here rather than per pixel. Edges of solid shapes get a pixel more, to
    // fade out across fractional positions.
    float grow = kind == kSolid || (kind >= kLinear && kind <= kConic) ? 1.0 : 0.0;
    vec2 lo = max(rect.xy - grow, clip.xy);
    vec2 hi = min(rect.xy + rect.zw + grow, clip.xy + clip.zw);
    p = mix(lo, max(lo, hi), corner);
    gl_Position = vec4((p - origin) / viewport * 2.0 - 1.0, 0.0, 1.0);
  } else {
    // Next to a glyph in the atlas are others. It has its own room to fade out.
    float grow = kind == kCoverage ? 0.0 : data[transform + 3u].x;
    p = mix(rect.xy - grow, rect.xy + rect.zw + grow, corner);
    vec3 at = vec3(p, 1.0);
    vec3 d = vec3(dot(data[transform].xyz, at), dot(data[transform + 1u].xyz, at), dot(data[transform + 2u].xyz, at));
    gl_Position = vec4((d.xy - origin * d.z) / viewport * 2.0 - d.z, 0.0, d.z);
  }
  outUv = uv.xy + uv.zw * (p - rect.xy) / rect.zw;
  outAt = p;
  outRect = rect;
  outColor = color;
  outClip = clip;
  outMore = uvec4(kind, transform, shape, paint);
  outClips = clips;
}
