#pragma once

#include <string>

#include "bindings/wrapper.h"

namespace twb::bindings {

class WebSocket final : public EventTarget {
 public:
  enum State : uint32_t { kConnecting, kOpen, kClosing, kClosed };
  using EventTarget::EventTarget;

  std::string url, protocol, binaryType = "blob";
  uint32_t state = kConnecting;
  uint32_t number = 0;    // for the client
  uint64_t buffered = 0;  // bytes that are not on their way yet
  std::string message;    // as much of the next one as is there
};

}  // namespace twb::bindings
