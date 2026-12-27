#include "browser/icons.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>

namespace twb::browser {
namespace {

struct Point {
  float x, y;
};

// Lines through these points, on a grid of 16 by 16.
using Path = std::vector<Point>;

constexpr float kHalfWidth = 0.8f;

std::vector<Path> pathsOf(Icon icon) {
  switch (icon) {
    case Icon::Back: return {{{13, 8}, {3, 8}}, {{7.5f, 3.5f}, {3, 8}, {7.5f, 12.5f}}};
    case Icon::Forward: return {{{3, 8}, {13, 8}}, {{8.5f, 3.5f}, {13, 8}, {8.5f, 12.5f}}};
    case Icon::Reload: {
      Path arc;
      for (int i = 0; i <= 24; ++i) {
        const float a = (0.15f + 1.6f * static_cast<float>(i) / 24) * std::numbers::pi_v<float>;
        arc.push_back({8 + 5 * std::cos(a), 8 + 5 * std::sin(a)});
      }
      const Point end = arc.back();
      return {arc, {{end.x + 1.2f, end.y - 3.4f}, {end.x + 0.5f, end.y + 0.5f}, {end.x - 3.4f, end.y + 0.2f}}};
    }
    case Icon::Stop: return {{{4, 4}, {12, 12}}, {{12, 4}, {4, 12}}};
    case Icon::Close: return {{{4.5f, 4.5f}, {11.5f, 11.5f}}, {{11.5f, 4.5f}, {4.5f, 11.5f}}};
    case Icon::Plus: return {{{8, 3}, {8, 13}}, {{3, 8}, {13, 8}}};
    case Icon::Menu: return {{{3, 4}, {13, 4}}, {{3, 8}, {13, 8}}, {{3, 12}, {13, 12}}};
    case Icon::Folder: return {{{2.5f, 13}, {2.5f, 3.5f}, {6.5f, 3.5f}, {8, 5.5f}, {13.5f, 5.5f}, {13.5f, 13}, {2.5f, 13}}};
    case Icon::Download: return {{{8, 2.5f}, {8, 10.5f}}, {{4.5f, 7}, {8, 10.5f}, {11.5f, 7}}, {{3, 13.5f}, {13, 13.5f}}};
    case Icon::Star:
    case Icon::StarFilled: {
      Path star;
      for (int i = 0; i <= 10; ++i) {
        const float a = (static_cast<float>(i) / 5 - 0.5f) * std::numbers::pi_v<float>;
        const float r = i % 2 ? 2.7f : 6.3f;
        star.push_back({8 + r * std::cos(a), 8.5f + r * std::sin(a)});
      }
      return {star};
    }
  }
  return {};
}

float distanceTo(Point p, Point a, Point b) {
  const float dx = b.x - a.x, dy = b.y - a.y;
  const float t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / (dx * dx + dy * dy), 0.f, 1.f);
  return std::hypot(p.x - a.x - t * dx, p.y - a.y - t * dy);
}

bool isInside(Point p, const Path& path) {
  bool inside = false;
  for (size_t i = 0; i + 1 < path.size(); ++i) {
    const Point a = path[i], b = path[i + 1];
    if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) inside = !inside;
  }
  return inside;
}

}  // namespace

std::vector<uint8_t> drawIcon(Icon icon, uint32_t size, gfx::Color color) {
  const auto paths = pathsOf(icon);
  const float pixel = 16 / static_cast<float>(size);
  std::vector<uint8_t> out;
  out.reserve(size_t{size} * size * 4);
  for (uint32_t y = 0; y < size; ++y) {
    for (uint32_t x = 0; x < size; ++x) {
      const Point p{(static_cast<float>(x) + 0.5f) * pixel, (static_cast<float>(y) + 0.5f) * pixel};
      float distance = 100;
      for (const Path& path : paths) {
        for (size_t i = 0; i + 1 < path.size(); ++i) distance = std::min(distance, distanceTo(p, path[i], path[i + 1]));
        if (icon == Icon::StarFilled && isInside(p, path)) distance = 0;
      }
      // Fades over the width of one pixel at the edge.
      const float coverage = std::clamp((kHalfWidth - distance) / pixel + 0.5f, 0.f, 1.f);
      const float alpha = coverage * static_cast<float>(color.a) / 255;
      for (const uint8_t c : {color.r, color.g, color.b}) {
        out.push_back(static_cast<uint8_t>(std::lround(alpha * static_cast<float>(c))));
      }
      out.push_back(static_cast<uint8_t>(std::lround(alpha * 255)));
    }
  }
  return out;
}

}  // namespace twb::browser
