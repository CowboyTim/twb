#include "decoder/image.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <initializer_list>

#include "decoder/codec.h"

namespace twb::decoder {
namespace {

bool startsWith(std::span<const uint8_t> data, std::initializer_list<uint8_t> prefix) {
  return data.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), data.begin());
}

// How a source pixel is divided between the at most two target pixels that it
// touches, when `ratio` >= 1 source pixels make a target pixel.
struct Share {
  uint32_t first;
  float toFirst, toNext;
};
Share shareOf(uint32_t from, double ratio, uint32_t targets) {
  const auto first = std::min(static_cast<uint32_t>(from / ratio), targets - 1);
  const double boundary = (first + 1.0) * ratio;
  const double next = first + 1 < targets ? std::clamp(from + 1.0 - boundary, 0.0, 1.0) : 0;
  return {first, static_cast<float>((1 - next) / ratio), static_cast<float>(next / ratio)};
}

// Averages the area of each target pixel.
DecodedImage shrink(const DecodedImage& in, uint32_t maxSide) {
  const double scale = static_cast<double>(maxSide) / std::max(in.width, in.height);
  const auto scaled = [&](uint32_t side) {
    return std::clamp(static_cast<uint32_t>(std::lround(side * scale)), 1u, maxSide);
  };
  DecodedImage out;
  out.width = scaled(in.width);
  out.height = scaled(in.height);
  out.rgba.resize(size_t{out.width} * out.height * 4);
  const double ratioX = static_cast<double>(in.width) / out.width;
  const double ratioY = static_cast<double>(in.height) / out.height;

  std::vector<Share> columns(in.width);
  for (uint32_t x = 0; x < in.width; ++x) columns[x] = shareOf(x, ratioX, out.width);
  // One pixel more than needed, so that toNext always has a place to go.
  const size_t stride = (size_t{out.width} + 1) * 4;
  std::vector<float> line(stride), sum(stride), nextSum(stride);
  const uint8_t* source = in.rgba.data();
  uint32_t row = 0;
  const auto store = [&] {
    uint8_t* target = out.rgba.data() + size_t{row} * out.width * 4;
    for (size_t i = 0; i < size_t{out.width} * 4; ++i) {
      target[i] = static_cast<uint8_t>(std::min(sum[i] + 0.5f, 255.f));
    }
  };
  for (uint32_t y = 0; y < in.height; ++y) {
    std::ranges::fill(line, 0.f);
    for (uint32_t x = 0; x < in.width; ++x, source += 4) {
      const Share& s = columns[x];
      float* t = line.data() + size_t{s.first} * 4;
      for (int c = 0; c < 4; ++c) {
        t[c] += static_cast<float>(source[c]) * s.toFirst;
        t[c + 4] += static_cast<float>(source[c]) * s.toNext;
      }
    }
    const Share s = shareOf(y, ratioY, out.height);
    if (s.first != row) {
      store();
      row = s.first;
      sum.swap(nextSum);
      std::ranges::fill(nextSum, 0.f);
    }
    for (size_t i = 0; i < stride; ++i) {
      sum[i] += line[i] * s.toFirst;
      nextSum[i] += line[i] * s.toNext;
    }
  }
  store();
  return out;
}

// Turns the image as its EXIF orientation says.
DecodedImage orient(DecodedImage in, int orientation) {
  if (orientation <= 1 || orientation > 8) return in;
  const bool swapAxes = orientation >= 5;
  // Which corner of the source becomes the top left.
  const bool right = orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8;
  const bool bottom = orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7;
  DecodedImage out;
  out.width = swapAxes ? in.height : in.width;
  out.height = swapAxes ? in.width : in.height;
  out.rgba.resize(in.rgba.size());
  const auto w = static_cast<ptrdiff_t>(in.width), h = static_cast<ptrdiff_t>(in.height);
  const ptrdiff_t alongX = right ? -1 : 1, alongY = bottom ? -w : w;
  const ptrdiff_t stepX = swapAxes ? alongY : alongX, stepY = swapAxes ? alongX : alongY;
  const ptrdiff_t origin = (right ? w - 1 : 0) + (bottom ? (h - 1) * w : 0);
  // In tiles, because walking down whole columns misses the cache every time.
  constexpr uint32_t kTile = 32;
  for (uint32_t ty = 0; ty < out.height; ty += kTile) {
    for (uint32_t tx = 0; tx < out.width; tx += kTile) {
      for (uint32_t y = ty; y < std::min(ty + kTile, out.height); ++y) {
        for (uint32_t x = tx; x < std::min(tx + kTile, out.width); ++x) {
          const ptrdiff_t from = origin + x * stepX + y * stepY;
          std::memcpy(out.rgba.data() + (size_t{y} * out.width + x) * 4,
                      in.rgba.data() + from * 4, 4);
        }
      }
    }
  }
  return out;
}

// Of formats that have just one frame.
class Single final : public ImageReader {
 public:
  using Decode = std::function<std::optional<DecodedImage>(int& orientation)>;
  explicit Single(Decode decode) : decode_(std::move(decode)) {}
  std::optional<ImageFrame> next() override {
    auto image = decode_(orientation);
    if (!image) return std::nullopt;
    return ImageFrame{std::move(*image)};
  }

 private:
  const Decode decode_;
};

// Makes the frames upright, and no larger than they may be.
class Fitted final : public ImageReader {
 public:
  Fitted(std::unique_ptr<ImageReader> source, uint32_t maxSide) : source_(std::move(source)), maxSide_(maxSide) {
    isAnimated = source_->isAnimated;
    plays = source_->plays;
  }
  std::optional<ImageFrame> next() override {
    auto frame = source_->next();
    if (!frame) return std::nullopt;
    DecodedImage& image = frame->image;
    if (std::max(image.width, image.height) > maxSide_) image = shrink(image, maxSide_);
    image = orient(std::move(image), source_->orientation);
    return frame;
  }

 private:
  const std::unique_ptr<ImageReader> source_;
  const uint32_t maxSide_;
};

}  // namespace

std::unique_ptr<ImageReader> openImage(std::span<const uint8_t> file, const ImageLimits& limits) {
  std::unique_ptr<ImageReader> source;
  if (startsWith(file, {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'})) {
    source = std::make_unique<Single>([=](int&) { return decodePng(file, limits); });
  } else if (startsWith(file, {0xFF, 0xD8, 0xFF})) {
    source = std::make_unique<Single>([=](int& orientation) { return decodeJpeg(file, limits, orientation); });
  } else if (startsWith(file, {'G', 'I', 'F', '8'})) {
    source = openGif(file, limits);
  } else if (startsWith(file, {'R', 'I', 'F', 'F'}) && file.size() >= 12 && startsWith(file.subspan(8), {'W', 'E', 'B', 'P'})) {
    source = openWebp(file, limits);
  } else if (file.size() >= 12 && startsWith(file.subspan(4), {'f', 't', 'y', 'p'})) {
    source = openAvif(file, limits);
  }
  if (!source) return nullptr;
  return std::make_unique<Fitted>(std::move(source), limits.maxSide);
}

std::optional<DecodedImage> decodeImage(std::span<const uint8_t> file, const ImageLimits& limits) {
  const auto reader = openImage(file, limits);
  auto frame = reader ? reader->next() : std::nullopt;
  if (!frame) return std::nullopt;
  return std::move(frame->image);
}

}  // namespace twb::decoder
