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

using RendererToDecoder = std::variant<DecodeImage>;

// Answers come in the order of the requests.
struct ImageDecoded {
  ImageRequestId request = 0;
  uint32_t width = 0, height = 0;  // both 0 if the file could not be decoded
  SharedBlob rgba;                 // premultiplied, 4 * width * height bytes
  template <typename V> void visit(V& v) { v(request, width, height, rgba); }
};

using DecoderToRenderer = std::variant<ImageDecoded>;

}  // namespace twb::ipc
