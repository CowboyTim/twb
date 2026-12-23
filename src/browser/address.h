#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "url/url.h"

namespace twb::browser {

// What to do with a line that the user typed as an address.
struct Address {
  enum class Kind {
    Open,         // `url`
    Unsupported,  // no address that TWB can open
  } kind = Kind::Unsupported;
  std::string url;
  // The user did not type "https:", so if that fails, plain http may be offered.
  bool isGuess = false;
};

// `searchPrefix` is what a search engine's URLs start with; the words follow.
// If it is empty, everything is taken as an address.
Address interpretAddress(std::string_view typed, const std::string& searchPrefix);

// Encodes text for use in the query of a URL.
std::string percentEncode(std::string_view text);

// The browser's own pages have URLs such as "twb:history?page=2".
struct InternalUrl {
  std::string page;
  std::map<std::string, std::string> parameters;
  std::string get(const std::string& name) const;
};
std::optional<InternalUrl> parseInternal(const url::Url& url);

}  // namespace twb::browser
