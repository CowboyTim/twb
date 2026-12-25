#include "decoder/image.h"

#include <algorithm>
#include <cmath>

#include "encode.h"
#include "test.h"

using namespace twb;
using decoder::DecodedImage;
using decoder::decodeImage;
using test::Bytes;

namespace {

struct Pixel {
  int r = 0, g = 0, b = 0, a = 0;
  bool operator==(const Pixel&) const = default;
};
Pixel at(const DecodedImage& image, uint32_t x, uint32_t y) {
  const uint8_t* p = image.rgba.data() + (size_t{y} * image.width + x) * 4;
  return {p[0], p[1], p[2], p[3]};
}
int distance(const Pixel& a, const Pixel& b) {
  return std::max(
      {std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b), std::abs(a.a - b.a)});
}
Pixel premultiplied(Pixel p) {
  const auto by = [&](int c) { return static_cast<int>(std::lround(c * p.a / 255.0)); };
  return {by(p.r), by(p.g), by(p.b), p.a};
}

// The largest difference from what expected(x, y) says; 999 if the size is wrong.
template <typename F>
int worst(const std::optional<DecodedImage>& image, uint32_t width, uint32_t height, F expected) {
  if (!image || image->width != width || image->height != height ||
      image->rgba.size() != size_t{width} * height * 4) {
    return 999;
  }
  int most = 0;
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x)
      most = std::max(most, distance(at(*image, x, y), expected(x, y)));
  }
  return most;
}

Bytes cut(const Bytes& file, size_t size) {
  return {file.begin(), file.begin() + static_cast<ptrdiff_t>(size)};
}

unsigned noise(uint32_t x, uint32_t y, int c) {
  uint32_t h = x * 374761393u + y * 668265263u + static_cast<uint32_t>(c) * 2147483647u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

Bytes exif(int orientation, bool little) {
  Bytes out = {'E', 'x', 'i', 'f', 0, 0};
  const auto put = [&](uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) {
      out.push_back(static_cast<uint8_t>(v >> 8 * (little ? i : bytes - 1 - i)));
    }
  };
  out.insert(out.end(), 2, little ? 'I' : 'M');
  put(42, 2);
  put(8, 4);
  put(2, 2);  // entries
  put(0x0100, 2), put(4, 2), put(1, 4), put(77, 4);
  put(0x0112, 2), put(3, 2), put(1, 4), put(static_cast<uint32_t>(orientation), 2), put(0, 2);
  put(0, 4);
  return out;
}

// Smooth, so that JPEG keeps it nearly exactly.
uint8_t ramp(uint32_t x, uint32_t y, int c) {
  return static_cast<uint8_t>(c == 0 ? 20 + x * 2 : c == 1 ? 200 - y * 2 : 100 + x);
}
Pixel rampPixel(uint32_t x, uint32_t y) {
  return {ramp(x, y, 0), ramp(x, y, 1), ramp(x, y, 2), 255};
}

}  // namespace

TEST(png_every_type_and_depth) {
  constexpr std::pair<int, int> kFormats[] = {{0, 1}, {0, 2},  {0, 4},  {0, 8}, {0, 16},
                                              {2, 8}, {2, 16}, {3, 1},  {3, 2}, {3, 4},
                                              {3, 8}, {4, 8},  {4, 16}, {6, 8}, {6, 16}};
  for (const auto& [type, depth] : kFormats) {
    for (const bool interlaced : {false, true}) {
      for (const bool keyed : {false, true}) {
        if (keyed && type >= 4) continue;
        for (const uint32_t width : {1u, 3u, 21u}) {
          test::PngSpec s;
          s.width = width;
          s.height = 13;
          s.depth = depth;
          s.type = type;
          s.interlaced = interlaced;
          const unsigned max = (1u << depth) - 1;
          s.sample = [&](uint32_t x, uint32_t y, int c) { return noise(x, y, c) & max; };
          if (type == 3) {
            for (unsigned i = 0; i <= max; ++i) {
              for (int c = 0; c < 3; ++c)
                s.palette.push_back(static_cast<uint8_t>(noise(i, 99, c)));
            }
            // Leaves out the last entries, which are then opaque.
            if (keyed) s.transparency = {0, 128};
          } else if (keyed) {
            // The colour of one of the pixels becomes transparent.
            for (int c = 0; c < s.channels(); ++c) {
              const unsigned v = s.sample(0, 5, c);
              s.transparency.push_back(static_cast<uint8_t>(v >> 8));
              s.transparency.push_back(static_cast<uint8_t>(v));
            }
          }
          const auto to8 = [&](unsigned v) {
            return static_cast<int>(std::lround(v * 255.0 / max));
          };
          const auto expected = [&](uint32_t x, uint32_t y) -> Pixel {
            const auto v = [&](int c) { return s.sample(x, y, c); };
            Pixel p;
            if (type == 3) {
              const size_t i = v(0);
              p = {s.palette[i * 3], s.palette[i * 3 + 1], s.palette[i * 3 + 2], 255};
              if (i < s.transparency.size()) p.a = s.transparency[i];
            } else if (type == 0 || type == 4) {
              p = {to8(v(0)), to8(v(0)), to8(v(0)), type == 4 ? to8(v(1)) : 255};
              if (keyed && v(0) == s.sample(0, 5, 0)) p.a = 0;
            } else {
              p = {to8(v(0)), to8(v(1)), to8(v(2)), type == 6 ? to8(v(3)) : 255};
              if (keyed && v(0) == s.sample(0, 5, 0) && v(1) == s.sample(0, 5, 1) &&
                  v(2) == s.sample(0, 5, 2)) {
                p.a = 0;
              }
            }
            return premultiplied(p);
          };
          const int off = worst(decodeImage(encodePng(s)), s.width, s.height, expected);
          EXPECT_EQ(off, 0);
          if (off) {
            std::cerr << "type " << type << " depth " << depth << (interlaced ? " interlaced" : "")
                      << (keyed ? " tRNS" : "") << " width " << width << '\n';
          }
        }
      }
    }
  }
}

TEST(png_gamma_and_profiles_are_ignored) {
  test::PngSpec s;
  s.type = 2;
  s.width = s.height = 4;
  s.sample = [](uint32_t x, uint32_t y, int c) { return noise(x, y, c) & 255; };
  const auto plain = decodeImage(encodePng(s));
  s.extra = {
      {"gAMA", {0, 0, 0x27, 0x10}}, {"iCCP", {'x', 0, 0, 1, 2, 3}}, {"tEXt", Bytes(5000, 'a')}};
  const auto tagged = decodeImage(encodePng(s));
  EXPECT(plain && tagged && plain->rgba == tagged->rgba);
}

TEST(png_cut_off) {
  test::PngSpec s;
  s.width = s.height = 40;
  s.type = 2;
  s.sample = [](uint32_t x, uint32_t y, int c) { return noise(x, y, c) & 255; };
  const auto expected = [&](uint32_t x, uint32_t y) {
    const auto v = [&](int c) { return static_cast<int>(s.sample(x, y, c)); };
    return Pixel{v(0), v(1), v(2), 255};
  };
  const Bytes file = encodePng(s);
  EXPECT_EQ(worst(decodeImage(file), 40, 40, expected), 0);
  size_t rowsBefore = 0;
  for (size_t size = 0; size <= file.size(); ++size) {
    const auto image = decodeImage(cut(file, size));
    // 8 signature, 25 IHDR, 8 for the start of IDAT.
    if (size < 33) {
      EXPECT(!image);
    }
    if (size >= 41) {
      EXPECT(image.has_value());
    }
    if (!image) continue;
    // Whole rows from the top, and nothing below.
    size_t rows = 0;
    while (rows < 40 && at(*image, 0, static_cast<uint32_t>(rows)).a == 255) ++rows;
    EXPECT_EQ(worst(image, 40, 40,
                    [&](uint32_t x, uint32_t y) { return y < rows ? expected(x, y) : Pixel{}; }),
              0);
    EXPECT(rows >= rowsBefore);
    rowsBefore = rows;
    // Noise does not compress, so rows come in proportion to the bytes.
    if (size == 41 + 121 * 20 + 50) {
      EXPECT(rows >= 18 && rows <= 20);
    }
  }
  EXPECT_EQ(rowsBefore, 40u);

  // A quarter of an interlaced file already covers the whole area.
  s.interlaced = true;
  const Bytes interlaced = encodePng(s);
  const auto coarse = decodeImage(cut(interlaced, interlaced.size() / 4));
  EXPECT(coarse && at(*coarse, 39, 39).a == 255 && at(*coarse, 0, 0) == expected(0, 0));
}

TEST(png_damaged) {
  test::PngSpec s;
  s.width = s.height = 40;
  s.type = 2;
  s.sample = [](uint32_t x, uint32_t y, int c) { return noise(x, y, c) & 255; };
  const Bytes file = encodePng(s);
  Bytes badHeader = file;
  badHeader[20] ^= 1;
  EXPECT(!decodeImage(badHeader));
  Bytes badStart = file;
  badStart[41] ^= 0xFF;  // the zlib header
  EXPECT(!decodeImage(badStart));
  // A single pixel of which both checksums are wrong.
  test::PngSpec one;
  one.sample = [](uint32_t, uint32_t, int) { return 255u; };
  Bytes badSums = encodePng(one);
  badSums[badSums.size() - 13] ^= 1;
  badSums[badSums.size() - 17] ^= 1;
  EXPECT_EQ(worst(decodeImage(badSums), 1, 1, [](uint32_t, uint32_t) { return Pixel{255, 255, 255, 255}; }), 0);
  // Any single change must leave the decoder standing.
  for (size_t i = 0; i < file.size(); ++i) {
    Bytes b = file;
    b[i] ^= static_cast<uint8_t>(1 + i % 255);
    const auto image = decodeImage(b);
    EXPECT(!image || image->rgba.size() == size_t{image->width} * image->height * 4);
  }
}

TEST(png_bombs) {
  EXPECT(!decodeImage(test::pngHeader(0, 5, 8, 6, false)));
  // Refused before any memory is set aside.
  for (const auto& [w, h] :
       {std::pair{0x7FFFFFFFu, 0x7FFFFFFFu}, {1'000'000u, 1'000'000u}, {1'000'000u, 200u}}) {
    Bytes huge = test::pngHeader(w, h, 1, 0, false);
    test::appendChunk(huge, "IDAT", {0x78, 0xDA, 0x03, 0x00});
    EXPECT(!decodeImage(huge));
  }
  // Text that unpacks to 100 MB.
  Bytes zeros(100'000'000), packed(200'000);
  uLongf size = packed.size();
  EXPECT_EQ(::compress2(packed.data(), &size, zeros.data(), zeros.size(), 9), Z_OK);
  packed.resize(size);
  packed.insert(packed.begin(), {'x', 0, 0});
  test::PngSpec s;
  s.sample = [](uint32_t, uint32_t, int) { return 255u; };
  s.extra = {{"zTXt", packed}, {"iCCP", packed}};
  EXPECT_EQ(worst(decodeImage(encodePng(s)), 1, 1,
                  [](uint32_t, uint32_t) { return Pixel{255, 255, 255, 255}; }),
            0);
}

TEST(jpeg_variants) {
  for (const bool progressive : {false, true}) {
    for (const bool subsampled : {false, true}) {
      for (const int restartRows : {0, 1}) {
        test::JpegSpec s;
        s.width = 61;
        s.height = 45;
        s.progressive = progressive;
        s.subsampled = subsampled;
        s.restartRows = restartRows;
        s.sample = ramp;
        EXPECT(worst(decodeImage(encodeJpeg(s)), 61, 45, rampPixel) <= (subsampled ? 5 : 3));
        // Stored as RGB, there is no colour conversion to round.
        s.stored = JCS_RGB;
        if (!subsampled) {
          EXPECT(worst(decodeImage(encodeJpeg(s)), 61, 45, rampPixel) <= 1);
        }
        s.input = s.stored = JCS_GRAYSCALE;
        EXPECT(worst(decodeImage(encodeJpeg(s)), 61, 45, [](uint32_t x, uint32_t) {
                 const int v = ramp(x, 0, 0);
                 return Pixel{v, v, v, 255};
               }) <= 1);
      }
    }
  }
}

TEST(jpeg_flat_colours_are_exact) {
  test::JpegSpec s;
  s.input = s.stored = JCS_GRAYSCALE;
  for (const int v : {0, 1, 127, 128, 254, 255}) {
    s.sample = [&](uint32_t, uint32_t, int) { return static_cast<uint8_t>(v); };
    EXPECT_EQ(worst(decodeImage(encodeJpeg(s)), 16, 16,
                    [&](uint32_t, uint32_t) { return Pixel{v, v, v, 255}; }),
              0);
  }
}

TEST(jpeg_cmyk) {
  constexpr uint8_t kInk[] = {200, 40, 0, 60};  // cyan, magenta, yellow, black
  const auto expected = [&](uint32_t, uint32_t) {
    const auto c = [&](int i) {
      return static_cast<int>(std::lround((255 - kInk[i]) * (255 - kInk[3]) / 255.0));
    };
    return Pixel{c(0), c(1), c(2), 255};
  };
  test::JpegSpec s;
  s.input = s.stored = JCS_CMYK;
  s.sample = [&](uint32_t, uint32_t, int c) { return kInk[c]; };
  EXPECT(worst(decodeImage(encodeJpeg(s)), 16, 16, expected) <= 1);
  // Adobe's convention: the marker, and inverted values.
  s.adobe = true;
  s.sample = [&](uint32_t, uint32_t, int c) { return static_cast<uint8_t>(255 - kInk[c]); };
  EXPECT(worst(decodeImage(encodeJpeg(s)), 16, 16, expected) <= 1);
  s.stored = JCS_YCCK;
  for (const bool progressive : {false, true}) {
    s.progressive = progressive;
    EXPECT(worst(decodeImage(encodeJpeg(s)), 16, 16, expected) <= 2);
  }
}

TEST(jpeg_orientation) {
  test::JpegSpec s;
  s.width = 50;
  s.height = 34;
  s.sample = ramp;
  constexpr uint32_t w = 50, h = 34;
  // Where a pixel of the upright image is in the file.
  using Map = std::pair<uint32_t, uint32_t> (*)(uint32_t, uint32_t);
  constexpr Map kMaps[] = {
      [](uint32_t x, uint32_t y) { return std::pair{x, y}; },
      [](uint32_t x, uint32_t y) { return std::pair{w - 1 - x, y}; },
      [](uint32_t x, uint32_t y) { return std::pair{w - 1 - x, h - 1 - y}; },
      [](uint32_t x, uint32_t y) { return std::pair{x, h - 1 - y}; },
      [](uint32_t x, uint32_t y) { return std::pair{y, x}; },
      [](uint32_t x, uint32_t y) { return std::pair{y, h - 1 - x}; },
      [](uint32_t x, uint32_t y) { return std::pair{w - 1 - y, h - 1 - x}; },
      [](uint32_t x, uint32_t y) { return std::pair{w - 1 - y, x}; },
  };
  for (int o = 1; o <= 8; ++o) {
    for (const bool little : {false, true}) {
      s.app1 = exif(o, little);
      const auto image = decodeImage(encodeJpeg(s));
      const auto expected = [&](uint32_t x, uint32_t y) {
        const auto [fx, fy] = kMaps[o - 1](x, y);
        return rampPixel(fx, fy);
      };
      EXPECT(worst(image, o < 5 ? w : h, o < 5 ? h : w, expected) <= 3);
    }
  }
  // Nonsense is ignored.
  s.app1 = exif(9, true);
  EXPECT(worst(decodeImage(encodeJpeg(s)), w, h, rampPixel) <= 3);
  const Bytes good = exif(3, true);
  for (size_t size = 0; size < good.size(); ++size) {
    s.app1 = cut(good, size);
    EXPECT(decodeImage(encodeJpeg(s)).has_value());
  }
  s.app1 = good;
  s.app1[10] = s.app1[11] = s.app1[12] = s.app1[13] = 0xFF;  // offset of the directory
  EXPECT(worst(decodeImage(encodeJpeg(s)), w, h, rampPixel) <= 3);
}

TEST(jpeg_cut_off) {
  for (const bool progressive : {false, true}) {
    test::JpegSpec s;
    s.width = 8;
    s.height = 80;
    s.progressive = progressive;
    s.sample = [](uint32_t x, uint32_t y, int c) {
      return static_cast<uint8_t>(noise(x / 2, y / 2, c));
    };
    const Bytes file = encodeJpeg(s);
    const auto whole = decodeImage(file);
    EXPECT(whole.has_value());
    if (!whole) return;
    uint32_t rowsBefore = 0;
    size_t header = 0;  // how much it takes to get an image
    for (size_t size = 0; size <= file.size(); ++size) {
      const auto image = decodeImage(cut(file, size));
      EXPECT(image || !header);
      if (!image) continue;
      if (!header) header = size;
      const bool half = size == (header + file.size()) / 2;
      uint32_t rows = 0;
      while (rows < 80 && at(*image, 0, rows).a == 255) ++rows;
      EXPECT(rows >= rowsBefore && rows % 8 == 0);
      rowsBefore = rows;
      EXPECT_EQ(worst(image, 8, 80,
                      [&](uint32_t x, uint32_t y) {
                        if (y >= rows) return Pixel{};
                        // Later scans refine these.
                        return progressive ? at(*image, x, y) : at(*whole, x, y);
                      }),
                0);
      if (!progressive && half) {
        EXPECT(rows >= 24 && rows <= 40);
      }
      // Early on, a progressive file covers everything.
      if (progressive && half) {
        EXPECT_EQ(rows, 80u);
      }
    }
    EXPECT(header > 0);
    // Only the end marker is missing.
    const auto almost = decodeImage(cut(file, file.size() - 2));
    EXPECT(almost && almost->rgba == whole->rgba);
  }
}

TEST(jpeg_damaged) {
  for (const bool progressive : {false, true}) {
    test::JpegSpec s;
    s.progressive = progressive;
    s.subsampled = true;
    s.width = s.height = 32;
    s.sample = ramp;
    const Bytes file = encodeJpeg(s);
    for (size_t i = 0; i < file.size(); ++i) {
      for (const uint8_t change : {0x01, 0x80, 0xFF}) {
        Bytes b = file;
        b[i] ^= change;
        const auto image = decodeImage(b);
        EXPECT(!image || image->rgba.size() == size_t{image->width} * image->height * 4);
      }
    }
  }
}

TEST(jpeg_bombs) {
  test::JpegSpec s;
  s.progressive = true;
  s.sample = ramp;
  Bytes file = encodeJpeg(s);
  const uint8_t scan[] = {0xFF, 0xDA};
  const auto last = std::find_end(file.begin(), file.end(), std::begin(scan), std::end(scan));
  EXPECT(last != file.end());
  // The last scan, over and over.
  const Bytes repeated(last, file.end() - 2);
  const auto withScans = [&](int count) {
    Bytes b(file.begin(), last);
    for (int i = 0; i < count; ++i) b.insert(b.end(), repeated.begin(), repeated.end());
    b.insert(b.end(), {0xFF, 0xD9});
    return b;
  };
  EXPECT(decodeImage(withScans(20)).has_value());
  EXPECT(!decodeImage(withScans(5000)));

  // 65500 x 65500 according to the header.
  Bytes huge = file;
  const uint8_t frame[] = {0xFF, 0xC2};
  const auto at = std::search(huge.begin(), huge.end(), std::begin(frame), std::end(frame));
  EXPECT(at != huge.end());
  at[5] = at[7] = 0xFF;
  at[6] = at[8] = 0xDC;
  EXPECT(!decodeImage(huge));
}

TEST(large_images_are_scaled_down) {
  const decoder::ImageLimits small{.maxSide = 32};
  test::PngSpec p;
  p.type = 6;
  p.width = 100;
  p.height = 50;
  // Constant colours stay exactly the same.
  p.sample = [](uint32_t, uint32_t, int c) {
    return c == 3 ? 255u : 10u + static_cast<unsigned>(c);
  };
  EXPECT_EQ(worst(decodeImage(encodePng(p), small), 32, 16,
                  [](uint32_t, uint32_t) { return Pixel{10, 11, 12, 255}; }),
            0);
  // Each target pixel is the average of the area it covers.
  p.width = 48;
  p.height = 1;
  p.sample = [](uint32_t x, uint32_t, int c) { return c == 3 ? 255u : x % 3 * 90; };
  EXPECT_EQ(worst(decodeImage(encodePng(p), small), 32, 1,
                  [](uint32_t x, uint32_t) {
                    const int v = x % 2 == 0 ? 30 : 150;  // (0 + 90/2) / 1.5 and (90/2 + 180) / 1.5
                    return Pixel{v, v, v, 255};
                  }),
            0);
  // Never down to nothing.
  p.width = 1;
  p.height = 1000;
  EXPECT_EQ(worst(decodeImage(encodePng(p), small), 1, 32,
                  [](uint32_t, uint32_t) { return Pixel{0, 0, 0, 255}; }),
            0);

  for (const uint32_t width : {33u, 64u, 100u, 700u}) {
    test::JpegSpec s;
    s.width = width;
    s.height = width / 2;
    s.sample = [&](uint32_t x, uint32_t, int) { return static_cast<uint8_t>(x * 250 / width); };
    s.app1 = exif(6, true);  // turned after scaling
    const auto image = decodeImage(encodeJpeg(s), small);
    EXPECT(image && image->width == 16 && image->height == 32);
    EXPECT(worst(image, 16, 32, [&](uint32_t, uint32_t y) {
             const int v = static_cast<int>((y + 0.5) * 250 / 32);
             return Pixel{v, v, v, 255};
           }) <= 5);
  }
  // The real limit, just above it.
  p.width = 8200;
  p.height = 2;
  const auto real = decodeImage(encodePng(p));
  EXPECT(real && real->width == 8192 && real->height == 2);
}

TEST(other_files) {
  EXPECT(!decodeImage({}));
  EXPECT(!decodeImage(Bytes{0x89, 'P', 'N', 'G'}));
  EXPECT(!decodeImage(Bytes{0xFF, 0xD8, 0xFF}));
  EXPECT(!decodeImage(Bytes{'G', 'I', 'F', '8', '9', 'a', 0, 0, 0, 0}));
  Bytes junk(5000);
  for (size_t i = 0; i < junk.size(); ++i)
    junk[i] = static_cast<uint8_t>(noise(static_cast<uint32_t>(i), 1, 2));
  EXPECT(!decodeImage(junk));
  const uint8_t png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  std::copy(std::begin(png), std::end(png), junk.begin());
  EXPECT(!decodeImage(junk));
  junk[0] = 0xFF, junk[1] = 0xD8, junk[2] = 0xFF;
  EXPECT(!decodeImage(junk));
}
