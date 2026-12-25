#pragma once

#include <cstdint>
#include <memory>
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

struct ImageFrame {
  DecodedImage image;
  uint32_t index = 0;
  uint32_t duration = 0;  // milliseconds; only of animations
};

class ImageReader {
 public:
  virtual ~ImageReader() = default;
  // The next frame, and after the last one the first again. Nullopt if it cannot be decoded.
  virtual std::optional<ImageFrame> next() = 0;
  bool isAnimated = false;
  uint32_t plays = 1;   // how often it is shown; 0: again and again
  int orientation = 0;  // as EXIF has it, which is yet to be applied
};

// Reads a PNG, JPEG, GIF, WebP or AVIF, told apart by their first bytes. The file
// has to stay for as long as the reader. Null for anything else.
std::unique_ptr<ImageReader> openImage(std::span<const uint8_t> file, const ImageLimits& limits = {});

// The first frame of an image. Colour profiles are
// ignored. If the file is cut off or damaged after its header, the part that
// could not be decoded is transparent.
std::optional<DecodedImage> decodeImage(std::span<const uint8_t> file,
                                        const ImageLimits& limits = {});

}  // namespace twb::decoder
