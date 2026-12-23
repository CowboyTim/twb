// Prints the parts of URLs for wpt_test.py.
//
// Input: lines with an URL and optionally a tab and its base, both in hex.
// Output: for each, "failure" or the parts separated by tabs, which cannot
// occur in them.

#include <iostream>
#include <string>

#include "url/url.h"

namespace {

std::string fromHex(std::string_view hex) {
  std::string out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    out += static_cast<char>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16));
  }
  return out;
}

}  // namespace

int main() {
  using twb::url::Url;
  std::string line;
  while (std::getline(std::cin, line)) {
    const size_t tab = line.find('\t');
    std::optional<Url> base, url;
    if (tab != std::string::npos) base = Url::parse(fromHex(line.substr(tab + 1)));
    if (tab == std::string::npos || base) {
      url = Url::parse(fromHex(line.substr(0, tab)), base ? &*base : nullptr);
    }
    if (!url) {
      std::cout << "failure\n";
      continue;
    }
    const auto optional = [](char mark, const std::optional<std::string>& part) {
      return part && !part->empty() ? mark + *part : "";
    };
    std::cout << url->href() << '\t' << url->scheme() << ":\t" << url->username() << '\t'
              << url->password() << '\t' << url->host() << '\t'
              << (url->port() ? std::to_string(*url->port()) : "") << '\t' << url->path() << '\t'
              << optional('?', url->query()) << '\t' << optional('#', url->fragment()) << '\t'
              << url->origin() << '\n';
  }
}
