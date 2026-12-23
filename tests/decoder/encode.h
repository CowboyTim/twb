#pragma once

#include <zlib.h>
// jpeglib.h needs these two.
#include <cstddef>
#include <cstdio>
#include <jpeglib.h>

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

// Writes image files for the tests. PNG is put together by hand, so that the
// tests decide every byte and do not depend on libpng twice.

namespace twb::test {

using Bytes = std::vector<uint8_t>;

inline void append32(Bytes& out, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(v >> shift));
}

inline void appendChunk(Bytes& out, const char* type, const Bytes& data) {
  append32(out, static_cast<uint32_t>(data.size()));
  const size_t start = out.size();
  out.insert(out.end(), type, type + 4);
  out.insert(out.end(), data.begin(), data.end());
  append32(out, static_cast<uint32_t>(
                    ::crc32(0, out.data() + start, static_cast<uInt>(out.size() - start))));
}

struct PngSpec {
  uint32_t width = 1, height = 1;
  int depth = 8;
  int type = 6;  // 0 grey, 2 RGB, 3 palette, 4 grey and alpha, 6 RGBA
  bool interlaced = false;
  Bytes palette, transparency;
  std::vector<std::pair<const char*, Bytes>> extra;  // chunks after the header
  // The value of a channel, in the file's depth.
  std::function<unsigned(uint32_t x, uint32_t y, int channel)> sample;

  int channels() const { return type == 2 ? 3 : type == 4 ? 2 : type == 6 ? 4 : 1; }
};

inline Bytes pngHeader(uint32_t width, uint32_t height, int depth, int type, bool interlaced) {
  Bytes out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  Bytes header;
  append32(header, width);
  append32(header, height);
  for (const int v : {depth, type, 0, 0, interlaced ? 1 : 0})
    header.push_back(static_cast<uint8_t>(v));
  appendChunk(out, "IHDR", header);
  return out;
}

inline Bytes encodePng(const PngSpec& s) {
  struct Pass {
    uint32_t x, y, stepX, stepY;
  };
  static constexpr Pass kAdam7[] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                                    {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
  const std::vector<Pass> passes = s.interlaced
                                       ? std::vector<Pass>(std::begin(kAdam7), std::end(kAdam7))
                                       : std::vector<Pass>{{0, 0, 1, 1}};
  Bytes raw;
  for (const Pass& p : passes) {
    if (p.x >= s.width) continue;
    for (uint32_t y = p.y; y < s.height; y += p.stepY) {
      raw.push_back(0);  // no filter
      unsigned pending = 0;
      int bits = 0;
      for (uint32_t x = p.x; x < s.width; x += p.stepX) {
        for (int c = 0; c < s.channels(); ++c) {
          pending = pending << s.depth | s.sample(x, y, c);
          for (bits += s.depth; bits >= 8; bits -= 8) {
            raw.push_back(static_cast<uint8_t>(pending >> (bits - 8)));
          }
        }
      }
      if (bits > 0) raw.push_back(static_cast<uint8_t>(pending << (8 - bits)));
    }
  }
  uLongf size = ::compressBound(raw.size());
  Bytes packed(size);
  ::compress2(packed.data(), &size, raw.data(), raw.size(), 9);
  packed.resize(size);

  Bytes out = pngHeader(s.width, s.height, s.depth, s.type, s.interlaced);
  for (const auto& [type, data] : s.extra) appendChunk(out, type, data);
  if (!s.palette.empty()) appendChunk(out, "PLTE", s.palette);
  if (!s.transparency.empty()) appendChunk(out, "tRNS", s.transparency);
  appendChunk(out, "IDAT", packed);
  appendChunk(out, "IEND", {});
  return out;
}

struct JpegSpec {
  uint32_t width = 16, height = 16;
  J_COLOR_SPACE input = JCS_RGB;
  J_COLOR_SPACE stored = JCS_YCbCr;
  bool progressive = false;
  bool subsampled = false;
  bool adobe = false;
  int restartRows = 0;
  Bytes app1;
  std::function<uint8_t(uint32_t x, uint32_t y, int channel)> sample;
};

inline Bytes encodeJpeg(const JpegSpec& s) {
  jpeg_compress_struct c;
  jpeg_error_mgr errors;  // ends the test program on errors
  c.err = jpeg_std_error(&errors);
  jpeg_create_compress(&c);
  unsigned char* data = nullptr;
  unsigned long size = 0;
  jpeg_mem_dest(&c, &data, &size);
  c.image_width = s.width;
  c.image_height = s.height;
  c.in_color_space = s.input;
  c.input_components = s.input == JCS_GRAYSCALE ? 1 : s.input == JCS_CMYK ? 4 : 3;
  jpeg_set_defaults(&c);
  jpeg_set_colorspace(&c, s.stored);
  jpeg_set_quality(&c, 100, TRUE);
  c.comp_info[0].h_samp_factor = c.comp_info[0].v_samp_factor = s.subsampled ? 2 : 1;
  c.restart_in_rows = s.restartRows;
  if (s.stored == JCS_CMYK) c.write_Adobe_marker = s.adobe ? TRUE : FALSE;
  if (s.progressive) jpeg_simple_progression(&c);
  jpeg_start_compress(&c, TRUE);
  if (!s.app1.empty()) {
    jpeg_write_marker(&c, JPEG_APP0 + 1, s.app1.data(), static_cast<unsigned>(s.app1.size()));
  }
  Bytes row(size_t{s.width} * static_cast<size_t>(c.input_components));
  while (c.next_scanline < c.image_height) {
    for (uint32_t x = 0; x < s.width; ++x) {
      for (int ch = 0; ch < c.input_components; ++ch) {
        row[x * static_cast<size_t>(c.input_components) + static_cast<size_t>(ch)] =
            s.sample(x, c.next_scanline, ch);
      }
    }
    JSAMPROW p = row.data();
    jpeg_write_scanlines(&c, &p, 1);
  }
  jpeg_finish_compress(&c);
  jpeg_destroy_compress(&c);
  Bytes out(data, data + size);
  std::free(data);
  return out;
}

}  // namespace twb::test
