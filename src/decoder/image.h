#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace twb::decoder {

struct DecodedImage {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;  // premultiplied, 4 * width * height bytes
};

struct ImageLimits {
  // Larger images are scaled down. The GPU process accepts no more than this.
  uint32_t maxSide = 8192;
  // As the file states them. Images with more are refused.
  uint64_t maxPixels = (512ull << 20) / 4;
};

// Decodes a PNG or JPEG, told apart by their first bytes. Colour profiles are
// ignored. If the file is cut off or damaged after its header, the part that
// could not be decoded is transparent.
std::optional<DecodedImage> decodeImage(std::span<const uint8_t> file,
                                        const ImageLimits& limits = {});

}  // namespace twb::decoder
