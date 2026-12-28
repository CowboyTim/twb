#pragma once

#include <string>

#include "url/url.h"

namespace twb::renderer {

// As bindings::isSecureContext() says it for a context: https, or a local host. Shared by the document and worker
// rules for the Cache API and the service workers.
inline bool isSecureUrl(const url::Url& url) {
  const std::string host = url.host();
  return url.scheme() == "https" || host == "localhost" || host.ends_with(".localhost") || host == "[::1]" ||
         (host.starts_with("127.") && host.find_first_not_of("0123456789.") == std::string::npos);
}

}  // namespace twb::renderer
