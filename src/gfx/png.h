#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace twb::gfx {

// Encodes 8-bit RGBA pixels, for screenshots.
std::vector<uint8_t> encodePng(uint32_t width, uint32_t height, std::span<const uint8_t> rgba);

}  // namespace twb::gfx
