#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "ipc/messages.h"
#include "ipc/network_messages.h"

namespace twb::renderer {

// What a page needs from other processes. Results come back through the page's
// on...() methods, never from within these calls.
class PageHost {
 public:
  virtual ~PageHost() = default;

  // Returns the number that the response will carry.
  virtual ipc::FetchId fetch(ipc::FetchKind kind, const std::string& url) = 0;
  virtual void decodeImage(uint32_t request, std::span<const uint8_t> file) = 0;
  virtual void requestFont(ipc::RequestFont request) = 0;
  virtual void followLink(const std::string& url, ipc::LinkTarget target) = 0;
  // The page has moved to a part of itself; see ipc::WentToPart.
  virtual void wentToPart(const std::string& url) = 0;
  virtual void setTitle(const std::string& title) = 0;
  virtual void setCursor(ipc::Cursor cursor) = 0;
  // Leads to one call of Page::paint() soon.
  virtual void scheduleFrame() = 0;
  virtual void runAfter(std::chrono::milliseconds delay, std::function<void()> task) = 0;
};

}  // namespace twb::renderer
