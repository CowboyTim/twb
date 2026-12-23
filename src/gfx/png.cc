#include "gfx/png.h"

#include <zlib.h>

#include <string_view>

#include "base/log.h"

namespace twb::gfx {
namespace {

void put32(std::vector<uint8_t>& out, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(v >> shift));
}

void putChunk(std::vector<uint8_t>& out, std::string_view type, std::span<const uint8_t> data) {
  put32(out, static_cast<uint32_t>(data.size()));
  const size_t start = out.size();
  out.insert(out.end(), type.begin(), type.end());
  out.insert(out.end(), data.begin(), data.end());
  put32(out, static_cast<uint32_t>(
                 ::crc32(0, out.data() + start, static_cast<uInt>(out.size() - start))));
}

}  // namespace

std::vector<uint8_t> encodePng(uint32_t width, uint32_t height, std::span<const uint8_t> rgba) {
  const size_t stride = size_t{width} * 4;
  TWB_CHECK(rgba.size() == stride * height);
  std::vector<uint8_t> rows;
  for (uint32_t y = 0; y < height; ++y) {
    rows.push_back(0);  // no filter
    const auto row = rgba.subspan(y * stride, stride);
    rows.insert(rows.end(), row.begin(), row.end());
  }
  uLongf size = ::compressBound(rows.size());
  std::vector<uint8_t> packed(size);
  TWB_CHECK(::compress2(packed.data(), &size, rows.data(), rows.size(), Z_BEST_SPEED) == Z_OK);
  packed.resize(size);

  std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  std::vector<uint8_t> header;
  put32(header, width);
  put32(header, height);
  header.insert(header.end(), {8, 6, 0, 0, 0});  // 8 bits per channel, RGBA
  putChunk(out, "IHDR", header);
  putChunk(out, "IDAT", packed);
  putChunk(out, "IEND", {});
  return out;
}

}  // namespace twb::gfx
