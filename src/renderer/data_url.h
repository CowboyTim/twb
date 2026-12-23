#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "url/url.h"

namespace twb::renderer {

struct DataUrl {
  std::string mimeType;  // lower case, without parameters
  std::string charset;
  std::vector<uint8_t> bytes;
};

// The content of a data: URL. Returns nullopt for other or malformed ones.
std::optional<DataUrl> parseDataUrl(const url::Url& url);

}  // namespace twb::renderer
