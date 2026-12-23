#include "url/url.h"

#include <cstdint>

#include "base/log.h"

// Up to the first line break is the base, if there is one.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using twb::url::Url;
  std::string_view input(reinterpret_cast<const char*>(data), size);
  std::optional<Url> base;
  if (const size_t end = input.find('\n'); end != std::string_view::npos) {
    base = Url::parse(input.substr(0, end));
    input.remove_prefix(end + 1);
  }
  const auto url = Url::parse(input, base ? &*base : nullptr);
  if (!url) return 0;

  // The network process hands href() to curl, and other processes parse it again.
  const std::string href = url->href();
  for (const char c : href) TWB_CHECK(c >= 0x20 && c < 0x7f) << href;
  const auto again = Url::parse(href);
  TWB_CHECK(again) << href;
  TWB_CHECK(again->href() == href) << href << " became " << again->href();
  TWB_CHECK(again->scheme() == url->scheme() && again->username() == url->username() &&
            again->password() == url->password() && again->hasHost() == url->hasHost() &&
            again->host() == url->host() && again->port() == url->port() &&
            again->path() == url->path() && again->query() == url->query() &&
            again->fragment() == url->fragment())
      << href;
  TWB_CHECK(again->origin() == url->origin() && again->site() == url->site()) << href;
  TWB_CHECK(!url->isHttp() || (!url->host().empty() && url->path().starts_with('/'))) << href;
  return 0;
}
