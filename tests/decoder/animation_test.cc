// Decodes GIF, WebP and AVIF, with one frame and with more.

#include <algorithm>
#include <fstream>
#include <iterator>

#include "decoder/image.h"
#include "test.h"

using namespace twb;
using decoder::openImage;

namespace {

using Bytes = std::vector<uint8_t>;

Bytes sample(const std::string& name) {
  std::ifstream in(std::string(TWB_SAMPLES) + "/" + name, std::ios::binary);
  EXPECT(in.good());
  return {std::istreambuf_iterator<char>(in), {}};
}

// Red, green, blue and yellow are 1 to 4; 0 is transparent.
struct GifFrame {
  uint8_t x, y, w, h;
  std::string pixels;  // digits
  uint8_t disposal = 0, delay = 5;
  bool isInterlaced = false;
};
Bytes gif(uint8_t w, uint8_t h, const std::vector<GifFrame>& frames, int loops = -1) {
  Bytes out{'G', 'I', 'F', '8', '9', 'a', w, 0, h, 0, 0x82, 0, 0};
  for (const uint8_t c : {0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0, 9, 9, 9, 9, 9, 9, 9, 9, 9}) out.push_back(c);
  const auto add = [&](std::initializer_list<int> bytes) {
    for (const int b : bytes) out.push_back(static_cast<uint8_t>(b));
  };
  if (loops >= 0) {
    add({0x21, 0xFF, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, loops, 0, 0});
  }
  for (const GifFrame& f : frames) {
    add({0x21, 0xF9, 4, f.disposal << 2 | 1, f.delay, 0, 0, 0});
    add({0x2C, f.x, 0, f.y, 0, f.w, 0, f.h, 0, f.isInterlaced ? 0x40 : 0, 3});
    // Without compression: codes of 4 bits, with a clear code (8) before they get longer.
    Bytes codes;
    for (size_t i = 0; i < f.pixels.size(); ++i) {
      if (i % 4 == 0) codes.push_back(8);
      codes.push_back(static_cast<uint8_t>(f.pixels[i] - '0'));
    }
    codes.push_back(9);
    if (codes.size() % 2) codes.push_back(0);
    add({static_cast<int>(codes.size() / 2)});
    for (size_t i = 0; i < codes.size(); i += 2) add({codes[i] | codes[i + 1] << 4});
    add({0});
  }
  add({0x3B});
  return out;
}

// The same digits for what came out; ? for another colour.
std::string digits(const std::optional<decoder::ImageFrame>& frame) {
  if (!frame) return "none";
  std::string out;
  const Bytes& p = frame->image.rgba;
  for (size_t i = 0; i < p.size(); i += 4) {
    const uint32_t c = static_cast<uint32_t>(p[i] << 16 | p[i + 1] << 8 | p[i + 2]);
    out += p[i + 3] == 0 && c == 0 ? '0' : p[i + 3] != 255 ? '?' : c == 0xFF0000 ? '1' : c == 0x00FF00 ? '2' : c == 0x0000FF ? '3' : c == 0xFFFF00 ? '4' : '?';
  }
  return out;
}

}  // namespace

TEST(gif_with_one_frame) {
  const Bytes file = gif(3, 2, {{0, 0, 3, 2, "123410"}});
  const auto reader = openImage(file);
  EXPECT(reader && !reader->isAnimated);
  EXPECT_EQ(digits(reader->next()), "123410");
  const Bytes small = gif(3, 3, {{1, 1, 2, 1, "12"}});
  EXPECT_EQ(digits(openImage(small)->next()), "000012000");
  const Bytes wrong = gif(1, 1, {{0, 0, 2, 2, "1234"}});  // larger than it says
  EXPECT_EQ(digits(openImage(wrong)->next()), "1234");
  const Bytes interlaced = gif(1, 9, {{0, 0, 1, 9, "123412341", 0, 5, true}});
  // Rows 0, 8, 4, 2, 6, 1, 3, 5, 7.
  EXPECT_EQ(digits(openImage(interlaced)->next()), "124334112");
}

TEST(gif_frames_are_drawn_over_each_other) {
  const Bytes file = gif(3, 1, {{0, 0, 3, 1, "111", 1}, {0, 0, 1, 1, "2", 3}, {1, 0, 1, 1, "3", 2}, {2, 0, 1, 1, "0", 1}, {2, 0, 1, 1, "4", 1}}, 0);
  const auto reader = openImage(file);
  EXPECT(reader && reader->isAnimated);
  EXPECT_EQ(reader->plays, 0u);
  for (int round = 0; round < 2; ++round) {
    const char* const expected[] = {"111", "211", "131", "101", "104"};
    for (uint32_t i = 0; i < 5; ++i) {
      const auto frame = reader->next();
      EXPECT_EQ(digits(frame), expected[i]);
      EXPECT(frame && frame->index == i && frame->duration == 50);
    }
  }
}

TEST(gif_times) {
  const std::vector<GifFrame> two{{0, 0, 1, 1, "1", 0, 0}, {0, 0, 1, 1, "2", 0, 2}};
  const Bytes once = gif(1, 1, two), thrice = gif(1, 1, two, 2);
  EXPECT_EQ(openImage(once)->plays, 1u);
  const auto reader = openImage(thrice);
  EXPECT_EQ(reader->plays, 3u);
  EXPECT_EQ(reader->next()->duration, 100u);
  EXPECT_EQ(reader->next()->duration, 20u);
}

TEST(damaged_gifs) {
  const Bytes file = gif(2, 2, {{0, 0, 2, 2, "1234"}, {0, 0, 2, 2, "4321"}, {0, 0, 2, 2, "1111"}}, 0);
  for (size_t n = 0; n < file.size(); ++n) {
    const Bytes cut(file.begin(), file.begin() + static_cast<ptrdiff_t>(n));
    const auto reader = openImage(cut);
    for (int i = 0; reader && i < 5; ++i) {
      const auto frame = reader->next();
      if (frame) {
    EXPECT_EQ(frame->image.rgba.size(), size_t{16});
  }
    }
  }
}

TEST(animations_of_all_formats) {
  for (const std::string name : {"red-green-animated.gif", "anim-rgb.gif", "webp-animated.webp", "colors-animated-8bpc.avif"}) {
    const Bytes file = sample(name);
    const auto reader = openImage(file);
    EXPECT(reader && reader->isAnimated);
    if (!reader) continue;
    std::vector<Bytes> first;
    // The second time around looks the same as the first.
    for (size_t i = 0, count = 0; i < 40; ++i) {
      auto frame = reader->next();
      EXPECT(frame.has_value());
      if (!frame) break;
      EXPECT(frame->duration >= 20);
      if (frame->index == 0 && i > 0 && count == 0) {
        count = i;
        EXPECT(first[0] != first[1]);
      }
      if (count == 0) {
        EXPECT_EQ(frame->index, static_cast<uint32_t>(i));
        first.push_back(std::move(frame->image.rgba));
      } else {
        EXPECT(first[i % count] == frame->image.rgba);
      }
    }
  }
}

TEST(stills) {
  const Bytes avif = sample("green.avif");
  const auto green = decoder::decodeImage(avif);
  EXPECT(green.has_value());
  if (green) {
    EXPECT(green->rgba[1] > 120 && green->rgba[0] < 10 && green->rgba[3] == 255);
  }
  const Bytes webp = sample("pattern-srgb-transparent.webp");
  const auto pattern = decoder::decodeImage(webp);
  EXPECT(pattern.has_value());
  if (pattern) {
    EXPECT(pattern->rgba[3] > 0 && pattern->rgba[3] < 255);
  }
  // Limits apply to these as well.
  EXPECT(!decoder::decodeImage(webp, {.maxPixels = 1}));
  EXPECT(!decoder::decodeImage(avif, {.maxPixels = 1}));
  const auto tiny = decoder::decodeImage(webp, {.maxSide = 1});
  EXPECT(tiny && tiny->width == 1 && tiny->height == 1);
}
