// Hostile response headers against the cookies, HSTS and the rules for caching.
// Each line is a header value; its first character says of which header.

#include <cstdint>

#include "base/log.h"
#include "network/cookies.h"
#include "network/disposition.h"
#include "network/hsts.h"
#include "network/http_cache.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  using namespace twb::network;
  constexpr Time kNow = 1'700'000'000;
  std::string_view input(reinterpret_cast<const char*>(data), size);
  CookieJar cookies;
  HstsStore hsts;
  net::ResponseHead head;
  head.status = 200;
  const url::Url page = *url::Url::parse("https://www.example.co.uk/dir/page");
  const url::Url plain = *url::Url::parse("http://www.example.co.uk/dir/page");
  const url::Url other = *url::Url::parse("https://example.org/");
  constexpr const char* kNames[] = {"Cache-Control", "Expires", "Date", "Age", "Vary", "ETag", "Last-Modified", "Pragma"};
  while (!input.empty()) {
    const std::string_view line = input.substr(0, input.find('\n'));
    input.remove_prefix(std::min(line.size() + 1, input.size()));
    if (line.empty()) continue;
    const auto kind = static_cast<uint8_t>(line[0]);
    const std::string_view value = line.substr(1);
    if (kind == 'c' || kind == 'p') {
      cookies.set(kind == 'c' ? page : plain, value, {page.site(), false, true}, kNow);
    } else if (kind == 'x') {
      // Third-party cookies are off, so only partitioned ones may be taken.
      if (cookies.set(other, value, {page.site(), true, false}, kNow)) {
        TWB_CHECK(cookies.header(other, {other.site(), false, true}, kNow).empty());
      }
    } else if (kind == 'd') {
      const Disposition d = parseDisposition(value);
      for (const char c : d.fileName) TWB_CHECK(static_cast<uint8_t>(c) >= 0x20) << d.fileName;
    } else if (kind == 'h') {
      hsts.update(page, value, kNow);
    } else {
      head.headers.push_back({kNames[kind % std::size(kNames)], std::string(value)});
    }
  }
  for (const auto& url : {page, plain, other}) {
    const std::string header = cookies.header(url, {url.site(), false, true}, kNow);
    for (const char c : header) TWB_CHECK((static_cast<uint8_t>(c) >= 0x20 || c == '\t') && c != 0x7F) << header;
  }
  TWB_CHECK(!hsts.mustUpgrade(*url::Url::parse("http://other.co.uk/"), kNow));

  net::Request request;
  request.url = page.href();
  if (isStorable(head)) {
    CacheEntry entry = makeEntry(request, head, kNow - 10, kNow);
    isFresh(entry, kNow);
    matchesVary(entry, request);
    addValidators(entry, request);
    for (const net::Header& h : request.headers) {
      TWB_CHECK(h.value.find_first_of(std::string_view("\r\n\0", 3)) == std::string::npos);
    }
    refresh(entry, head, kNow, kNow + 1);
    isFresh(entry, kNow + 100);
  }
  return 0;
}
