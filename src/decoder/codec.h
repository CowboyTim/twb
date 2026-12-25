#pragma once

#include <csetjmp>
#include <memory>
#include <type_traits>

#include "decoder/image.h"

// Shared by the wrappers around the image libraries.

namespace twb::decoder {

// The libraries report errors with longjmp, which skips destructors. All calls
// that can fail go through here. Returns false if step() ended with
// longjmp(env, 1). Neither step nor any callback of the library may have a
// local variable with a destructor at a point where the library can fail.
template <typename Step>
[[gnu::noinline]] bool guarded(std::jmp_buf& env, const Step& step) {
  static_assert(std::is_trivially_destructible_v<Step>);
  if (setjmp(env) != 0) return false;
  step();
  return true;
}

inline bool withinLimits(uint64_t width, uint64_t height, const ImageLimits& limits) {
  return width > 0 && height > 0 && width <= limits.maxPixels / height;
}

// These may return images larger than maxSide.
std::optional<DecodedImage> decodePng(std::span<const uint8_t> file, const ImageLimits& limits);
// Stores the EXIF orientation, 1 to 8, which is yet to be applied, or 0.
std::optional<DecodedImage> decodeJpeg(std::span<const uint8_t> file, const ImageLimits& limits,
                                       int& orientation);

std::unique_ptr<ImageReader> openGif(std::span<const uint8_t> file, const ImageLimits& limits);
std::unique_ptr<ImageReader> openWebp(std::span<const uint8_t> file, const ImageLimits& limits);
std::unique_ptr<ImageReader> openAvif(std::span<const uint8_t> file, const ImageLimits& limits);

}  // namespace twb::decoder
