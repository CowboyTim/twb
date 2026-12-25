#include <avif/avif.h>

#include <algorithm>
#include <cmath>

#include "decoder/codec.h"

namespace twb::decoder {
namespace {

class AvifReader final : public ImageReader {
 public:
  ~AvifReader() override {
    if (decoder_) avifDecoderDestroy(decoder_);
  }

  bool open(std::span<const uint8_t> file, const ImageLimits& limits) {
    decoder_ = avifDecoderCreate();
    if (!decoder_) return false;
    decoder_->maxThreads = 1;  // the sandbox allows no others
    decoder_->ignoreExif = decoder_->ignoreXMP = AVIF_TRUE;
    // What other browsers let pass.
    decoder_->strictFlags &= ~static_cast<avifStrictFlags>(AVIF_STRICT_PIXI_REQUIRED | AVIF_STRICT_CLAP_VALID);
    decoder_->imageSizeLimit = static_cast<uint32_t>(std::min<uint64_t>(limits.maxPixels, AVIF_DEFAULT_IMAGE_SIZE_LIMIT));
    if (avifDecoderSetIOMemory(decoder_, file.data(), file.size()) != AVIF_RESULT_OK || avifDecoderParse(decoder_) != AVIF_RESULT_OK) return false;
    const avifImage& image = *decoder_->image;
    if (!withinLimits(image.width, image.height, limits)) return false;
    isAnimated = decoder_->imageCount > 1;
    plays = decoder_->repetitionCount < 0 ? 0 : static_cast<uint32_t>(decoder_->repetitionCount) + 1;
    orientation = orientationOf(image);
    return true;
  }

  std::optional<ImageFrame> next() override {
    if (decoder_->imageIndex + 1 >= decoder_->imageCount && avifDecoderReset(decoder_) != AVIF_RESULT_OK) return std::nullopt;
    if (avifDecoderNextImage(decoder_) != AVIF_RESULT_OK) return std::nullopt;
    const avifImage& image = *decoder_->image;
    ImageFrame out;
    out.image = {image.width, image.height, std::vector<uint8_t>(size_t{image.width} * image.height * 4)};
    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, &image);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.depth = 8;
    rgb.alphaPremultiplied = AVIF_TRUE;
    rgb.maxThreads = 1;
    rgb.pixels = out.image.rgba.data();
    rgb.rowBytes = image.width * 4;
    if (avifImageYUVToRGB(&image, &rgb) != AVIF_RESULT_OK) return std::nullopt;
    // Rounding may leave colours just above their alpha.
    for (size_t i = 0; i < out.image.rgba.size(); i += 4) {
      uint8_t* const p = &out.image.rgba[i];
      if (p[3] == 255) continue;
      for (size_t j = 0; j < 3; ++j) p[j] = std::min(p[j], p[3]);
    }
    out.index = static_cast<uint32_t>(decoder_->imageIndex);
    const double ms = std::round(decoder_->imageTiming.duration * 1000);
    out.duration = !(ms > 10) ? 100 : static_cast<uint32_t>(std::min(ms, 1e8));
    return out;
  }

 private:
  // The turn and the reflection after it, as EXIF would have it.
  static int orientationOf(const avifImage& image) {
    const unsigned turns = image.transformFlags & AVIF_TRANSFORM_IROT ? image.irot.angle & 3u : 0;  // to the left
    if (!(image.transformFlags & AVIF_TRANSFORM_IMIR)) {
      constexpr int kTurned[] = {1, 8, 3, 6};
      return kTurned[turns];
    }
    constexpr int kUpsideDown[] = {4, 5, 2, 7}, kMirrored[] = {2, 7, 4, 5};
    return (image.imir.axis == 0 ? kUpsideDown : kMirrored)[turns];
  }

  avifDecoder* decoder_ = nullptr;
};

}  // namespace

std::unique_ptr<ImageReader> openAvif(std::span<const uint8_t> file, const ImageLimits& limits) {
  auto reader = std::make_unique<AvifReader>();
  if (!reader->open(file, limits)) return nullptr;
  return reader;
}

}  // namespace twb::decoder
