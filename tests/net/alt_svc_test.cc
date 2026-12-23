#include "net/alt_svc.h"

#include "test.h"

using namespace twb::net;
using namespace std::chrono_literals;

TEST(alt_svc_parse) {
  const auto h = parseAltSvc(R"(h3=":443"; ma=3600; persist=1, h2="alt.example.com:8000")");
  EXPECT(h.has_value());
  if (!h) return;
  EXPECT_EQ(h->services.size(), 2u);
  EXPECT_EQ(h->services[0].protocol, "h3");
  EXPECT_EQ(h->services[0].host, "");
  EXPECT_EQ(h->services[0].port, 443);
  EXPECT_EQ(h->services[0].maxAge.count(), 3600);
  EXPECT_EQ(h->services[1].host, "alt.example.com");
  EXPECT_EQ(h->services[1].maxAge.count(), 86400);
}

TEST(alt_svc_parse_forms) {
  EXPECT(parseAltSvc(" clear ")->clear);
  EXPECT(parseAltSvc(R"(h3="[::1]:443")").has_value());
  EXPECT(parseAltSvc(R"(h3=":443";ma="60")")->services[0].maxAge == 60s);
  for (const char* bad :
       {"", "h3", "h3=", "h3=:443", R"(h3=":443)", R"(h3="443")", R"(h3=":0")", R"(h3=":65536")",
        R"(h3=":443" x)", R"(h3=":443",)", R"(h3=":443"; ma=-1)", R"(h3=":443"; ma)",
        R"(h3=":443\)"}) {
    if (parseAltSvc(bad)) twb::test::fail(__FILE__, __LINE__) << "accepted " << bad << '\n';
  }
}

TEST(alt_svc_cache) {
  AltSvcCache cache;
  const auto t0 = AltSvcCache::Clock::now();
  const std::string o = "https://a:443";
  EXPECT(!cache.supportsHttp3(o, t0));
  cache.update(o, 443, R"(h3=":443"; ma=60)", t0);
  EXPECT(cache.supportsHttp3(o, t0 + 59s));
  EXPECT(!cache.supportsHttp3(o, t0 + 60s));
  EXPECT(!cache.supportsHttp3("https://b:443", t0));

  // A malformed header changes nothing; a valid one replaces the entry.
  cache.update(o, 443, "???", t0);
  EXPECT(cache.supportsHttp3(o, t0));
  cache.update(o, 443, R"(h3=":8443")", t0);
  EXPECT(!cache.supportsHttp3(o, t0));
  cache.update(o, 443, R"(h3="other:443")", t0);
  EXPECT(!cache.supportsHttp3(o, t0));

  // Broken status outlives a new advertisement.
  cache.update(o, 443, R"(h3=":443"; ma=3600)", t0);
  cache.markBroken(o, t0);
  cache.update(o, 443, R"(h3=":443"; ma=3600)", t0 + 1s);
  EXPECT(!cache.supportsHttp3(o, t0 + 2s));
  EXPECT(cache.supportsHttp3(o, t0 + 301s));

  cache.update(o, 443, "clear", t0);
  EXPECT(!cache.supportsHttp3(o, t0 + 301s));
}
