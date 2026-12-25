#include <gif_lib.h>

#include <algorithm>
#include <cstring>
#include <utility>

#include "decoder/codec.h"

namespace twb::decoder {
namespace {

struct Input {
  std::span<const uint8_t> file;
  size_t at = 0;
};

int readInput(GifFileType* gif, GifByteType* to, int count) {
  Input& in = *static_cast<Input*>(gif->UserData);
  const size_t n = std::min(static_cast<size_t>(std::max(count, 0)), in.file.size() - in.at);
  std::memcpy(to, in.file.data() + in.at, n);
  in.at += n;
  return static_cast<int>(n);
}

// Frames are parts that are drawn over what is there already.
class GifReader final : public ImageReader {
 public:
  explicit GifReader(std::span<const uint8_t> file) { in_.file = file; }
  ~GifReader() override { close(); }

  // Looks at the whole file, up to the second frame at least.
  bool open(const ImageLimits& limits) {
    if (!restart()) return false;
    uint32_t frames = 0;
    bool isEnd = false;
    while (!isEnd && frames < 2) {
      GifRecordType type;
      if (DGifGetRecordType(gif_, &type) != GIF_OK) break;
      if (type == IMAGE_DESC_RECORD_TYPE) {
        if (DGifGetImageDesc(gif_) != GIF_OK) break;
        const GifImageDesc& d = gif_->Image;
        if (d.Left < 0 || d.Top < 0 || d.Width <= 0 || d.Height <= 0) break;
        if (frames++ == 0) {
          // Some files are wrong about how large they are.
          width_ = static_cast<uint32_t>(std::max(gif_->SWidth, d.Left + d.Width));
          height_ = static_cast<uint32_t>(std::max(gif_->SHeight, d.Top + d.Height));
        }
        int size = 0;
        GifByteType* block = nullptr;
        if (DGifGetCode(gif_, &size, &block) != GIF_OK) break;
        while (block && DGifGetCodeNext(gif_, &block) == GIF_OK) {
        }
        if (block) break;
      } else if (type == EXTENSION_RECORD_TYPE) {
        if (!readExtension()) break;
      } else if (type == TERMINATE_RECORD_TYPE) {
        isEnd = true;
      }
    }
    if (frames == 0 || !withinLimits(width_, height_, limits)) return false;
    isAnimated = frames > 1;
    return restart();
  }

  std::optional<ImageFrame> next() override {
    if (!gif_ && !restart()) return std::nullopt;
    clean();
    while (true) {
      GifRecordType type;
      if (DGifGetRecordType(gif_, &type) != GIF_OK || type == TERMINATE_RECORD_TYPE) {
        if (index_ == 0 || !restart()) return std::nullopt;  // there is not a single one
        continue;
      }
      if (type == EXTENSION_RECORD_TYPE) {
        if (!readExtension()) {
          if (index_ == 0 || !restart()) return std::nullopt;
        }
        continue;
      }
      if (type != IMAGE_DESC_RECORD_TYPE) continue;
      const bool isWhole = readFrame();
      if (rows_ == 0 && index_ == 0) return std::nullopt;
      if (!isWhole && index_ > 0) {
        // The rest is missing.
        if (!restart()) return std::nullopt;
        continue;
      }
      ImageFrame out;
      out.image = {width_, height_, canvas_};
      out.index = index_++;
      // As other browsers do it: those that say nothing mean the usual speed.
      out.duration = control_.DelayTime <= 1 ? 100 : static_cast<uint32_t>(control_.DelayTime) * 10;
      return out;
    }
  }

 private:
  void close() {
    if (gif_) DGifCloseFile(std::exchange(gif_, nullptr), nullptr);
  }

  bool restart() {
    close();
    in_.at = 0;
    gif_ = DGifOpen(&in_, readInput, nullptr);
    index_ = 0;
    last_ = {};
    lastDisposal_ = DISPOSAL_UNSPECIFIED;
    control_ = kNoControl;
    canvas_.assign(size_t{width_} * height_ * 4, 0);
    return gif_ != nullptr;
  }

  bool readExtension() {
    int code = 0;
    GifByteType* block = nullptr;
    if (DGifGetExtension(gif_, &code, &block) != GIF_OK) return false;
    bool isLoop = false;
    for (bool isFirst = true; block; isFirst = false) {
      const size_t size = block[0];
      if (code == GRAPHICS_EXT_FUNC_CODE && isFirst) {
        DGifExtensionToGCB(size, block + 1, &control_);
      } else if (code == APPLICATION_EXT_FUNC_CODE && isFirst) {
        isLoop = size == 11 && (std::memcmp(block + 1, "NETSCAPE2.0", 11) == 0 || std::memcmp(block + 1, "ANIMEXTS1.0", 11) == 0);
      } else if (isLoop && size >= 3 && block[1] == 1) {
        const uint32_t times = block[2] | uint32_t{block[3]} << 8;
        plays = times == 0 ? 0 : times + 1;
      }
      if (DGifGetExtensionNext(gif_, &block) != GIF_OK) return false;
    }
    return true;
  }

  // Does what the frame before said should happen to it now.
  void clean() {
    if (lastDisposal_ == DISPOSE_PREVIOUS && !before_.empty()) {
      canvas_.swap(before_);
    } else if (lastDisposal_ == DISPOSE_BACKGROUND) {
      for (uint32_t y = last_.y; y < last_.y + last_.h; ++y) std::memset(at(last_.x, y), 0, size_t{last_.w} * 4);
    }
    lastDisposal_ = DISPOSAL_UNSPECIFIED;
    before_.clear();
  }

  uint8_t* at(uint32_t x, uint32_t y) { return canvas_.data() + (size_t{y} * width_ + x) * 4; }

  // False if some of it is missing.
  bool readFrame() {
    if (DGifGetImageDesc(gif_) != GIF_OK) return false;
    const GifImageDesc& d = gif_->Image;
    if (d.Left < 0 || d.Top < 0 || d.Width <= 0 || d.Height <= 0) return false;
    const ColorMapObject* const colors = d.ColorMap ? d.ColorMap : gif_->SColorMap;
    const auto left = std::min(static_cast<uint32_t>(d.Left), width_), top = std::min(static_cast<uint32_t>(d.Top), height_);
    const uint32_t w = std::min(static_cast<uint32_t>(d.Width), width_ - left), h = std::min(static_cast<uint32_t>(d.Height), height_ - top);
    if (control_.DisposalMode == DISPOSE_PREVIOUS) before_ = canvas_;
    last_ = {left, top, w, h};
    lastDisposal_ = control_.DisposalMode;
    line_.resize(static_cast<size_t>(d.Width));

    struct Pass {
      uint32_t from, step;
    };
    static constexpr Pass kPasses[] = {{0, 8}, {4, 8}, {2, 4}, {1, 2}}, kOnce[] = {{0, 1}};
    const std::span<const Pass> passes = d.Interlace ? std::span<const Pass>(kPasses) : std::span<const Pass>(kOnce);
    rows_ = 0;
    for (const auto& pass : passes) {
      for (uint32_t y = pass.from; y < static_cast<uint32_t>(d.Height); y += pass.step) {
        if (DGifGetLine(gif_, line_.data(), d.Width) != GIF_OK) return false;
        ++rows_;
        if (y >= h || !colors) continue;
        uint8_t* to = at(left, top + y);
        for (uint32_t x = 0; x < w; ++x, to += 4) {
          const int i = line_[x];
          if (i == control_.TransparentColor || i >= colors->ColorCount) continue;
          const GifColorType& c = colors->Colors[i];
          to[0] = c.Red;
          to[1] = c.Green;
          to[2] = c.Blue;
          to[3] = 255;
        }
      }
    }
    return true;
  }

  static constexpr GraphicsControlBlock kNoControl{DISPOSAL_UNSPECIFIED, false, 0, NO_TRANSPARENT_COLOR};
  struct Area {
    uint32_t x = 0, y = 0, w = 0, h = 0;
  };
  Input in_;
  GifFileType* gif_ = nullptr;
  uint32_t width_ = 0, height_ = 0, index_ = 0, rows_ = 0;
  std::vector<uint8_t> canvas_, before_, line_;
  GraphicsControlBlock control_ = kNoControl;
  Area last_;
  int lastDisposal_ = DISPOSAL_UNSPECIFIED;
};

}  // namespace

std::unique_ptr<ImageReader> openGif(std::span<const uint8_t> file, const ImageLimits& limits) {
  auto reader = std::make_unique<GifReader>(file);
  if (!reader->open(limits)) return nullptr;
  return reader;
}

}  // namespace twb::decoder
