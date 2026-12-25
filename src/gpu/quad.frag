#version 450
// Colours are premultiplied, except where it says otherwise.

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 1, binding = 0) uniform sampler2D backdrop;
layout(std430, set = 2, binding = 0) readonly buffer Data { vec4 data[]; };
layout(push_constant) uniform Push { vec2 origin; vec2 viewport; };

layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 at;
layout(location = 2) flat in vec4 rect;
layout(location = 3) flat in vec4 color;
layout(location = 4) flat in vec4 clip;
layout(location = 5) flat in uvec4 more;
layout(location = 6) flat in uint clips;

layout(location = 0) out vec4 outColor;

const uint kSolid = 0u, kImage = 1u, kCoverage = 2u, kTiled = 3u, kSharp = 4u, kLinear = 5u, kRadial = 6u,
           kConic = 7u, kShadow = 8u, kShadowInside = 9u, kBlur = 10u, kFiltered = 11u, kTint = 12u,
           kBlend = 13u, kLuminance = 14u;

// ---- Shapes ----

// Signed distance to the edge of a rectangle with elliptic corners, negative
// inside. Exact for round ones.
float distanceTo(vec2 p, vec4 r, vec4 rx, vec4 ry) {
  vec2 lo = r.xy, hi = r.xy + r.zw;
  vec2 q = abs(p - (lo + hi) * 0.5) - r.zw * 0.5;
  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
  for (int i = 0; i < 4; ++i) {
    vec2 radii = vec2(rx[i], ry[i]);
    if (radii.x <= 0.0 || radii.y <= 0.0) continue;
    bool isRight = i == 1 || i == 2, isLow = i >= 2;
    vec2 center = vec2(isRight ? hi.x - radii.x : lo.x + radii.x, isLow ? hi.y - radii.y : lo.y + radii.y);
    vec2 out_ = vec2(isRight ? p.x - center.x : center.x - p.x, isLow ? p.y - center.y : center.y - p.y);
    if (out_.x <= 0.0 || out_.y <= 0.0) continue;
    vec2 k = out_ / radii;
    float f = length(k);
    return max(d, f * (f - 1.0) / max(length(k / radii), 1e-9));
  }
  return d;
}

// How much of the pixel is within the edge.
float covered(float d, bool isExact) {
  if (isExact) return clamp(0.5 - d, 0.0, 1.0);
  float perPixel = max(length(vec2(dFdx(d), dFdy(d))), 1e-6);
  return clamp(0.5 - d / perPixel, 0.0, 1.0);
}

float shapeCoverage(bool isExact) {
  uint shape = more.z;
  if (shape == 0u) return covered(distanceTo(at, rect, vec4(0.0), vec4(0.0)), isExact);
  vec4 rx = data[shape], ry = data[shape + 1u], border = data[shape + 2u];
  float coverage = covered(distanceTo(at, rect, rx, ry), isExact);
  if (border == vec4(0.0)) return coverage;
  // Top, right, bottom, left.
  vec4 inner = vec4(rect.xy + border.wx, max(rect.zw - border.wx - border.yz, 0.0));
  if (inner.z > 0.0 && inner.w > 0.0) {
    bvec4 isRound = greaterThan(min(rx, ry), vec4(0.0));
    vec4 innerX = mix(vec4(0.0), max(rx - border.wyyw, 0.0), isRound);
    vec4 innerY = mix(vec4(0.0), max(ry - border.xxzz, 0.0), isRound);
    coverage -= covered(distanceTo(at, inner, innerX, innerY), isExact);
  }
  int sides = int(data[shape + 3u].x);
  if (sides != 15) {
    // Sides meet where they are equally far in, compared to their widths.
    vec4 depth = vec4(at.y - rect.y, rect.x + rect.z - at.x, rect.y + rect.w - at.y, at.x - rect.x);
    depth = mix(vec4(1e9), depth / max(border, 1e-6), greaterThan(border, vec4(0.0)));
    float mine = 1e9, others = 1e9;
    for (int i = 0; i < 4; ++i) {
      if ((sides >> i & 1) == 1) mine = min(mine, depth[i]); else others = min(others, depth[i]);
    }
    float d = mine - others;
    coverage *= mine >= 1e8 ? 0.0 : others >= 1e8 ? 1.0 : clamp(0.5 - d / max(length(vec2(dFdx(d), dFdy(d))), 1e-6), 0.0, 1.0);
  }
  return max(coverage, 0.0);
}

float clipCoverage() {
  float coverage = 1.0;
  vec2 device = gl_FragCoord.xy + origin;
  if (more.y != 0u && (any(lessThan(device, clip.xy)) || any(greaterThanEqual(device, clip.xy + clip.zw)))) return 0.0;
  for (uint c = clips; c != 0u;) {
    vec4 info = data[c + 3u];  // the next one, whether it is inverted, whether it has a matrix
    vec2 p = device;
    bool isExact = info.z == 0.0;
    if (!isExact) {
      vec3 v = vec3(device, 1.0);
      vec3 q = vec3(dot(data[c + 4u].xyz, v), dot(data[c + 5u].xyz, v), dot(data[c + 6u].xyz, v));
      p = q.xy / q.z;
    }
    float inside = covered(distanceTo(p, data[c], data[c + 1u], data[c + 2u]), isExact);
    coverage *= info.y != 0.0 ? 1.0 - inside : inside;
    c = uint(info.x);
  }
  return coverage;
}

// ---- Gradients ----

vec4 gradient(uint kind) {
  // The places; the number of stops, whether it repeats, the size of a tile; its start.
  vec4 g = data[more.w], info = data[more.w + 1u], tile = data[more.w + 2u];
  vec2 p = at;
  if (info.z > 0.0) p = tile.xy + mod(p - tile.xy, info.zw);
  float t;
  if (kind == kLinear) {
    vec2 along = g.zw - g.xy;
    float size = dot(along, along);
    t = size > 0.0 ? dot(p - g.xy, along) / size : 1.0;
  } else if (kind == kRadial) {
    t = length((p - g.xy) / max(g.zw, 1e-6));
  } else {
    vec2 v = p - g.xy;
    t = fract(atan(v.x, -v.y) / 6.283185307 - g.z);
  }
  uint first = more.w + 3u;
  int count = int(info.x);
  float start = data[first + 1u].x, end = data[first + uint(count) * 2u - 1u].x;
  if (info.y != 0.0) {
    if (end - start < 1e-6) return data[first + uint(count) * 2u - 2u];
    t = start + mod(t - start, end - start);
  }
  if (t < start) return data[first];
  vec4 before = data[first];
  float from = start;
  for (int i = 1; i < count; ++i) {
    vec4 next = data[first + uint(i) * 2u];
    float to = data[first + uint(i) * 2u + 1u].x;
    if (t < to) return mix(before, next, (t - from) / (to - from));
    before = next;
    from = to;
  }
  return before;
}

// ---- Shadows ----

vec2 erf(vec2 x) {
  vec2 s = sign(x), a = abs(x);
  x = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
  x *= x;
  return s - s / (x * x);
}

float shadow() {
  vec4 r = data[more.w], rx = data[more.w + 1u], ry = data[more.w + 2u];
  float sigma = data[more.w + 3u].x;
  if (sigma < 0.3) return covered(distanceTo(at, r, rx, ry), more.y == 0u);
  float k = 0.7071067812 / sigma;
  vec2 lo = r.xy, hi = r.xy + r.zw;
  if (rx * ry == vec4(0.0)) {
    vec2 x = erf((at.x - vec2(lo.x, hi.x)) * k), y = erf((at.y - vec2(lo.y, hi.y)) * k);
    return 0.25 * (x.x - x.y) * (y.x - y.y);
  }
  // Exact for each row, and the rows are added up.
  float from = max(at.y - 3.0 * sigma, lo.y), to = min(at.y + 3.0 * sigma, hi.y);
  if (to <= from) return 0.0;
  const int kRows = 14;
  float each = (to - from) / float(kRows), sum = 0.0;
  for (int i = 0; i < kRows; ++i) {
    float y = from + (float(i) + 0.5) * each;
    // How far the corners go in at this height.
    vec4 depth = vec4(lo.y + ry.xy - y, y - hi.y + ry.zw);
    vec4 part = clamp(depth / max(ry, 1e-6), 0.0, 1.0);
    vec4 cut = rx * (1.0 - sqrt(1.0 - part * part));
    vec2 x = erf((at.x - vec2(lo.x + max(cut.x, cut.w), hi.x - max(cut.y, cut.z))) * k);
    float away = (y - at.y) / sigma;
    sum += exp(-0.5 * away * away) * 0.5 * (x.x - x.y);
  }
  return clamp(sum * each * 0.3989422804 / sigma, 0.0, 1.0);
}

// ---- Layers ----

vec4 straight(vec4 c) { return c.a > 0.0 ? vec4(min(c.rgb / c.a, 1.0), c.a) : vec4(0.0); }

vec4 blurred() {
  vec4 step_ = data[more.w], limits = data[more.w + 1u];  // direction and sigma; the part in use
  float sigma = step_.z;
  vec4 sum = texture(tex, clamp(uv, limits.xy, limits.zw));
  float weights = 1.0;
  int reach = int(ceil(sigma * 3.0));
  // Two pixels at a time, by looking between them.
  for (int i = 1; i <= reach; i += 2) {
    float a = exp(-0.5 * float(i * i) / (sigma * sigma)), b = exp(-0.5 * float((i + 1) * (i + 1)) / (sigma * sigma));
    vec2 offset = step_.xy * (float(i) + b / (a + b));
    sum += (a + b) * (texture(tex, clamp(uv + offset, limits.xy, limits.zw)) + texture(tex, clamp(uv - offset, limits.xy, limits.zw)));
    weights += 2.0 * (a + b);
  }
  return sum / weights;
}

vec4 filtered(vec4 c) {
  c = straight(c);
  int count = int(data[more.w].x);
  for (int i = 0; i < count; ++i) {
    uint m = more.w + 1u + uint(i) * 5u;
    c = clamp(vec4(dot(data[m], c), dot(data[m + 1u], c), dot(data[m + 2u], c), dot(data[m + 3u], c)) + data[m + 4u], 0.0, 1.0);
  }
  return vec4(c.rgb * c.a, c.a);
}

float luminance(vec3 c) { return dot(c, vec3(0.3, 0.59, 0.11)); }

vec3 withLuminance(vec3 c, float l) {
  c += l - luminance(c);
  float lo = min(c.r, min(c.g, c.b)), hi = max(c.r, max(c.g, c.b));
  if (lo < 0.0) c = l + (c - l) * l / (l - lo);
  if (hi > 1.0) c = l + (c - l) * (1.0 - l) / (hi - l);
  return c;
}

float saturation(vec3 c) { return max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b)); }

vec3 withSaturation(vec3 c, float s) {
  float lo = min(c.r, min(c.g, c.b)), hi = max(c.r, max(c.g, c.b));
  return hi > lo ? (c - lo) * s / (hi - lo) : vec3(0.0);
}

float hardLight(float b, float s) { return s <= 0.5 ? b * 2.0 * s : b + (2.0 * s - 1.0) - b * (2.0 * s - 1.0); }
float dodge(float b, float s) { return b <= 0.0 ? 0.0 : s >= 1.0 ? 1.0 : min(1.0, b / (1.0 - s)); }
float burn(float b, float s) { return b >= 1.0 ? 1.0 : s <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b) / s); }
float softLight(float b, float s) {
  if (s <= 0.5) return b - (1.0 - 2.0 * s) * b * (1.0 - b);
  float d = b <= 0.25 ? ((16.0 * b - 12.0) * b + 4.0) * b : sqrt(b);
  return b + (2.0 * s - 1.0) * (d - b);
}

// In the order of gfx::BlendMode. Straight colours.
vec3 blend(int mode, vec3 b, vec3 s) {
  switch (mode) {
    case 1: return b * s;
    case 2: return b + s - b * s;
    case 3: return vec3(hardLight(s.r, b.r), hardLight(s.g, b.g), hardLight(s.b, b.b));
    case 4: return min(b, s);
    case 5: return max(b, s);
    case 6: return vec3(dodge(b.r, s.r), dodge(b.g, s.g), dodge(b.b, s.b));
    case 7: return vec3(burn(b.r, s.r), burn(b.g, s.g), burn(b.b, s.b));
    case 8: return vec3(hardLight(b.r, s.r), hardLight(b.g, s.g), hardLight(b.b, s.b));
    case 9: return vec3(softLight(b.r, s.r), softLight(b.g, s.g), softLight(b.b, s.b));
    case 10: return abs(b - s);
    case 11: return b + s - 2.0 * b * s;
    case 12: return withLuminance(withSaturation(s, saturation(b)), luminance(b));
    case 13: return withLuminance(withSaturation(b, saturation(s)), luminance(b));
    case 14: return withLuminance(s, luminance(b));
    case 15: return withLuminance(b, luminance(s));
    default: return s;
  }
}

vec4 blended(vec4 source, float opacity) {
  int mode = int(data[more.w].x);
  vec4 b = texelFetch(backdrop, ivec2(gl_FragCoord.xy + origin - data[more.w].yz), 0);
  source *= opacity;
  if (mode == 16) return vec4(min(source.rgb + b.rgb, 1.0) - b.rgb * (1.0 - source.a), source.a);
  vec4 s = straight(source);
  b = straight(b);
  return vec4(((1.0 - b.a) * s.rgb + b.a * blend(mode, b.rgb, s.rgb)) * s.a, s.a);
}

// Of a layer, of which only a part may be in use.
vec4 texel() {
  if (more.x == kImage && more.w != 0u) return texture(tex, clamp(uv, data[more.w].xy, data[more.w].zw));
  return texture(tex, uv);
}

void main() {
  uint kind = more.x;
  bool isExact = more.y == 0u;
  vec4 c;
  if (kind == kSolid) {
    c = vec4(color.rgb * color.a, color.a);
  } else if (kind == kImage) {
    c = texel() * color.a;
  } else if (kind == kCoverage) {
    c = vec4(color.rgb * color.a, color.a) * texture(tex, uv).r;
  } else if (kind == kTiled) {
    // The gradients must not see the jump between tiles.
    c = textureGrad(tex, fract(uv), dFdx(uv), dFdy(uv)) * color.a;
  } else if (kind == kSharp) {
    vec2 size = vec2(textureSize(tex, 0));
    c = textureLod(tex, (floor(fract(uv) * size) + 0.5) / size, 0.0) * color.a;
  } else if (kind <= kConic) {
    c = gradient(kind) * color.a;
  } else if (kind == kShadow) {
    c = vec4(color.rgb * color.a, color.a) * shadow();
  } else if (kind == kShadowInside) {
    c = vec4(color.rgb * color.a, color.a) * (1.0 - shadow());
  } else if (kind == kBlur) {
    c = blurred();
  } else if (kind == kFiltered) {
    c = filtered(texture(tex, uv));
  } else if (kind == kTint) {
    c = vec4(color.rgb * color.a, color.a) * texture(tex, uv).a;
  } else if (kind == kBlend) {
    c = blended(texture(tex, uv), color.a);
  } else {
    vec4 t = texture(tex, uv);
    c = vec4(dot(t.rgb, vec3(0.2126, 0.7152, 0.0722)));
  }
  // Upright pictures and glyphs begin and end with whole pixels.
  bool hasEdge = kind == kSolid || (kind >= kLinear && kind <= kConic) || more.z != 0u || (!isExact && kind != kCoverage && kind < kBlur);
  if (hasEdge && kind != kShadow && kind != kShadowInside) c *= shapeCoverage(isExact);
  if (clips != 0u || !isExact) c *= clipCoverage();
  outColor = c;
}
