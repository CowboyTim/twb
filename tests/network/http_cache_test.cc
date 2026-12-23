#include "network/http_cache.h"

#include <filesystem>
#include <fstream>

#include "base/log.h"
#include "test.h"

using namespace twb;
using namespace twb::network;

namespace {

constexpr Time kNow = 1'800'000'000;

net::ResponseHead head(std::vector<net::Header> headers, int status = 200) {
  return {status, net::HttpVersion::Http2, std::move(headers)};
}
CacheEntry entry(std::vector<net::Header> headers, int status = 200) {
  return makeEntry({}, head(std::move(headers), status), kNow, kNow);
}
bool freshAfter(Time seconds, std::vector<net::Header> headers) {
  return isFresh(entry(std::move(headers)), kNow + seconds);
}
std::vector<uint8_t> bytes(size_t n, uint8_t value = 'x') { return std::vector<uint8_t>(n, value); }

struct Directory {
  std::string path;
  Directory() {
    char name[] = "/tmp/twb-cache-test-XXXXXX";
    TWB_CHECK(::mkdtemp(name));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
  size_t files() const {
    return static_cast<size_t>(std::distance(std::filesystem::directory_iterator(path), {}));
  }
};

}  // namespace

TEST(what_is_stored) {
  EXPECT(isStorable(head({})));
  EXPECT(isStorable(head({{"Cache-Control", "private, max-age=1"}, {"Vary", "Cookie"}}, 301)));
  EXPECT(!isStorable(head({{"cache-control", "max-age=1"}, {"cache-control", "No-Store"}})));
  EXPECT(!isStorable(head({{"Vary", "Accept, *"}})));
  EXPECT(!isStorable(head({}, 206)));
  EXPECT(!isStorable(head({}, 500)));
  EXPECT(!isStorable(head({{"Content-Length", "99999999999999999999"}})));
}

TEST(freshness) {
  EXPECT(freshAfter(9, {{"Cache-Control", "max-age=10"}}));
  EXPECT(!freshAfter(10, {{"Cache-Control", "max-age=10"}}));
  EXPECT(!freshAfter(5, {{"Cache-Control", "max-age=10"}, {"Age", "5"}}));
  EXPECT(!freshAfter(0, {{"Cache-Control", "max-age=10, no-cache"}}));
  EXPECT(!freshAfter(0, {{"Cache-Control", "max-age=nonsense"}}));
  EXPECT(freshAfter(0, {{"Cache-Control", "x=\"a, no-cache\", max-age=10"}}));
  EXPECT(!freshAfter(-1, {{"Cache-Control", "max-age=10"}}));  // the clock went back
  EXPECT(!freshAfter(0, {{"Expires", "0"}}));
  EXPECT(!freshAfter(0, {}));
  // kNow is Fri, 15 Jan 2027 08:00:00 GMT.
  const net::Header date{"Date", "Fri, 15 Jan 2027 08:00:00 GMT"};
  EXPECT(freshAfter(59, {date, {"Expires", "Fri, 15 Jan 2027 08:01:00 GMT"}}));
  EXPECT(!freshAfter(60, {date, {"Expires", "Fri, 15 Jan 2027 08:01:00 GMT"}}));
  EXPECT(freshAfter(359, {date, {"Last-Modified", "Fri, 15 Jan 2027 07:00:00 GMT"}}));
  EXPECT(!freshAfter(360, {date, {"Last-Modified", "Fri, 15 Jan 2027 07:00:00 GMT"}}));
}

TEST(vary) {
  net::Request en, nl;
  en.headers = {{"Accept-Language", "en"}};
  nl.headers = {{"Accept-Language", "nl"}};
  const CacheEntry e = makeEntry(en, head({{"Vary", "accept-language, Cookie"}}), kNow, kNow);
  EXPECT(matchesVary(e, en));
  EXPECT(!matchesVary(e, nl));
  en.headers.push_back({"Cookie", "a=1"});
  EXPECT(!matchesVary(e, en));
}

TEST(validation) {
  CacheEntry e = entry({{"ETag", "\"a\""}, {"X", "old"}, {"Y", "old"}, {"Set-Cookie", "a=1"}});
  net::Request r;
  EXPECT(addValidators(e, r));
  EXPECT_EQ(r.headers.size(), 1u);
  EXPECT_EQ(r.headers[0].name, "If-None-Match");
  EXPECT(!addValidators(entry({}), r));
  refresh(e, head({{"x", "new"}, {"Cache-Control", "max-age=10"}, {"Set-Cookie", "b=1"}}, 304), kNow + 50, kNow + 50);
  EXPECT(isFresh(e, kNow + 55));
  EXPECT_EQ(e.status, 200);
  EXPECT_EQ(e.headers.size(), 4u);  // ETag, Y, x, Cache-Control
}

TEST(drops_the_least_used) {
  for (const bool onDisk : {false, true}) {
    const Directory d;
    HttpCache c(onDisk ? d.path : "", 100'000);
    for (int i = 0; i < 9; ++i) c.store(std::to_string(i), entry({}), bytes(10'000));
    c.touch("0", kNow + 1);
    c.store("new", entry({}), bytes(10'000));
    EXPECT(c.find("0") && c.find("new") && !c.find("1"));
    EXPECT(c.totalBytes() <= 100'000);
    EXPECT_EQ(c.body("0")->size(), 10'000u);
    c.store("0", entry({}), bytes(5, 'y'));
    EXPECT(*c.body("0") == bytes(5, 'y'));
    c.store("0", entry({}), bytes(HttpCache::kMaxBody + 1));
    EXPECT(!c.find("0"));
    c.clear();
    EXPECT_EQ(c.totalBytes(), 0u);
    if (onDisk) EXPECT_EQ(d.files(), 1u);  // the index
  }
}

TEST(survives_restarts_and_damage) {
  const Directory d;
  {
    HttpCache c(d.path, 1'000'000);
    c.store("a", entry({{"X", "1"}}), bytes(100, 'a'));
    c.store("b", entry({}), bytes(100, 'b'));
    c.store("c", entry({}), bytes(100, 'c'));
    c.store("empty", entry({}), {});
  }
  std::ofstream(d.path + "/body-2") << std::string(100, 'X');
  std::filesystem::remove(d.path + "/body-3");
  std::ofstream(d.path + "/body-77") << "left over";
  HttpCache c(d.path, 1'000'000);
  EXPECT(!std::filesystem::exists(d.path + "/body-77"));
  EXPECT_EQ(c.find("a")->headers[0].value, "1");
  EXPECT(*c.body("a") == bytes(100, 'a'));
  EXPECT(c.body("empty") && c.body("empty")->empty());
  EXPECT(!c.body("b") && !c.find("b"));
  EXPECT(!c.body("c"));
  c.store("d", entry({}), bytes(100, 'd'));
  EXPECT(*c.body("a") == bytes(100, 'a'));
}

TEST(validators_cannot_add_lines_to_a_request) {
  CacheEntry e;
  e.headers = {{"ETag", "\"a\rX-Evil: 1\""}, {"Last-Modified", std::string("a\0b", 3)}};
  net::Request request;
  EXPECT(!addValidators(e, request));
  EXPECT(request.headers.empty());
}
