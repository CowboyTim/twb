#pragma once

#include <string>
#include <string_view>

namespace twb::network {

// What a server says in Content-Disposition (RFC 6266).
struct Disposition {
  bool isAttachment = false;  // to be saved, not shown
  std::string fileName;       // UTF-8, but otherwise as given: it may be a path, or nonsense
};
Disposition parseDisposition(std::string_view header);

// Whether a page can be made of a response of this type.
bool isShownAsPage(std::string_view mimeType);

}  // namespace twb::network
