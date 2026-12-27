// Runs under server.py, which provides the TWB_TEST_* variables.

#include "net/transport.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <functional>
#include <string>

#include "base/log.h"
#include "test.h"

using namespace twb;
using namespace twb::net;
using namespace std::chrono_literals;

namespace {

std::string env(const char* name) {
  const char* v = std::getenv(name);
  TWB_CHECK(v) << name << " is not set; run through server.py";
  return v;
}
std::string http(const std::string& path) { return env("TWB_TEST_HTTP") + path; }
std::string https(const std::string& path) { return env("TWB_TEST_HTTPS") + path; }

struct Client : TransportClient {
  void onSent(uint64_t bytes) override { sent = bytes; }
  void onHead(const ResponseHead& h) override {
    ++heads;
    head = h;
    if (atHead) atHead();
  }
  void onData(std::span<const uint8_t> d) override {
    body.append(d.begin(), d.end());
    if (atData) atData();
  }
  void onDone(NetError e, std::string_view d) override {
    ++dones;
    error = e;
    detail = d;
    if (atDone) atDone();
  }
  int heads = 0, dones = 0;
  uint64_t sent = 0;
  ResponseHead head;
  std::string body, detail;
  NetError error = NetError::Ok;
  std::function<void()> atHead, atData, atDone;
};

struct Fixture {
  EventLoop loop;
  std::unique_ptr<Transport> transport;
  Client c;

  explicit Fixture(TransportConfig config = {}) {
    if (config.caFile.empty()) config.caFile = env("TWB_TEST_CA");
    transport = createCurlTransport(loop, config);
    c.atDone = [this] { loop.quit(); };
  }
  // Runs one request to its end, resetting the client.
  Client& fetch(Request r) {
    c.heads = c.dones = 0;
    c.head = {};
    c.body.clear();
    transport->start(std::move(r), &c);
    run();
    return c;
  }
  Client& get(const std::string& url, VersionPolicy v = VersionPolicy::Auto) {
    Request r;
    r.url = url;
    r.version = v;
    return fetch(std::move(r));
  }
  void run(std::chrono::milliseconds limit = 10s) {
    bool late = false;
    const auto guard = loop.addTimer(limit, [&] { late = true; loop.quit(); });
    loop.run();
    loop.cancelTimer(guard);
    EXPECT(!late);
  }
};

struct Version {
  VersionPolicy policy;
  HttpVersion expected;
};
constexpr Version kVersions[] = {{VersionPolicy::Http1Only, HttpVersion::Http1_1},
                                 {VersionPolicy::Http2, HttpVersion::Http2},
                                 {VersionPolicy::Http3Only, HttpVersion::Http3}};

bool contains(const std::string& s, std::string_view part) {
  if (s.find(part) != std::string::npos) return true;
  std::cerr << "not found: " << part << "\nin: " << s << '\n';
  return false;
}

}  // namespace

TEST(get_over_every_version) {
  for (const Version& v : kVersions) {
    Fixture f;
    Client& c = f.get(https("/hello"), v.policy);
    EXPECT_EQ(toString(c.error), std::string("ok"));
    EXPECT_EQ(toString(c.head.version), std::string(toString(v.expected)));
    EXPECT_EQ(c.head.status, 200);
    EXPECT_EQ(c.body, "hello\n");
    EXPECT_EQ(c.heads, 1);
    int dups = 0;
    for (const Header& h : c.head.headers) dups += h.name == "x-dup";
    EXPECT_EQ(dups, 2);
  }
}

TEST(sends_files_over_every_version) {
  char path[] = "/tmp/twb-transport-XXXXXX";
  UniqueFd fd(::mkstemp(path));
  const std::string text = std::string(700'000, 'a') + "b";
  EXPECT_EQ(::write(fd.get(), text.data(), text.size()), static_cast<ssize_t>(text.size()));
  for (const Version& v : kVersions) {
    Fixture f;
    Request r;
    r.method = "PUT";
    r.url = https("/echo");
    r.version = v.policy;
    r.body = std::string("<");
    r.body.append(Content(Content::File::of(UniqueFd(::open(path, O_RDONLY | O_CLOEXEC)))));
    const Client& c = f.fetch(std::move(r));
    EXPECT(c.head.version == v.expected);
    EXPECT(contains(c.body, "\"body\": \"<aaa") && contains(c.body, "aaab\""));
    EXPECT_EQ(c.sent, uint64_t{700'002});
  }
  Fixture f;
  Request r;
  r.method = "POST";
  r.url = https("/echo");
  r.body = Content(Content::File::of(UniqueFd(::open(path, O_RDONLY | O_CLOEXEC))));
  EXPECT_EQ(::ftruncate(fd.get(), 100), 0);
  const Client& c = f.fetch(std::move(r));
  EXPECT(c.error != NetError::Ok);
  EXPECT(contains(c.detail, "cannot be read"));
  ::unlink(path);
}

TEST(post_echo_over_every_version) {
  for (const Version& v : kVersions) {
    Fixture f;
    Request r;
    r.method = "POST";
    r.url = https("/echo");
    r.version = v.policy;
    r.headers = {{"X-Test", "value"}, {"X-Empty", ""}};
    r.body = std::string("a\0b", 3);
    const Client& c = f.fetch(std::move(r));
    EXPECT(c.head.version == v.expected);
    EXPECT(contains(c.body, R"("method": "POST")"));
    EXPECT(contains(c.body, R"(["x-test", "value"])"));
    EXPECT(contains(c.body, R"(["x-empty", ""])"));
    EXPECT(contains(c.body, R"("body": "a\u0000b")"));
    EXPECT(contains(c.body, R"(["user-agent", "TWB/)"));
    // curl's own additions must not leak through.
    EXPECT(c.body.find("content-type") == std::string::npos);
    EXPECT(c.body.find("expect") == std::string::npos);
  }
}

TEST(head_has_no_body) {
  for (const Version& v : kVersions) {
    Fixture f;
    Request r;
    r.method = "HEAD";
    r.url = https("/hello");
    r.version = v.policy;
    const Client& c = f.fetch(std::move(r));
    EXPECT(c.error == NetError::Ok);
    EXPECT(c.head.version == v.expected);
    EXPECT_EQ(c.head.status, 200);
    EXPECT_EQ(c.body, "");
  }
}

TEST(large_body_over_every_version) {
  for (const Version& v : kVersions) {
    Fixture f;
    const Client& c = f.get(https("/bytes?n=3000000"), v.policy);
    EXPECT(c.head.version == v.expected);
    EXPECT_EQ(c.body.size(), 3000000u);
  }
}

TEST(redirects_are_not_followed) {
  Fixture f;
  const Client& c = f.get(http("/redirect"));
  EXPECT_EQ(c.head.status, 302);
  const std::string* location = c.head.find("Location");
  EXPECT(location && *location == "/hello");
}

TEST(content_encoding) {
  Fixture f;
  EXPECT_EQ(f.get(http("/gzip")).body, "unpacked\n");
  EXPECT(f.get(http("/badgzip")).error == NetError::Protocol);
}

TEST(interim_responses_are_skipped) {
  for (const Version& v : kVersions) {
    Fixture f;
    const Client& c = f.get(https("/hints"), v.policy);
    EXPECT(c.head.version == v.expected);
    EXPECT_EQ(c.heads, 1);
    EXPECT_EQ(c.head.status, 200);
    EXPECT(!c.head.find("link"));
    EXPECT(c.head.find("x-final"));
  }
}

TEST(alt_svc_upgrades_to_http3) {
  Fixture f;
  // The server closes this connection, so the next request needs a new one.
  EXPECT(f.get(https("/altsvc"), VersionPolicy::Http1Only).head.version == HttpVersion::Http1_1);
  EXPECT_EQ(toString(f.get(https("/hello")).head.version), std::string("HTTP/3"));
}

TEST(http3_falls_back_when_udp_is_dead) {
  Fixture f;
  const std::string base = env("TWB_TEST_TCP_ONLY");
  f.get(base + "/altsvc", VersionPolicy::Http1Only);
  const Client& c = f.get(base + "/hello");
  EXPECT(c.error == NetError::Ok);
  EXPECT_EQ(toString(c.head.version), std::string("HTTP/2"));
  EXPECT(f.get(base + "/hello", VersionPolicy::Http3Only).error != NetError::Ok);
}

TEST(broken_responses) {
  for (const Version& v : kVersions) {
    Fixture f;
    const Client& c = f.get(https("/truncate"), v.policy);
    EXPECT(c.head.version == v.expected);
    EXPECT(c.error == NetError::Truncated || c.error == NetError::Protocol);
    EXPECT_EQ(c.dones, 1);
  }
  Fixture f;
  for (const char* path : {"/raw/garbage", "/raw/empty", "/raw/cut-head", "/raw/bad-chunk"}) {
    const Client& c = f.get(http(path));
    if (c.error != NetError::Protocol && c.error != NetError::Truncated) {
      test::fail(__FILE__, __LINE__) << path << ": " << toString(c.error) << ' ' << c.detail << '\n';
    }
  }
}

TEST(connection_errors) {
  Fixture f;
  EXPECT(f.get(env("TWB_TEST_UNTRUSTED") + "/hello").error == NetError::CertificateInvalid);
  EXPECT_EQ(f.c.heads, 0);
  EXPECT(f.get("http://127.0.0.1:1/").error == NetError::ConnectionFailed);
  EXPECT(f.get("http://nothing.invalid/").error == NetError::NameNotResolved);
}

TEST(idle_timeout) {
  TransportConfig config;
  config.idleTimeout = 1s;
  Fixture f(config);
  const Client& c = f.get(http("/stall"));
  EXPECT(c.error == NetError::Timeout);
  EXPECT_EQ(c.body, "start\n");
}

TEST(rejects_bad_requests) {
  Fixture f;
  EXPECT(f.get("file:///etc/passwd").error == NetError::UnsupportedScheme);
  EXPECT(f.get("ftp://127.0.0.1/").error == NetError::UnsupportedScheme);
  EXPECT(f.get("").error == NetError::InvalidRequest);
  EXPECT(f.get(http("/a\r\nX: y")).error == NetError::InvalidRequest);
  const auto with = [&](std::string method, Header h) {
    Request r;
    r.url = http("/hello");
    r.method = std::move(method);
    r.headers = {std::move(h)};
    return f.fetch(std::move(r)).error;
  };
  EXPECT(with("GET", {"X", "a\r\nY: b"}) == NetError::InvalidRequest);
  EXPECT(with("GET", {"X: y\r\nZ", "a"}) == NetError::InvalidRequest);
  EXPECT(with("GET / HTTP/1.1\r\nX:", {"X", "a"}) == NetError::InvalidRequest);
  EXPECT(with("CONNECT", {"X", "a"}) == NetError::InvalidRequest);
}

TEST(path_is_sent_as_given) {
  Fixture f;
  EXPECT(contains(f.get(https("/a/../echo?b/../c")).body, R"("target": "/a/../echo?b/../c")"));
}

TEST(cancel_from_each_callback) {
  for (const Version& v : kVersions) {
    Fixture f;
    for (int where = 0; where < 3; ++where) {
      Client c;
      Request r;
      r.url = https("/bytes?n=1000000");
      r.version = v.policy;
      const auto id = f.transport->start(std::move(r), &c);
      size_t atCancel = 0;
      const auto cancel = [&] {
        f.transport->cancel(id);
        atCancel = c.body.size();
        f.loop.addTimer(50ms, [&] { f.loop.quit(); });
      };
      if (where == 0) cancel();
      if (where == 1) c.atHead = cancel;
      if (where == 2) c.atData = [&] { if (atCancel == 0) cancel(); };
      f.run();
      EXPECT(where == 0 || c.head.version == v.expected);
      EXPECT_EQ(c.dones, 0);
      EXPECT_EQ(c.body.size(), atCancel);
    }
  }
}

TEST(start_from_a_callback) {
  Fixture f;
  Client inner;
  inner.atDone = [&] { f.loop.quit(); };
  f.c.atDone = nullptr;
  f.c.atHead = [&] {
    Request r;
    r.url = https("/hello");
    f.transport->start(std::move(r), &inner);
  };
  Request r;
  r.url = https("/hello");
  f.transport->start(std::move(r), &f.c);
  f.run();
  EXPECT_EQ(inner.body, "hello\n");
}

TEST(pause_stops_data_until_resume) {
  for (const Version& v : kVersions) {
    Fixture f;
    Client c;
    size_t atPause = 0;
    bool resumed = false;
    Request r;
    r.url = https("/bytes?n=2000000");
    r.version = v.policy;
    Transport::RequestId id = 0;
    c.atDone = [&] { f.loop.quit(); };
    c.atData = [&] {
      EXPECT(atPause == 0 || resumed);
      if (atPause) return;
      atPause = c.body.size();
      f.transport->pause(id);
      f.loop.addTimer(150ms, [&] {
        EXPECT_EQ(c.body.size(), atPause);
        resumed = true;
        f.transport->resume(id);
      });
    };
    id = f.transport->start(std::move(r), &c);
    f.run();
    EXPECT(c.error == NetError::Ok);
    EXPECT(c.head.version == v.expected);
    EXPECT_EQ(c.body.size(), 2000000u);
  }
}

TEST(many_parallel_requests) {
  for (const Version& v : kVersions) {
    Fixture f;
    std::vector<Client> clients(50);
    size_t left = clients.size();
    for (Client& c : clients) {
      c.atDone = [&] { if (--left == 0) f.loop.quit(); };
      Request r;
      r.url = https("/bytes?n=50000");
      r.version = v.policy;
      f.transport->start(std::move(r), &c);
    }
    f.run();
    for (const Client& c : clients) {
      EXPECT(c.head.version == v.expected);
      EXPECT_EQ(c.body.size(), 50000u);
    }
  }
}

TEST(destroy_with_requests_in_flight) {
  Client c;
  Fixture f;
  c.atHead = [&] { f.loop.quit(); };
  for (int i = 0; i < 5; ++i) {
    Request r;
    r.url = https("/slow");
    f.transport->start(std::move(r), &c);
  }
  f.run();
  const int heads = c.heads;
  Request r;
  r.url = https("/hello");
  f.transport->start(std::move(r), &c);  // still queued when the transport goes away
  f.transport.reset();
  f.loop.addTimer(50ms, [&] { f.loop.quit(); });
  f.run();
  EXPECT_EQ(c.heads, heads);
  EXPECT_EQ(c.dones, 0);
}
