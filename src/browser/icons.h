#pragma once

#include <cstdint>
#include <vector>

#include "gfx/geometry.h"

namespace twb::browser {

enum class Icon : uint8_t { Back, Forward, Reload, Stop, Close, Plus, Star, StarFilled, Menu, Folder, Download, kLast = Download };
inline constexpr size_t kIconCount = static_cast<size_t>(Icon::kLast) + 1;

// Draws an icon as a square of premultiplied RGBA pixels.
std::vector<uint8_t> drawIcon(Icon icon, uint32_t size, gfx::Color color);

}  // namespace twb::browser
