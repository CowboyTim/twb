#include "url/url.h"

#include "test.h"

using twb::url::registrableDomain;
using twb::url::Url;

namespace {

std::string href(std::string_view input) {
  const auto url = Url::parse(input);
  return url ? url->href() : "invalid";
}
std::string site(std::string_view input) {
  const auto url = Url::parse(input);
  return url ? url->site() : "invalid";
}
// Host names in the vectors are written as a user would.
std::string registrable(std::string_view host) {
  const auto url = Url::parse("http://" + std::string(host));
  return url ? registrableDomain(url->host()) : "";
}

}  // namespace

TEST(parts) {
  const auto url = Url::parse("HTTPS://u:p@Example.COM:8443/a/%2e%2E/b?q#f");
  EXPECT(url.has_value());
  EXPECT_EQ(url->scheme(), "https");
  EXPECT_EQ(url->username(), "u");
  EXPECT_EQ(url->password(), "p");
  EXPECT_EQ(url->host(), "example.com");
  EXPECT_EQ(url->effectivePort(), 8443);
  EXPECT_EQ(url->path(), "/b");
  EXPECT_EQ(url->query().value_or(""), "q");
  EXPECT_EQ(url->fragment().value_or(""), "f");
  EXPECT_EQ(url->href(false), "https://u:p@example.com:8443/b?q");
  EXPECT_EQ(url->origin(), "https://example.com:8443");
  EXPECT(url->isHttp());
}

TEST(ports) {
  EXPECT(!Url::parse("http://a:80/")->port());
  EXPECT_EQ(Url::parse("http://a:80/")->effectivePort(), 80);
  EXPECT_EQ(Url::parse("wss://a/")->effectivePort(), 443);
  EXPECT_EQ(Url::parse("mailto:a")->effectivePort(), 0);
}

TEST(relative_to_a_base) {
  const auto base = Url::parse("https://a.com/x/y?q#f");
  EXPECT_EQ(Url::parse("../z", &*base)->href(), "https://a.com/z");
  EXPECT_EQ(Url::parse("//b.com", &*base)->href(), "https://b.com/");
  EXPECT_EQ(Url::parse("", &*base)->href(), "https://a.com/x/y?q");
  EXPECT(!Url::parse("../z"));
}

TEST(invalid_utf8_becomes_replacement_characters) {
  EXPECT_EQ(href("http://a/\xff"), "http://a/%EF%BF%BD");
  EXPECT_EQ(href("http://a/\xe2\x82"), "http://a/%EF%BF%BD");
  EXPECT_EQ(href("http://a/\xed\xa0\x80"), "http://a/%EF%BF%BD%EF%BF%BD%EF%BF%BD");
  EXPECT_EQ(href("http://\xff/"), "invalid");
}

TEST(embedded_nul) {
  EXPECT_EQ(href(std::string_view("http://a/\0b", 11)), "http://a/%00b");
  EXPECT_EQ(href(std::string_view("http://a\0b/", 11)), "invalid");
}

TEST(sites) {
  EXPECT_EQ(site("https://www.example.co.uk/"), "https://example.co.uk");
  EXPECT_EQ(site("https://a.example.com:8080/"), "https://example.com");
  EXPECT_EQ(site("http://example.com/"), "http://example.com");
  EXPECT_EQ(site("https://alice.github.io/"), "https://alice.github.io");
  EXPECT_EQ(site("https://github.io/"), "https://github.io");
  EXPECT_EQ(site("http://127.0.0.1:8080/"), "http://127.0.0.1");
  EXPECT_EQ(site("http://[::1]/"), "http://[::1]");
  EXPECT_EQ(site("http://localhost/"), "http://localhost");
  EXPECT_EQ(site("blob:https://a.example.com/id"), "https://example.com");
  EXPECT_EQ(site("file:///etc/passwd"), "null");
  EXPECT_EQ(site("data:,x"), "null");
}

TEST(registrable_domain_of_unusual_hosts) {
  EXPECT_EQ(registrableDomain("a.example.com."), "example.com.");
  EXPECT_EQ(registrableDomain("com."), "");
  EXPECT_EQ(registrableDomain(""), "");
  EXPECT_EQ(registrableDomain("."), "");
  EXPECT_EQ(registrableDomain("a..com"), "");
  EXPECT_EQ(registrableDomain("1.2.3.4"), "");
  EXPECT_EQ(registrableDomain("[::1]"), "");
}

// From https://github.com/publicsuffix/list/blob/main/tests/test_psl.txt, which
// is in the public domain.
TEST(public_suffix_list_vectors) {
  EXPECT_EQ(registrable("COM"), "");
  EXPECT_EQ(registrable("example.COM"), "example.com");
  EXPECT_EQ(registrable("WwW.example.COM"), "example.com");
  EXPECT_EQ(registrable(".com"), "");
  EXPECT_EQ(registrable(".example"), "");
  EXPECT_EQ(registrable(".example.com"), "");
  EXPECT_EQ(registrable(".example.example"), "");
  EXPECT_EQ(registrable("example"), "");
  EXPECT_EQ(registrable("example.example"), "example.example");
  EXPECT_EQ(registrable("b.example.example"), "example.example");
  EXPECT_EQ(registrable("a.b.example.example"), "example.example");
  EXPECT_EQ(registrable("biz"), "");
  EXPECT_EQ(registrable("domain.biz"), "domain.biz");
  EXPECT_EQ(registrable("b.domain.biz"), "domain.biz");
  EXPECT_EQ(registrable("a.b.domain.biz"), "domain.biz");
  EXPECT_EQ(registrable("com"), "");
  EXPECT_EQ(registrable("example.com"), "example.com");
  EXPECT_EQ(registrable("b.example.com"), "example.com");
  EXPECT_EQ(registrable("a.b.example.com"), "example.com");
  EXPECT_EQ(registrable("uk.com"), "");
  EXPECT_EQ(registrable("example.uk.com"), "example.uk.com");
  EXPECT_EQ(registrable("b.example.uk.com"), "example.uk.com");
  EXPECT_EQ(registrable("a.b.example.uk.com"), "example.uk.com");
  EXPECT_EQ(registrable("test.ac"), "test.ac");
  EXPECT_EQ(registrable("mm"), "");
  EXPECT_EQ(registrable("c.mm"), "");
  EXPECT_EQ(registrable("b.c.mm"), "b.c.mm");
  EXPECT_EQ(registrable("a.b.c.mm"), "b.c.mm");
  EXPECT_EQ(registrable("jp"), "");
  EXPECT_EQ(registrable("test.jp"), "test.jp");
  EXPECT_EQ(registrable("www.test.jp"), "test.jp");
  EXPECT_EQ(registrable("ac.jp"), "");
  EXPECT_EQ(registrable("test.ac.jp"), "test.ac.jp");
  EXPECT_EQ(registrable("www.test.ac.jp"), "test.ac.jp");
  EXPECT_EQ(registrable("kyoto.jp"), "");
  EXPECT_EQ(registrable("test.kyoto.jp"), "test.kyoto.jp");
  EXPECT_EQ(registrable("ide.kyoto.jp"), "");
  EXPECT_EQ(registrable("b.ide.kyoto.jp"), "b.ide.kyoto.jp");
  EXPECT_EQ(registrable("a.b.ide.kyoto.jp"), "b.ide.kyoto.jp");
  EXPECT_EQ(registrable("c.kobe.jp"), "");
  EXPECT_EQ(registrable("b.c.kobe.jp"), "b.c.kobe.jp");
  EXPECT_EQ(registrable("a.b.c.kobe.jp"), "b.c.kobe.jp");
  EXPECT_EQ(registrable("city.kobe.jp"), "city.kobe.jp");
  EXPECT_EQ(registrable("www.city.kobe.jp"), "city.kobe.jp");
  EXPECT_EQ(registrable("ck"), "");
  EXPECT_EQ(registrable("test.ck"), "");
  EXPECT_EQ(registrable("b.test.ck"), "b.test.ck");
  EXPECT_EQ(registrable("a.b.test.ck"), "b.test.ck");
  EXPECT_EQ(registrable("www.ck"), "www.ck");
  EXPECT_EQ(registrable("www.www.ck"), "www.ck");
  EXPECT_EQ(registrable("us"), "");
  EXPECT_EQ(registrable("test.us"), "test.us");
  EXPECT_EQ(registrable("www.test.us"), "test.us");
  EXPECT_EQ(registrable("ak.us"), "");
  EXPECT_EQ(registrable("test.ak.us"), "test.ak.us");
  EXPECT_EQ(registrable("www.test.ak.us"), "test.ak.us");
  EXPECT_EQ(registrable("k12.ak.us"), "");
  EXPECT_EQ(registrable("test.k12.ak.us"), "test.k12.ak.us");
  EXPECT_EQ(registrable("www.test.k12.ak.us"), "test.k12.ak.us");
  EXPECT_EQ(registrable("食狮.com.cn"), "xn--85x722f.com.cn");
  EXPECT_EQ(registrable("食狮.公司.cn"), "xn--85x722f.xn--55qx5d.cn");
  EXPECT_EQ(registrable("www.食狮.公司.cn"), "xn--85x722f.xn--55qx5d.cn");
  EXPECT_EQ(registrable("shishi.公司.cn"), "shishi.xn--55qx5d.cn");
  EXPECT_EQ(registrable("公司.cn"), "");
  EXPECT_EQ(registrable("食狮.中国"), "xn--85x722f.xn--fiqs8s");
  EXPECT_EQ(registrable("www.食狮.中国"), "xn--85x722f.xn--fiqs8s");
  EXPECT_EQ(registrable("shishi.中国"), "shishi.xn--fiqs8s");
  EXPECT_EQ(registrable("中国"), "");
  EXPECT_EQ(registrable("xn--85x722f.com.cn"), "xn--85x722f.com.cn");
  EXPECT_EQ(registrable("xn--85x722f.xn--55qx5d.cn"), "xn--85x722f.xn--55qx5d.cn");
  EXPECT_EQ(registrable("www.xn--85x722f.xn--55qx5d.cn"), "xn--85x722f.xn--55qx5d.cn");
  EXPECT_EQ(registrable("shishi.xn--55qx5d.cn"), "shishi.xn--55qx5d.cn");
  EXPECT_EQ(registrable("xn--55qx5d.cn"), "");
  EXPECT_EQ(registrable("xn--85x722f.xn--fiqs8s"), "xn--85x722f.xn--fiqs8s");
  EXPECT_EQ(registrable("www.xn--85x722f.xn--fiqs8s"), "xn--85x722f.xn--fiqs8s");
  EXPECT_EQ(registrable("shishi.xn--fiqs8s"), "shishi.xn--fiqs8s");
  EXPECT_EQ(registrable("xn--fiqs8s"), "");
}
