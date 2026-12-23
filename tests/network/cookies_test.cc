#include "network/cookies.h"

#include <filesystem>
#include <fstream>

#include "base/log.h"
#include "network/hsts.h"
#include "storage/file.h"
#include "test.h"

using namespace twb;
using namespace twb::network;

namespace {

constexpr Time kNow = 1'800'000'000;

url::Url at(std::string_view s) { return *url::Url::parse(s); }

// Requests that a page of the same site makes.
CookieContext own(const url::Url& u) { return {u.site(), false, false}; }
CookieContext embedded(std::string_view page) { return {at(page).site(), true, false}; }

struct Jar : CookieJar {
  using CookieJar::CookieJar;
  bool put(std::string_view url, std::string_view header, Time now = kNow) {
    return set(at(url), header, own(at(url)), now);
  }
  std::string get(std::string_view url, Time now = kNow) { return header(at(url), own(at(url)), now); }
};

struct TemporaryFile {
  std::string directory, path;
  TemporaryFile() {
    char name[] = "/tmp/twb-cookies-test-XXXXXX";
    TWB_CHECK(::mkdtemp(name));
    directory = name;
    path = directory + "/file";
  }
  ~TemporaryFile() { std::filesystem::remove_all(directory); }
};

}  // namespace

TEST(dates) {
  constexpr Time kExpected = 784111777;
  for (const std::string_view s : {"Sun, 06 Nov 1994 08:49:37 GMT", "Sunday, 06-Nov-94 08:49:37 GMT",
                                   "Sun Nov  6 08:49:37 1994", "6 november 1994 8:49:37"}) {
    EXPECT_EQ(parseHttpDate(s).value_or(-1), kExpected);
  }
  for (const std::string_view s : {"", "0", "-1", "Sun, 31 Feb 2020 00:00:00 GMT", "1 Jan 2020",
                                   "1 Jan 2020 25:00:00", "1 Jan 1500 00:00:00", "1 Foo 2020 00:00:00"}) {
    EXPECT(!parseHttpDate(s));
  }
}

TEST(basic_matching) {
  Jar j;
  EXPECT(j.put("https://www.example.com/a/b", "host=1"));
  EXPECT(j.put("https://www.example.com/a/b", "all=2; Domain=.example.com; Path=/"));
  EXPECT_EQ(j.get("https://www.example.com/a/x"), "host=1; all=2");  // longer paths first
  EXPECT_EQ(j.get("https://www.example.com/a"), "host=1; all=2");
  EXPECT_EQ(j.get("https://www.example.com/ab"), "all=2");
  EXPECT_EQ(j.get("https://other.example.com/a/x"), "all=2");
  EXPECT_EQ(j.get("https://example.com.evil.com/"), "");
  EXPECT_EQ(j.get("https://notexample.com/"), "");
}

TEST(domains_that_are_refused) {
  Jar j;
  EXPECT(!j.put("https://www.example.com/", "a=1; Domain=com"));
  EXPECT(!j.put("https://www.example.co.uk/", "a=1; Domain=co.uk"));
  EXPECT(!j.put("https://www.example.com/", "a=1; Domain=other.com"));
  EXPECT(!j.put("https://example.com/", "a=1; Domain=www.example.com"));
  EXPECT(!j.put("https://1.2.3.4/", "a=1; Domain=3.4"));
  EXPECT(j.put("https://github.io/", "a=1; Domain=github.io"));  // for that host alone
  EXPECT_EQ(j.get("https://someone.github.io/"), "");
  EXPECT_EQ(j.get("https://github.io/"), "a=1");
}

TEST(expiry) {
  Jar j;
  j.put("https://a.com/", "x=1; Max-Age=100");
  j.put("https://a.com/", "y=1; Expires=Fri, 15 Jan 2100 08:00:00 GMT");
  j.put("https://a.com/", "z=1; Expires=nonsense");
  EXPECT_EQ(j.get("https://a.com/"), "x=1; y=1; z=1");
  EXPECT_EQ(j.get("https://a.com/", kNow + 100), "y=1; z=1");
  EXPECT_EQ(j.get("https://a.com/", kNow + 401 * 86400), "z=1");  // 400 days at most
  j.put("https://a.com/", "z=; Max-Age=0");
  EXPECT_EQ(j.size(), 0u);
  j.put("https://a.com/", "n=1; Max-Age=-99999999999999999999");
  EXPECT_EQ(j.size(), 0u);
  j.put("https://a.com/", "n=1; Max-Age=99999999999999999999");
  EXPECT_EQ(j.size(), 1u);
}

TEST(secure_and_prefixes) {
  Jar j;
  EXPECT(!j.put("http://a.com/", "s=1; Secure"));
  EXPECT(j.put("https://a.com/", "s=1; Secure"));
  EXPECT_EQ(j.get("http://a.com/"), "");
  EXPECT(!j.put("http://a.com/", "s=2"));  // it would hide the secure one
  EXPECT(j.put("http://localhost/", "s=1; Secure"));
  EXPECT(!j.put("https://a.com/", "__Secure-x=1"));
  EXPECT(!j.put("https://a.com/", "__host-x=1; Secure; Path=/; Domain=a.com"));
  EXPECT(!j.put("https://a.com/", "__Host-x=1; Secure"));
  EXPECT(j.put("https://a.com/", "__Host-x=1; Secure; Path=/"));
  EXPECT(!j.put("https://a.com/", "=__Host-x=2; Secure"));
  EXPECT(!j.put("https://a.com/", "x=1; SameSite=None"));
}

TEST(odd_syntax) {
  Jar j;
  EXPECT(j.put("https://a.com/", "novalue"));
  EXPECT(j.put("https://a.com/", " spaced = a b ;;; Path"));
  EXPECT(j.put("https://a.com/", "eq=a=b"));
  EXPECT_EQ(j.get("https://a.com/"), "novalue; spaced=a b; eq=a=b");
  EXPECT(!j.put("https://a.com/", ""));
  EXPECT(!j.put("https://a.com/", "="));
  EXPECT(!j.put("https://a.com/", "a=1\n2"));
  EXPECT(!j.put("https://a.com/", "a=" + std::string(4096, 'x')));
}

TEST(replacing_keeps_the_order) {
  Jar j;
  j.put("https://a.com/", "a=1");
  j.put("https://a.com/", "b=1", kNow + 1);
  j.put("https://a.com/", "a=2", kNow + 2);
  EXPECT_EQ(j.get("https://a.com/"), "a=2; b=1");
  EXPECT_EQ(j.size(), 2u);
}

TEST(same_site) {
  Jar j;
  const auto u = at("https://a.com/");
  j.put("https://a.com/", "strict=1; SameSite=Strict");
  j.put("https://a.com/", "lax=1");
  j.put("https://a.com/", "none=1; SameSite=None; Secure");
  j.setThirdPartyAllowed(true);
  EXPECT_EQ(j.header(u, embedded("https://b.com/"), kNow), "none=1");
  EXPECT_EQ(j.header(u, {u.site(), true, true}, kNow), "lax=1; none=1");
  EXPECT_EQ(j.header(u, {u.site(), false, true}, kNow), "strict=1; lax=1; none=1");
  EXPECT(!j.set(u, "x=1", embedded("https://b.com/"), kNow));
  EXPECT(j.set(u, "x=1; SameSite=Strict", {u.site(), true, true}, kNow));
}

TEST(third_parties_get_partitioned_cookies_only) {
  Jar j;
  const auto u = at("https://widget.com/");
  j.put("https://widget.com/", "own=1; SameSite=None; Secure");
  EXPECT_EQ(j.header(u, embedded("https://a.com/"), kNow), "");
  EXPECT(!j.set(u, "x=1; SameSite=None; Secure", embedded("https://a.com/"), kNow));
  EXPECT(j.set(u, "p=1; SameSite=None; Secure; Partitioned", embedded("https://a.com/"), kNow));
  EXPECT_EQ(j.header(u, embedded("https://a.com/"), kNow), "p=1");
  EXPECT_EQ(j.header(u, embedded("https://b.com/"), kNow), "");
  EXPECT_EQ(j.get("https://widget.com/"), "own=1");
}

TEST(limits) {
  Jar j;
  for (int i = 0; i < 1000; ++i) j.put("https://a.com/", "c" + std::to_string(i) + "=1", kNow + i);
  EXPECT(j.size() <= 180);
  EXPECT(j.get("https://a.com/", kNow + 1000).ends_with("c999=1"));
  for (int i = 0; i < 10000; ++i) j.put("https://a" + std::to_string(i) + ".com/", "c=1", kNow + 2000 + i);
  EXPECT(j.size() <= 5000);
  EXPECT_EQ(j.get("https://a9999.com/"), "c=1");
}

TEST(cookies_on_disk) {
  const TemporaryFile f;
  const Time now = currentTime();
  {
    Jar j(f.path);
    j.put("https://www.a.com/x/", "kept=1; Max-Age=1000; Domain=a.com; HttpOnly", now);
    j.put("https://www.a.com/x/", "session=1", now);
    j.put("https://www.a.com/x/", "gone=1; Max-Age=1000", now);
    j.put("https://www.a.com/x/", "gone=1", now);  // now for the session only
    j.put("https://www.a.com/x/", "old=1; Max-Age=1", now - 100);
  }
  Jar j(f.path);
  EXPECT_EQ(j.size(), 1u);
  EXPECT_EQ(j.get("https://b.a.com/x/y", now), "kept=1");
  EXPECT(storage::readFile(f.path)->find("session") == std::string::npos);
  j.clear();
  EXPECT(storage::readFile(f.path)->find("kept") == std::string::npos);
  EXPECT_EQ(Jar(f.path).size(), 0u);
}

TEST(hsts) {
  const TemporaryFile f;
  const Time now = currentTime();
  {
    HstsStore s(f.path);
    s.update(at("https://a.com/"), "max-age=\"1000\"; includeSubDomains; preload", now);
    s.update(at("https://b.com/"), "max-age=1000", now);
    s.update(at("http://c.com/"), "max-age=1000", now);
    s.update(at("https://d.com/"), "includeSubDomains", now);
    s.update(at("https://1.2.3.4/"), "max-age=1000", now);
    s.update(at("https://e.com/"), "max-age=1000", now);
    s.update(at("https://e.com/"), "max-age=0", now);
    s.update(at("https://f.com/"), "max-age=1000; max-age=1", now);
  }
  HstsStore s(f.path);
  for (const std::string_view yes : {"http://a.com/", "http://x.y.a.com/", "http://b.com:81/"}) {
    EXPECT(s.mustUpgrade(at(yes), now));
  }
  for (const std::string_view no : {"https://a.com/", "http://ba.com/", "http://x.b.com/", "http://c.com/",
                                    "http://d.com/", "http://1.2.3.4/", "http://e.com/", "http://f.com/"}) {
    EXPECT(!s.mustUpgrade(at(no), now));
  }
  EXPECT(!s.mustUpgrade(at("http://a.com/"), now + 1000));
  s.clear();
  EXPECT(!s.mustUpgrade(at("http://a.com/"), now));
}
