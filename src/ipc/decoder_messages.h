#pragma once

#include <cstdint>
#include <variant>

#include "ipc/shared_blob.h"

// Every renderer has a decoder process, which runs the third-party image
// libraries. The two do not trust each other.

namespace twb::ipc {

using ImageRequestId = uint32_t;

struct DecodeImage {
  ImageRequestId request = 0;
  SharedBlob file;  // the encoded image, complete
  template <typename V> void visit(V& v) { v(request, file); }
};

// Asks for another frame of an animation: the one after the last, or the first again.
struct NextFrame {
  ImageRequestId request = 0;
  template <typename V> void visit(V& v) { v(request); }
};
// The animation is not needed any more.
struct CloseImage {
  ImageRequestId request = 0;
  template <typename V> void visit(V& v) { v(request); }
};

using RendererToDecoder = std::variant<DecodeImage, NextFrame, CloseImage>;

// One for each DecodeImage and NextFrame, in their order.
struct ImageDecoded {
  ImageRequestId request = 0;
  uint32_t width = 0, height = 0;  // both 0 if the file could not be decoded
  SharedBlob rgba;                 // premultiplied, 4 * width * height bytes
  // Of animations; for others the duration is 0.
  uint32_t frame = 0;
  uint32_t duration = 0;  // milliseconds
  uint32_t plays = 0;     // how often it is shown; 0: again and again
  template <typename V> void visit(V& v) { v(request, width, height, rgba, frame, duration, plays); }
};

using DecoderToRenderer = std::variant<ImageDecoded>;

}  // namespace twb::ipc
