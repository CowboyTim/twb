#include <webp/decode.h>
#include <webp/demux.h>

#include <algorithm>
#include <cstring>
#include <utility>

#include "decoder/codec.h"

namespace twb::decoder {
namespace {

class StillReader final : public ImageReader {
 public:
  StillReader(std::span<const uint8_t> file, uint32_t width, uint32_t height) : file_(file), width_(width), height_(height) {}

  std::optional<ImageFrame> next() override {
    ImageFrame out;
    out.image = {width_, height_, std::vector<uint8_t>(size_t{width_} * height_ * 4)};
    const std::unique_ptr<WebPIDecoder, decltype(&WebPIDelete)> decoder(
        WebPINewRGB(MODE_rgbA, out.image.rgba.data(), out.image.rgba.size(), static_cast<int>(width_ * 4)), WebPIDelete);
    if (!decoder) return std::nullopt;
    // A file that was cut off still has its upper part.
    if (WebPIAppend(decoder.get(), file_.data(), file_.size()) != VP8_STATUS_OK) {
      int rows = 0;
      if (!WebPIDecGetRGB(decoder.get(), &rows, nullptr, nullptr, nullptr) || rows <= 0) return std::nullopt;
      const size_t known = static_cast<size_t>(rows) * width_ * 4;
      if (known < out.image.rgba.size()) std::memset(out.image.rgba.data() + known, 0, out.image.rgba.size() - known);
    }
    return out;
  }

 private:
  const std::span<const uint8_t> file_;
  const uint32_t width_, height_;
};

class AnimationReader final : public ImageReader {
 public:
  ~AnimationReader() override { WebPAnimDecoderDelete(decoder_); }

  bool open(std::span<const uint8_t> file, const ImageLimits& limits) {
    WebPAnimDecoderOptions options;
    if (!WebPAnimDecoderOptionsInit(&options)) return false;
    options.color_mode = MODE_rgbA;
    options.use_threads = 0;
    const WebPData data{file.data(), file.size()};
    decoder_ = WebPAnimDecoderNew(&data, &options);
    if (!decoder_ || !WebPAnimDecoderGetInfo(decoder_, &info_) || !withinLimits(info_.canvas_width, info_.canvas_height, limits)) return false;
    isAnimated = info_.frame_count > 1;
    plays = info_.loop_count;
    return true;
  }

  std::optional<ImageFrame> next() override {
    if (!WebPAnimDecoderHasMoreFrames(decoder_)) {
      if (index_ == 0) return std::nullopt;
      WebPAnimDecoderReset(decoder_);
      index_ = 0;
      time_ = 0;
    }
    uint8_t* pixels = nullptr;
    int end = 0;
    if (!WebPAnimDecoderGetNext(decoder_, &pixels, &end)) return std::nullopt;
    ImageFrame out;
    out.image = {info_.canvas_width, info_.canvas_height, {pixels, pixels + size_t{info_.canvas_width} * info_.canvas_height * 4}};
    const int duration = end - std::exchange(time_, end);
    out.duration = duration <= 10 ? 100 : static_cast<uint32_t>(duration);
    out.index = index_++;
    return out;
  }

 private:
  WebPAnimDecoder* decoder_ = nullptr;
  WebPAnimInfo info_{};
  uint32_t index_ = 0;
  int time_ = 0;
};

}  // namespace

std::unique_ptr<ImageReader> openWebp(std::span<const uint8_t> file, const ImageLimits& limits) {
  WebPBitstreamFeatures features;
  if (WebPGetFeatures(file.data(), file.size(), &features) != VP8_STATUS_OK || features.width <= 0 || features.height <= 0) return nullptr;
  const auto width = static_cast<uint32_t>(features.width), height = static_cast<uint32_t>(features.height);
  if (!withinLimits(width, height, limits)) return nullptr;
  if (!features.has_animation) return std::make_unique<StillReader>(file, width, height);
  auto reader = std::make_unique<AnimationReader>();
  if (!reader->open(file, limits)) return nullptr;
  return reader;
}

}  // namespace twb::decoder
