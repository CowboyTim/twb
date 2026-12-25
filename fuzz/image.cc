#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "base/log.h"
#include "decoder/image.h"

namespace {

uint32_t read32(const uint8_t* p) {
  return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
}

// A mutation nearly always breaks a chunk's checksum, and libpng would look no
// further.
void repairChecksums(std::vector<uint8_t>& file) {
  if (file.size() < 8 || std::memcmp(file.data(), "\x89PNG", 4) != 0) return;
  for (size_t at = 8; file.size() - at >= 12;) {
    const size_t size = read32(&file[at]);
    if (size > file.size() - at - 12) return;
    const auto sum = static_cast<uint32_t>(::crc32(0, &file[at + 4], static_cast<uInt>(size + 4)));
    for (size_t i = 0; i < 4; ++i)
      file[at + 8 + size + i] = static_cast<uint8_t>(sum >> (24 - 8 * i));
    at += size + 12;
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::vector<uint8_t> file(data, data + size);
  repairChecksums(file);
  // Small, both for speed and to reach the code that scales down.
  const twb::decoder::ImageLimits limits{.maxSide = 40, .maxPixels = 1 << 18};
  const auto reader = twb::decoder::openImage(file, limits);
  uint32_t w = 0, h = 0;
  for (int n = 0; reader && n < (reader->isAnimated ? 6 : 1); ++n) {
    const auto frame = reader->next();
    if (!frame) break;
    const twb::decoder::DecodedImage* const image = &frame->image;
    TWB_CHECK(n == 0 || (image->width == w && image->height == h));
    TWB_CHECK(!reader->isAnimated || frame->duration > 0);
    w = image->width;
    h = image->height;
    TWB_CHECK(image->width >= 1 && image->width <= limits.maxSide);
    TWB_CHECK(image->height >= 1 && image->height <= limits.maxSide);
    TWB_CHECK(image->rgba.size() == size_t{image->width} * image->height * 4);
    for (size_t i = 0; i < image->rgba.size(); i += 4) {
      const uint8_t* p = &image->rgba[i];
      TWB_CHECK(std::max({p[0], p[1], p[2]}) <= p[3]) << "not premultiplied";
    }
  }
  return 0;
}
