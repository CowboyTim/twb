// Drives the real network process in its sandbox, from the place of the browser
// and of renderers. Runs under server.py, which provides the TWB_TEST_*
// variables.

#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "base/event_loop.h"
#include "base/log.h"
#include "base/strings.h"
#include "base/user_agent.h"
#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "ipc/serialize.h"
#include "ipc/service_fetch_messages.h"
#include "network/loader.h"
#include "sandbox/process.h"
#include "test.h"

using namespace twb;
using namespace twb::ipc;
using namespace std::chrono_literals;

namespace {

std::string env(const char* name) {
  const char* v = std::getenv(name);
  TWB_CHECK(v) << name << " is not set; run through server.py";
  return v;
}
std::string http(const std::string& path) { return env("TWB_TEST_HTTP") + path; }
std::string https(const std::string& path) { return env("TWB_TEST_HTTPS") + path; }
// The same server under a name that belongs to another site.
std::string elsewhere(std::string url) {
  return url.replace(url.find("127.0.0.1"), 9, "localhost");
}

std::string escape(std::string_view s) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const char c : s) {
    const auto b = static_cast<uint8_t>(c);
    out += {'%', kHex[b >> 4], kHex[b & 15]};
  }
  return out;
}
// A response with this type (none if empty), body and further parameters.
std::string content(std::string_view type, std::string_view body, const std::string& more = "") {
  std::string hex = escape(body);
  std::erase(hex, '%');
  return "/content?hex=" + hex + (type.empty() ? "" : "&type=" + escape(type)) + more;
}

bool contains(const std::string& s, std::string_view part) {
  if (s.find(part) != std::string::npos) return true;
  std::cerr << "not found: " << part << "\nin: " << s << '\n';
  return false;
}

constexpr std::string_view kPng("\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);

bool waitFor(EventLoop& loop, const std::function<bool()>& condition,
             std::chrono::milliseconds limit = 10s) {
  const auto end = EventLoop::Clock::now() + limit;
  while (!condition()) {
    if (EventLoop::Clock::now() > end) return false;
    loop.addTimer(2ms, [&] { loop.quit(); });
    loop.run();
  }
  return true;
}
void pass(EventLoop& loop, std::chrono::milliseconds time) {
  waitFor(loop, [] { return false; }, time);
}

struct Renderer {
  struct Result {
    std::optional<ResponseStart> start;
    std::string body;
    std::optional<std::string> error;  // set at the end
    uint64_t forbiddenBy = 0, sent = 0;
    size_t messages = 0, largest = 0;
  };

  Renderer(EventLoop& loop, UniqueFd socket)
      : channel(
            loop, std::move(socket),
            [this](NetworkToRenderer m) {
              std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
            },
            [this](std::string_view) { closed = true; }) {}

  void on(ResponseStart m) {
    Result& r = results[m.fetch];
    EXPECT(!r.start && !r.error);
    r.start = std::move(m);
  }
  void on(ResponseData m) {
    Result& r = results[m.fetch];
    EXPECT(r.start && !r.error && !m.bytes.empty());
    r.body.append(m.bytes.begin(), m.bytes.end());
    ++r.messages;
    r.largest = std::max(r.largest, m.bytes.size());
    if (acknowledge) channel.send(DataUsed{m.fetch, static_cast<uint32_t>(m.bytes.size())});
  }
  void on(ResponseEnd m) {
    Result& r = results[m.fetch];
    EXPECT(!r.error);
    r.error = std::move(m.error);
    r.forbiddenBy = m.forbiddenBy;
  }

  void on(FetchProgress m) {
    Result& r = results[m.fetch];
    EXPECT(!r.start && m.sent >= r.sent);
    r.sent = m.sent;
  }

  void on(Cookies m) { cookies.push_back(std::move(m.text)); }

  struct Socket {
    bool isOpen = false;
    std::string protocol, message;  // the latter as far as it has come
    std::vector<std::string> messages;
    uint64_t sent = 0;
    std::optional<SocketClosed> end;
  };
  void on(SocketOpened m) {
    Socket& s = sockets[m.socket];
    EXPECT(!s.isOpen && !s.end);
    s.isOpen = true;
    s.protocol = m.protocol;
  }
  void on(SocketData m) {
    Socket& s = sockets[m.socket];
    EXPECT(s.isOpen && !s.end && m.bytes.size() <= 32 * 1024);
    s.message.append(m.bytes.begin(), m.bytes.end());
    if (m.isLast) s.messages.push_back((m.isText ? "" : "binary ") + std::exchange(s.message, ""));
    if (acknowledge) channel.send(SocketDataUsed{m.socket, static_cast<uint32_t>(m.bytes.size())});
  }
  void on(SocketSent m) { sockets[m.socket].sent += m.bytes; }
  void on(AnswerUsed m) { ++answersUsed[m.fetch]; }
  void on(SocketClosed m) {
    EXPECT(!sockets[m.socket].end);
    sockets[m.socket].end = std::move(m);
  }
  SocketId connect(const std::string& url, std::vector<std::string> protocols = {}) {
    channel.send(OpenSocket{++lastSocket, url, 0, std::move(protocols)});
    return lastSocket;
  }
  void say(SocketId s, const std::string& text, bool isText = true) { channel.send(SendToSocket{s, isText, Bytes::of(text)}); }

  FetchId start(StartFetch m) {
    m.fetch = ++last;
    channel.send(std::move(m));
    return last;
  }
  FetchId start(FetchKind kind, const std::string& url) {
    channel.send(StartFetch{++last, kind, url});
    return last;
  }

  Channel<NetworkToRenderer, RendererToNetwork> channel;
  std::map<FetchId, Result> results;
  std::vector<std::string> cookies;
  std::map<SocketId, Socket> sockets;
  FetchId last = 0;
  SocketId lastSocket = 0;
  bool acknowledge = true;
  std::map<FetchId, size_t> answersUsed;  // acknowledged pieces of each answer
  bool closed = false;
};

struct Fixture {
  EventLoop loop;
  std::unique_ptr<sandbox::Process> process;
  std::unique_ptr<Channel<NetworkToBrowser, BrowserToNetwork>> channel;
  std::map<NavigationId, NavigationReady> ready;
  std::map<NavigationId, NavigationFailed> failed;
  std::vector<ClientId> misbehaved;
  std::string exited;
  bool cleared = false;
  ClientId lastClient = 0;
  NavigationId lastNavigation = 0;

  explicit Fixture(const std::string& directory = "") {
    auto [ours, theirs] = createSocketPair();
    sandbox::LaunchOptions options;
    options.path = TWB_NETWORK_PATH;
    options.args = {"--ca-file", env("TWB_TEST_CA")};
    if (!directory.empty()) {
      options.args.insert(options.args.end(), {"--data-dir", directory, "--cache-dir", directory});
    }
    process = sandbox::Process::launch(loop, options, std::move(theirs),
                                       [this](const std::string& how) { exited = how; });
    TWB_CHECK(process);
    channel = std::make_unique<Channel<NetworkToBrowser, BrowserToNetwork>>(
        loop, std::move(ours),
        [this](NetworkToBrowser m) {
          std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
        },
        [](std::string_view) {});
  }
  ~Fixture() { EXPECT_EQ(exited, ""); }

  void on(NavigationReady m) { ready[m.navigation] = std::move(m); }
  void on(NavigationFailed m) { failed[m.navigation] = std::move(m); }
  void on(DataCleared) { cleared = true; }
  void on(NavigationAnswerUsed m) { ++answersUsed[m.navigation]; }
  std::map<NavigationId, size_t> answersUsed;
  std::vector<DownloadFound> found;
  std::map<NavigationId, SaveEnded> saved;
  void on(DownloadFound m) { found.push_back(std::move(m)); }
  void on(SaveProgress) {}
  void on(SaveEnded m) { saved[m.navigation] = std::move(m); }
  // Returns what is in the file in the end.
  std::string save(NavigationId id) {
    char path[] = "/tmp/twb-save-XXXXXX";
    const int fd = ::mkstemp(path);
    ::unlink(path);
    channel->send(SaveNavigation{id, UniqueFd(::fcntl(fd, F_DUPFD_CLOEXEC, 0))});
    EXPECT(wait([&] { return saved.contains(id); }));
    std::string out(static_cast<size_t>(::lseek(fd, 0, SEEK_END)), '\0');
    EXPECT_EQ(::pread(fd, out.data(), out.size(), 0), static_cast<ssize_t>(out.size()));
    ::close(fd);
    return out;
  }
  void on(ClientMisbehaved m) { misbehaved.push_back(m.client); }

  bool wait(const std::function<bool()>& condition) { return waitFor(loop, condition); }

  NavigationId navigate(const std::string& url, const std::string& initiator = "",
                        CacheMode mode = CacheMode::Normal) {
    const NavigationId id = ++lastNavigation;
    channel->send(Navigate{id, url, initiator, mode});
    EXPECT(wait([&] { return ready.contains(id) || failed.contains(id); }));
    EXPECT(!(ready.contains(id) && failed.contains(id)));
    return id;
  }
  // Empty if it did not fail.
  std::string navigationError(const std::string& url) {
    const NavigationId id = navigate(url);
    return failed.contains(id) ? failed[id].error : "";
  }
  std::string finalUrl(const std::string& url) { return ready[navigate(url)].url; }

  std::unique_ptr<Renderer> addRenderer() {
    auto [ours, theirs] = createSocketPair();
    channel->send(AddClient{++lastClient, std::move(theirs)});
    return std::make_unique<Renderer>(loop, std::move(ours));
  }
  // A worker host: its client has the page at this address from the start, and no fetch 0.
  std::unique_ptr<Renderer> addHost(const std::string& page, bool isOpaque = false) {
    auto [ours, theirs] = createSocketPair();
    channel->send(AddClient{++lastClient, std::move(theirs), {page}, isOpaque});
    return std::make_unique<Renderer>(loop, std::move(ours));
  }
  // A renderer that has this page.
  std::unique_ptr<Renderer> open(const std::string& url, const std::string& initiator = "",
                                 CacheMode mode = CacheMode::Normal) {
    const NavigationId id = navigate(url, initiator, mode);
    EXPECT(ready.contains(id));
    auto r = addRenderer();
    channel->send(Deliver{id, lastClient});
    return r;
  }
  const Renderer::Result& finish(Renderer& r, FetchId id) {
    EXPECT(wait([&] { return r.results[id].error.has_value(); }));
    return r.results[id];
  }
  const Renderer::Result& fetch(Renderer& r, FetchKind kind, const std::string& url) {
    return finish(r, r.start(kind, url));
  }
  std::string body(const std::string& url, const std::string& initiator = "",
                   CacheMode mode = CacheMode::Normal) {
    return finish(*open(url, initiator, mode), 0).body;
  }
  // Waits until this many /endless responses with this key run on the server.
  bool waitActive(const std::string& key, int count) {
    for (int i = 0; i < 100; ++i) {
      if (body(http("/active?key=" + key)) == std::to_string(count)) return true;
    }
    return false;
  }
};

}  // namespace

// ---- Navigation ----

TEST(page_is_held_until_delivered) {
  Fixture f;
  const NavigationId id = f.navigate(https("/content?type=text/html;charset=koi8-r&hex=6869"));
  EXPECT_EQ(f.ready[id].status, 200);
  EXPECT_EQ(f.ready[id].mimeType, "text/html");
  const auto r = f.addRenderer();
  pass(f.loop, 100ms);
  EXPECT(r->results.empty());
  f.channel->send(Deliver{id, f.lastClient});
  const auto& page = f.finish(*r, 0);
  EXPECT_EQ(page.body, "hi");
  EXPECT_EQ(*page.error, "");
  EXPECT_EQ(page.start->url, f.ready[id].url);
  EXPECT_EQ(page.start->mimeType, "text/html");
  EXPECT_EQ(page.start->charset, "koi8-r");
}

TEST(large_page_arrives_whole) {
  Fixture f;
  const NavigationId id = f.navigate(https("/bytes?n=5000000&type=text/html"));
  pass(f.loop, 200ms);
  const auto r = f.addRenderer();
  f.channel->send(Deliver{id, f.lastClient});
  const auto& page = f.finish(*r, 0);
  EXPECT_EQ(page.body.size(), 5000000u);
  EXPECT(page.largest <= 32 * 1024);
}

TEST(error_pages_are_responses) {
  Fixture f;
  const NavigationId id = f.navigate(https(content("text/html", "gone", "&status=404")));
  EXPECT_EQ(f.ready[id].status, 404);
  EXPECT_EQ(f.body(https(content("text/html", "oops", "&status=500"))), "oops");
}

TEST(navigation_errors) {
  Fixture f;
  EXPECT_EQ(f.navigationError("no url"), "invalid URL");
  EXPECT_EQ(f.navigationError("file:///etc/passwd"), "invalid URL");
  EXPECT_EQ(f.navigationError("https://a/" + std::string(40000, 'a')), "invalid URL");
  EXPECT_EQ(f.navigationError("http://127.0.0.1:2/"), "connection failed");
  EXPECT_EQ(f.navigationError("http://name.invalid/"), "name not resolved");
  EXPECT_EQ(f.navigationError(env("TWB_TEST_UNTRUSTED") + "/hello"), "certificate invalid");
  EXPECT_EQ(f.navigationError(http("/raw/garbage")), "protocol error");
  EXPECT_EQ(f.failed[f.lastNavigation].url, http("/raw/garbage"));
}

TEST(page_that_breaks_off) {
  Fixture f;
  const auto r = f.open(http("/truncate?type=text/html"));
  const auto& page = f.finish(*r, 0);
  EXPECT_EQ(page.body, "only this");
  EXPECT_EQ(*page.error, "response truncated");
}

TEST(downloads) {
  Fixture f;
  NavigationId id = f.navigate(https(content("text/html", "<p>", "&headers=content-disposition: attachment; filename=\"a.html\"")));
  EXPECT(f.ready[id].isDownload);
  EXPECT_EQ(f.ready[id].fileName, "a.html");
  EXPECT_EQ(f.save(id), "<p>");
  EXPECT_EQ(f.saved[id].error, "");
  id = f.navigate(https("/bytes?n=5000000&type=application/zip"));
  EXPECT(f.ready[id].isDownload);
  pass(f.loop, 100ms);
  EXPECT_EQ(f.save(id).size(), 5000000u);
  EXPECT_EQ(f.saved[id].received, 5000000u);
  // Found out only by its content, and at its end.
  id = f.navigate(http(content("", std::string_view("\0\1\2", 3))));
  EXPECT(f.ready[id].isDownload);
  EXPECT_EQ(f.save(id), std::string("\0\1\2", 3));
  id = f.navigate(http("/truncate?type=application/zip"));
  EXPECT_EQ(f.save(id), "only this");
  EXPECT_EQ(f.saved[id].error, "response truncated");
  EXPECT(!f.ready[f.navigate(http(content("text/html", "x")))].isDownload);
  EXPECT(!f.ready[f.navigate(http(content("application/zip", "x", "&status=404")))].isDownload);
  id = f.navigate(http("/endless?key=save&type=application/zip"));
  f.channel->send(SaveNavigation{id, UniqueFd(::open("/dev/null", O_WRONLY | O_CLOEXEC))});
  EXPECT(f.waitActive("save", 1));
  f.channel->send(CancelNavigation{id});
  EXPECT(f.waitActive("save", 0));
  f.channel->send(SaveNavigation{12345, UniqueFd(::open("/dev/null", O_WRONLY | O_CLOEXEC))});
  EXPECT(f.wait([&] { return f.saved.contains(12345); }));
  EXPECT(!f.saved[12345].error.empty());
}

TEST(disk_that_is_full) {
  Fixture f;
  const NavigationId id = f.navigate(http("/bytes?n=5000000&type=application/zip"));
  f.channel->send(SaveNavigation{id, UniqueFd(::open("/dev/full", O_WRONLY | O_CLOEXEC))});
  EXPECT(f.wait([&] { return f.saved.contains(id); }));
  EXPECT_EQ(f.saved[id].error, "the disk is full");
}

TEST(downloads_in_frames) {
  Fixture f;
  const auto r = f.open(http(content("text/html", "page")));
  f.finish(*r, 0);
  const std::string file = http(content("", "file", "&headers=content-disposition: attachment"));
  const auto load = [&](DocumentId frame, bool mayDownload) {
    const FetchId id = r->start(StartFetch{.kind = FetchKind::Document, .url = file, .frame = frame, .mayDownload = mayDownload});
    const auto& result = f.finish(*r, id);
    EXPECT_EQ(result.start->status, 204);
    EXPECT_EQ(result.body, "");
  };
  load(1, true);
  EXPECT(f.wait([&] { return !f.found.empty(); }));
  EXPECT_EQ(f.found[0].client, f.lastClient);
  EXPECT(f.found[0].ready.navigation >= kFirstFound);
  EXPECT_EQ(f.save(f.found[0].ready.navigation), "file");
  load(2, false);
  pass(f.loop, 50ms);
  EXPECT_EQ(f.found.size(), size_t{1});
}

TEST(navigation_can_be_cancelled) {
  Fixture f;
  f.channel->send(Navigate{100, https("/stall?type=text/html")});
  f.channel->send(CancelNavigation{100});
  f.channel->send(CancelNavigation{101});
  const NavigationId id = f.navigate(https("/endless?key=nav&type=text/html"));
  EXPECT(f.waitActive("nav", 1));
  f.channel->send(CancelNavigation{id});
  EXPECT(f.waitActive("nav", 0));
  EXPECT(!f.ready.contains(100) && !f.failed.contains(100));
}

TEST(types_of_pages_that_do_not_say) {
  Fixture f;
  const auto type = [&](std::string_view body, const std::string& more = "") {
    return f.ready[f.navigate(https(content("", body, more)))].mimeType;
  };
  EXPECT_EQ(type("<!doctype html><p>x"), "text/html");
  EXPECT_EQ(type("hello"), "text/plain");
  EXPECT_EQ(type(""), "text/plain");
  EXPECT_EQ(type(kPng), "image/png");
  EXPECT_EQ(type("%PDF-1.4"), "application/pdf");
  EXPECT_EQ(type("<html>" + std::string(2000, ' ')), "text/html");
  EXPECT_EQ(type("<html>", "&nosniff=1"), "text/plain");
  // Little data and no end in sight: decides by what there is.
  EXPECT_EQ(type("<html>", "&stall=1"), "text/html");
  // What was looked at is not lost.
  EXPECT_EQ(f.body(https(content("", "<html>hi"))), "<html>hi");
}

// ---- Redirects ----

TEST(redirects_of_every_kind) {
  Fixture f;
  for (const char* status : {"301", "302", "303", "307", "308"}) {
    EXPECT_EQ(f.finalUrl(https("/redirect-to?url=/hello&status=" + std::string(status))),
              https("/hello"));
  }
  EXPECT_EQ(f.finalUrl(https("/redirect-to?url=" + escape(http("/hello")))), http("/hello"));
  EXPECT_EQ(f.finalUrl(https("/redirect-to?url=x/../hello")), https("/hello"));
  // Other codes, or no target, are for the user to see.
  EXPECT_EQ(f.ready[f.navigate(https("/redirect-to?url=/hello&status=300"))].status, 300);
  EXPECT_EQ(f.ready[f.navigate(https("/content?status=302"))].status, 302);
}

TEST(number_of_redirects_is_limited) {
  Fixture f;
  EXPECT_EQ(f.finalUrl(https("/redirects?n=20")), https("/hello"));
  EXPECT_EQ(f.navigationError(https("/redirects?n=21")), "too many redirects");
  EXPECT_EQ(f.navigationError(https("/loop")), "too many redirects");
  EXPECT_EQ(f.failed[f.lastNavigation].url, https("/loop"));
}

TEST(redirects_keep_the_fragment) {
  Fixture f;
  EXPECT_EQ(f.finalUrl(https("/redirect-to?url=/hello#a")), https("/hello#a"));
  EXPECT_EQ(f.finalUrl(https("/redirect-to?url=/hello%23b#a")), https("/hello#b"));
  EXPECT_EQ(f.finalUrl(https("/redirects?n=3#a")), https("/hello#a"));
}

TEST(redirects_lead_only_to_http) {
  Fixture f;
  for (const char* url : {"file:///etc/passwd", "data:text/html,x", "javascript:x", "ftp://a/",
                          "http://", "http://a b/"}) {
    EXPECT_EQ(f.navigationError(https("/redirect-to?url=" + escape(url))), "invalid redirect");
  }
}

// ---- Protocol versions and headers ----

TEST(every_http_version_in_the_sandbox) {
  Fixture f;
  EXPECT(contains(f.body(http("/echo")), R"("version": "1.1")"));
  EXPECT(contains(f.body(env("TWB_TEST_TCP_ONLY") + "/echo"), R"("version": "2")"));
  EXPECT_EQ(f.body(https("/altsvc?last")), "advertised\n");
  EXPECT(contains(f.body(https("/echo")), R"("version": "3")"));
}

TEST(navigation_headers) {
  Fixture f;
  const std::string echo = f.body(https("/echo"));
  EXPECT(contains(echo, R"(["accept", "text/html,)"));
  EXPECT(contains(echo, R"(["accept-language", "en"])"));
  EXPECT(contains(echo, R"(["upgrade-insecure-requests", "1"])"));
  EXPECT(contains(echo, R"(["user-agent", ")" + std::string(kUserAgent) + "\"]"));
  EXPECT(contains(echo, R"(["sec-fetch-mode", "navigate"])"));
  EXPECT(contains(echo, R"(["sec-fetch-dest", "document"])"));
  EXPECT(contains(echo, R"(["sec-fetch-site", "none"])"));  // the user chose it
  EXPECT(echo.find("referer") == std::string::npos);
}

TEST(headers_of_images_and_stylesheets) {
  Fixture f;
  std::string page = https("/content?type=text/html");
  page.insert(page.find("127"), "user:secret@");
  const auto r = f.open(page + "#part");
  const auto css = [&](const std::string& url) {
    return f.fetch(*r, FetchKind::Stylesheet, url).body;
  };
  std::string echo = css(https("/echo?type=text/css"));
  EXPECT(contains(echo, R"(["accept", "text/css,)"));
  EXPECT(contains(echo, "[\"referer\", \"" + https("/content?type=text/html") + "\"]"));
  EXPECT(contains(echo, R"(["sec-fetch-site", "same-origin"])"));
  EXPECT(contains(echo, R"(["sec-fetch-mode", "no-cors"])"));
  EXPECT(contains(echo, R"(["sec-fetch-dest", "style"])"));
  EXPECT(echo.find("upgrade-insecure") == std::string::npos);

  // Another port is another origin on the same site.
  echo = css(env("TWB_TEST_TCP_ONLY") + "/echo?type=text/css");
  EXPECT(contains(echo, "[\"referer\", \"" + https("/") + "\"]"));
  EXPECT(contains(echo, R"(["sec-fetch-site", "same-site"])"));
  echo = css(elsewhere(https("/echo?type=text/css")));
  EXPECT(contains(echo, "[\"referer\", \"" + https("/") + "\"]"));
  EXPECT(contains(echo, R"(["sec-fetch-site", "cross-site"])"));
  // A detour through another site counts.
  echo = css(elsewhere(https("/redirect-to?url=")) + escape(https("/echo?type=text/css")));
  EXPECT(contains(echo, R"(["sec-fetch-site", "cross-site"])"));

  echo = f.fetch(*r, FetchKind::Image, https("/echo?type=image/svg%2Bxml")).body;
  EXPECT(contains(echo, R"(["accept", "image/avif,)"));
  EXPECT(contains(echo, R"(["sec-fetch-dest", "image"])"));
}

// ---- Rules for images and stylesheets ----

TEST(secure_pages_load_nothing_insecurely) {
  Fixture f;
  std::string insecure = https("/echo?type=text/css");
  insecure.erase(4, 1);
  const auto r = f.open(https("/hello"));
  // Only works over TLS, as that is all this port offers.
  const auto& direct = f.fetch(*r, FetchKind::Stylesheet, insecure);
  EXPECT_EQ(direct.start.has_value() ? direct.start->url : *direct.error,
            https("/echo?type=text/css"));
  const auto& redirected =
      f.fetch(*r, FetchKind::Stylesheet, https("/redirect-to?url=") + escape(insecure));
  EXPECT_EQ(*redirected.error, "");
  // A page that is not secure itself may.
  const auto plain = f.open(http("/hello"));
  EXPECT_EQ(*f.fetch(*plain, FetchKind::Stylesheet, http("/echo?type=text/css")).error, "");
}

TEST(stylesheets_must_say_that_they_are) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto& good = f.fetch(*r, FetchKind::Stylesheet,
                             elsewhere(https(content("Text/CSS;charset=utf-8", "a{}"))));
  EXPECT_EQ(good.body, "a{}");
  EXPECT_EQ(good.start->charset, "utf-8");
  for (const char* type : {"", "text/html", "text/plain", "application/json"}) {
    const auto& bad = f.fetch(*r, FetchKind::Stylesheet, https(content(type, "a{}")));
    EXPECT_EQ(*bad.error, "blocked");
    EXPECT(!bad.start && bad.body.empty());
  }
}

TEST(images_must_not_be_documents) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto load = [&](std::string_view type, std::string_view body) {
    const auto& result =
        f.fetch(*r, FetchKind::Image, elsewhere(https(content(type, body))));
    EXPECT(result.error->empty() ? result.body == body : !result.start && result.body.empty());
    return result.error->empty() ? result.start->mimeType : *result.error;
  };
  EXPECT_EQ(load("image/png", kPng), "image/png");
  EXPECT_EQ(load("image/jpeg", kPng), "image/png");
  EXPECT_EQ(load("", kPng), "image/png");
  EXPECT_EQ(load("application/octet-stream", kPng), "image/png");
  EXPECT_EQ(load("image/new", std::string_view("\0\1\2\3", 4)), "image/new");
  EXPECT_EQ(load("image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg'/>"), "image/svg+xml");
  EXPECT_EQ(load("image/png", ""), "image/png");

  EXPECT_EQ(load("text/html", "<html>secret"), "blocked");
  EXPECT_EQ(load("application/json", "{\"secret\":1}"), "blocked");
  EXPECT_EQ(load("application/ld+json", "{\"secret\":1}"), "blocked");
  EXPECT_EQ(load("application/xml", "<?xml version='1.0'?><secret/>"), "blocked");
  EXPECT_EQ(load("text/plain", "secret"), "blocked");
  EXPECT_EQ(load("text/html", kPng), "blocked");
  // Neither a wrong nor a missing type gets around it.
  EXPECT_EQ(load("image/png", "<html>secret"), "blocked");
  EXPECT_EQ(load("image/png", "{\"secret\":1}"), "blocked");
  EXPECT_EQ(load("image/png", "secret"), "blocked");
  EXPECT_EQ(load("", "secret"), "blocked");
  EXPECT_EQ(load("", std::string_view("\0\1secret", 8)), "blocked");
  EXPECT_EQ(load("application/octet-stream", std::string(1000, 'x')), "blocked");
}

TEST(images_and_stylesheets_with_error_status) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto& image =
      f.fetch(*r, FetchKind::Image, https(content("image/png", kPng, "&status=404")));
  EXPECT_EQ(image.start->status, 404);
  EXPECT_EQ(image.body, kPng);
  const auto& css =
      f.fetch(*r, FetchKind::Stylesheet, https(content("text/css", "a{}", "&status=500")));
  EXPECT_EQ(css.start->status, 500);
  EXPECT_EQ(css.body, "a{}");
}

TEST(bad_urls_fail_only_that_fetch) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  for (const std::string url : {"", "relative", "file:///etc/passwd", "data:image/png,x",
                                "http://a b/", "\xff\xfe"}) {
    EXPECT_EQ(*f.fetch(*r, FetchKind::Image, url).error, "invalid URL");
  }
  EXPECT_EQ(*f.fetch(*r, FetchKind::Image, "https://a/" + std::string(50000, 'a')).error,
            "invalid URL");
  EXPECT_EQ(*f.fetch(*r, FetchKind::Image, "http://name.invalid/").error, "name not resolved");
  EXPECT_EQ(*f.fetch(*r, FetchKind::Image, https(content("image/png", kPng))).error, "");
  EXPECT(f.misbehaved.empty());
}

// ---- Flow control and cancelling ----

TEST(unused_data_stops_the_flow) {
  Fixture f;
  for (const std::string& base : {env("TWB_TEST_HTTP"), env("TWB_TEST_TCP_ONLY")}) {
    const auto page = f.open(base + "/hello");
    f.finish(*page, 0);
    page->acknowledge = false;
    const FetchId id =
        page->start(FetchKind::Stylesheet, base + "/bytes?n=10000000&type=text/css");
    auto& result = page->results[id];
    EXPECT(f.wait([&] { return result.body.size() > 1024 * 1024; }));
    pass(f.loop, 200ms);
    const size_t stopped = result.body.size();
    EXPECT(stopped < 1500 * 1024);
    // Above half of the limit it stays paused.
    page->channel.send(DataUsed{id, 100});
    pass(f.loop, 100ms);
    EXPECT_EQ(result.body.size(), stopped);
    page->acknowledge = true;
    page->channel.send(DataUsed{id, static_cast<uint32_t>(stopped - 100)});
    EXPECT_EQ(*f.finish(*page, id).error, "");
    EXPECT_EQ(result.body.size(), 10000000u);
    EXPECT(result.largest <= 32 * 1024);
  }
}

TEST(small_messages_are_limited_too) {
  Fixture f;
  const auto r = f.open(http("/hello"));
  f.finish(*r, 0);
  r->acknowledge = false;
  // Pieces that arrive together are merged, so only a stream without an end is
  // sure to reach the limit.
  const FetchId id = r->start(FetchKind::Stylesheet, http("/endless?key=small&type=text/css"));
  auto& result = r->results[id];
  EXPECT(f.wait([&] { return result.messages > 96; }));
  pass(f.loop, 50ms);
  const auto stopped = result.messages;
  pass(f.loop, 300ms);
  EXPECT_EQ(result.messages, stopped);
  r->acknowledge = true;
  r->channel.send(DataUsed{id, static_cast<uint32_t>(result.body.size())});
  EXPECT(f.wait([&] { return result.messages > stopped + 10; }));
}

TEST(data_may_be_acknowledged_after_the_end) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  r->acknowledge = false;
  const FetchId id = r->start(FetchKind::Stylesheet, https("/bytes?n=100000&type=text/css"));
  f.finish(*r, id);
  r->channel.send(DataUsed{id, 60000});
  r->channel.send(CancelFetch{id});
  r->channel.send(DataUsed{id, 40000});
  r->channel.send(DataUsed{id, 0});
  EXPECT_EQ(*f.fetch(*r, FetchKind::Stylesheet, https(content("text/css", "x"))).error, "");
  EXPECT(f.misbehaved.empty());
}

TEST(fetches_can_be_cancelled) {
  Fixture f;
  for (const std::string& base : {env("TWB_TEST_HTTP"), env("TWB_TEST_HTTPS")}) {
    const auto r = f.open(base + "/endless?key=page&type=text/html");
    const FetchId id = r->start(FetchKind::Stylesheet, base + "/endless?key=css&type=text/css");
    EXPECT(f.wait([&] { return r->results[id].body.size() > 1000; }));
    r->channel.send(CancelFetch{id});
    EXPECT(f.waitActive("css", 0));
    pass(f.loop, 50ms);
    const size_t size = r->results[id].body.size();
    const size_t pageSize = r->results[0].body.size();
    pass(f.loop, 200ms);
    EXPECT_EQ(r->results[id].body.size(), size);
    EXPECT(!r->results[id].error);
    EXPECT(r->results[0].body.size() > pageSize);
    r->channel.send(CancelFetch{0});  // the user pressed stop
    EXPECT(f.waitActive("page", 0));
    // Fetches go on working.
    EXPECT_EQ(*f.fetch(*r, FetchKind::Stylesheet, base + content("text/css", "x")).error, "");
  }
  EXPECT(f.misbehaved.empty());
}

TEST(a_client_that_goes_away_stops_its_fetches) {
  Fixture f;
  auto r = f.open(https("/endless?key=a&type=text/html"));
  r->start(FetchKind::Stylesheet, https("/endless?key=a&type=text/css"));
  EXPECT(f.waitActive("a", 2));
  r.reset();
  EXPECT(f.waitActive("a", 0));
  EXPECT(f.misbehaved.empty());

  // Gone before it got its page.
  const NavigationId id = f.navigate(https("/endless?key=b&type=text/html"));
  f.addRenderer().reset();
  const ClientId gone = f.lastClient;
  pass(f.loop, 50ms);
  f.channel->send(Deliver{id, gone});
  EXPECT(f.waitActive("b", 0));
}

TEST(requests_can_outlive_their_page) {
  Fixture f;
  auto r = f.open(https("/hello"));
  const auto start = [&](const std::string& key, bool isKeptAlive, DocumentId document) {
    r->start(StartFetch{.kind = FetchKind::Fetch, .url = https("/endless?type=text/html&key=" + key), .document = document, .isKeptAlive = isKeptAlive});
  };
  r->channel.send(AddDocument{1, 0, 0});
  start("beacon", true, 1);
  start("other", false, 1);
  start("last", true, 0);
  for (const char* key : {"beacon", "other", "last"}) EXPECT(f.waitActive(key, 1));
  r->channel.send(RemoveDocument{1});
  EXPECT(f.waitActive("other", 0));
  r.reset();
  pass(f.loop, 200ms);
  EXPECT(f.waitActive("beacon", 1));
  EXPECT(f.waitActive("last", 1));
  EXPECT(f.misbehaved.empty());
}

TEST(many_fetches_at_once) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  for (int i = 0; i < 150; ++i) {
    r->start(FetchKind::Stylesheet, https("/bytes?n=50000&type=text/css"));
    r->start(FetchKind::Image, https(content("image/png", kPng)));
  }
  EXPECT(f.wait([&] {
    return std::count_if(r->results.begin(), r->results.end(),
                         [](const auto& e) { return e.second.error == ""; }) == 301;
  }));
}

TEST(waiting_fetches_can_be_cancelled) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  std::vector<FetchId> ids;
  for (int i = 0; i < 60; ++i) {
    ids.push_back(r->start(FetchKind::Stylesheet, https("/endless?key=c&type=text/css")));
  }
  // Most wait behind the others, in the network process or in curl.
  for (const FetchId id : ids) r->channel.send(CancelFetch{id});
  EXPECT_EQ(f.fetch(*r, FetchKind::Stylesheet, https(content("text/css", "x"))).body, "x");
  EXPECT(f.waitActive("c", 0));
}

// ---- Misbehaviour ----

TEST(misbehaving_clients_are_cut_off) {
  Fixture f;
  const auto bystander = f.open(https("/hello"));
  const auto expectCutOff = [&](Renderer& r, const char* what) {
    const ClientId id = f.lastClient;
    const bool ok = f.wait([&] { return r.closed && !f.misbehaved.empty(); });
    if (!ok) std::cerr << what << '\n';
    EXPECT(ok);
    EXPECT(f.misbehaved == std::vector<ClientId>{id});
    f.misbehaved.clear();
  };
  const auto css = https(content("text/css", "abc"));

  auto r = f.addRenderer();
  r->start(FetchKind::Stylesheet, css);
  expectCutOff(*r, "fetch before Deliver");

  r = f.addRenderer();
  r->channel.send(DataUsed{0, 0});
  expectCutOff(*r, "DataUsed before Deliver");

  r = f.open(https("/hello"));
  r->channel.send(StartFetch{0, FetchKind::Stylesheet, css});
  expectCutOff(*r, "id 0");

  r = f.open(https("/hello"));
  f.fetch(*r, FetchKind::Stylesheet, css);
  r->channel.send(StartFetch{1, FetchKind::Stylesheet, css});
  expectCutOff(*r, "reused id");

  r = f.open(https("/hello"));
  r->acknowledge = false;
  f.fetch(*r, FetchKind::Stylesheet, css);
  r->channel.send(DataUsed{1, 4});
  expectCutOff(*r, "too much acknowledged");

  r = f.open(https("/hello"));
  f.fetch(*r, FetchKind::Stylesheet, css);
  r->channel.send(DataUsed{1, 1});
  expectCutOff(*r, "acknowledged twice");

  r = f.open(https("/hello"));
  r->channel.send(DataUsed{7, 0});
  expectCutOff(*r, "unknown fetch acknowledged");

  r = f.open(https("/hello"));
  r->channel.send(CancelFetch{7});
  expectCutOff(*r, "unknown fetch cancelled");

  // Not a message at all.
  auto [ours, theirs] = createSocketPair();
  f.channel->send(AddClient{++f.lastClient, std::move(theirs)});
  bool closed = false;
  RawChannel raw(f.loop, std::move(ours), [](auto, auto) { return true; },
                 [&](std::string_view) { closed = true; });
  raw.send({9, 9, 9, 9, 9}, {});
  EXPECT(f.wait([&] { return closed && !f.misbehaved.empty(); }));
  EXPECT(f.misbehaved == std::vector<ClientId>{f.lastClient});

  EXPECT_EQ(f.fetch(*bystander, FetchKind::Stylesheet, css).body, "abc");
}

TEST(ends_with_the_browser) {
  Fixture f;
  f.channel.reset();
  EXPECT(f.wait([&] { return !f.exited.empty(); }));
  EXPECT_EQ(f.exited, "exit status 0");
  f.exited.clear();
}

// ---- Cookies, HSTS and the cache ----

namespace {

struct Directory {
  std::string path;
  Directory() {
    char name[] = "/tmp/twb-network-test-XXXXXX";
    TWB_CHECK(::mkdtemp(name));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
};

std::string withHeaders(const std::string& headers) {
  return content("text/html", "x", "&headers=" + escape(headers));
}
std::string image(const std::string& headers) {
  return content("image/png", kPng, "&headers=" + escape(headers));
}

}  // namespace

TEST(cookies_are_kept_and_sent) {
  Fixture f;
  f.body(https(withHeaders("set-cookie: a=1; Secure|set-cookie: b=2; HttpOnly|set-cookie: c=3; Domain=com")));
  EXPECT(contains(f.body(https("/echo")), "\"a=1; b=2\""));
  // Another host has its own, and an insecure one does not get secure ones; but
  // 127.0.0.1 counts as secure.
  EXPECT(f.body(elsewhere(https("/echo"))).find("cookie") == std::string::npos);
}

TEST(cookies_are_set_by_redirects) {
  Fixture f;
  f.finalUrl(https("/content?status=302&headers=" + escape("set-cookie: hop=1|location: /hello")));
  EXPECT(contains(f.body(https("/echo")), "hop=1"));
}

TEST(third_party_cookies_are_blocked_unless_allowed) {
  Fixture f;
  const std::string other = elsewhere(https(""));
  f.body(other + withHeaders("set-cookie: own=1; SameSite=None; Secure"));
  const auto fetchThere = [&] {
    const auto r = f.open(https("/hello"));
    f.fetch(*r, FetchKind::Image, other + image("set-cookie: sneaky=1; SameSite=None; Secure"));
    return f.fetch(*r, FetchKind::Stylesheet, other + "/echo?type=text/css").body;
  };
  EXPECT(fetchThere().find("own=1") == std::string::npos);
  EXPECT(f.body(other + "/echo").find("sneaky") == std::string::npos);
  f.channel->send(SetCookiePolicy{true});
  const std::string allowed = fetchThere();
  EXPECT(contains(allowed, "own=1"));
  EXPECT(contains(allowed, "sneaky=1"));
}

TEST(same_site_cookies_depend_on_the_initiator) {
  Fixture f;
  f.body(https(withHeaders("set-cookie: strict=1; SameSite=Strict|set-cookie: lax=1")));
  const std::string own = f.body(https("/echo"), https("/hello"));
  EXPECT(contains(own, "strict=1; lax=1"));
  EXPECT(contains(own, "same-origin"));
  const std::string other = f.body(https("/echo"), elsewhere(https("/hello")));
  EXPECT(contains(other, "\"lax=1\""));
  EXPECT(contains(other, "cross-site"));
  EXPECT(contains(f.body(https("/echo")), "\"none\""));
}

TEST(hsts_upgrades_http) {
  Fixture f;
  const std::string there = elsewhere(https(""));
  f.body(there + withHeaders("strict-transport-security: max-age=1000"));
  EXPECT_EQ(f.finalUrl("http" + there.substr(5) + "/hello"), there + "/hello");
  // Not for addresses.
  f.body(https(withHeaders("strict-transport-security: max-age=1000")));
  EXPECT(f.navigationError("http" + https("/hello").substr(5)) != "");
}

TEST(cache_answers_while_fresh) {
  Fixture f;
  const std::string fresh = https("/counted?key=fresh&type=text/plain&control=max-age%3D1000");
  EXPECT_EQ(f.body(fresh), "1");
  EXPECT_EQ(f.body(fresh), "1");
  EXPECT_EQ(f.body(fresh, "", CacheMode::Validate), "2");  // it has nothing to ask with
  EXPECT_EQ(f.body(fresh), "2");
  EXPECT_EQ(f.body(fresh, "", CacheMode::Bypass), "3");
  const std::string stale = https("/counted?key=stale&type=text/plain&control=max-age%3D0");
  EXPECT_EQ(f.body(stale), "1");
  EXPECT_EQ(f.body(stale), "2");
  EXPECT_EQ(f.body(stale, "", CacheMode::PreferCache), "2");
  const std::string never = https("/counted?key=never&type=text/plain&control=no-store,max-age%3D1000");
  EXPECT_EQ(f.body(never), "1");
  EXPECT_EQ(f.body(never, "", CacheMode::PreferCache), "2");
}

TEST(cache_validates_when_stale) {
  Fixture f;
  const std::string url = https("/counted?key=tag&type=text/plain&control=no-cache&etag");
  EXPECT_EQ(f.body(url), "1");
  EXPECT_EQ(f.body(url), "1");
  EXPECT_EQ(f.body(https("/count?key=tag")), "2");  // so it did ask
  EXPECT(contains(f.body(https("/echo")), "confirmed=1"));
  EXPECT_EQ(f.body(url, "", CacheMode::Bypass), "3");
}

TEST(cache_is_separate_for_each_site) {
  Fixture f;
  const std::string css = https("/counted?key=css&type=text/css&control=max-age%3D1000");
  const auto here = f.open(https("/hello")), there = f.open(elsewhere(https("/hello")));
  EXPECT_EQ(f.fetch(*here, FetchKind::Stylesheet, css).body, "1");
  EXPECT_EQ(f.fetch(*here, FetchKind::Stylesheet, css).body, "1");
  EXPECT_EQ(f.fetch(*there, FetchKind::Stylesheet, css).body, "2");
}

TEST(large_cached_responses_obey_flow_control) {
  Fixture f;
  const std::string url = https(content("text/css", std::string(1000, 'x'), "&headers=" + escape("cache-control: max-age=1000")));
  const std::string big = https("/bytes?n=5000000&type=text/css");
  const auto page = f.open(https("/hello"));
  EXPECT_EQ(f.fetch(*page, FetchKind::Stylesheet, big).body.size(), 5000000u);
  const auto again = f.open(https("/hello"), "", CacheMode::PreferCache);
  f.finish(*again, 0);
  again->acknowledge = false;
  const FetchId id = again->start(FetchKind::Stylesheet, big);
  auto& result = again->results[id];
  EXPECT(f.wait([&] { return result.body.size() > 1024 * 1024; }));
  pass(f.loop, 200ms);
  EXPECT(result.body.size() < 1500 * 1024);
  again->acknowledge = true;
  again->channel.send(DataUsed{id, static_cast<uint32_t>(result.body.size())});
  EXPECT_EQ(f.finish(*again, id).body.size(), 5000000u);
  EXPECT_EQ(f.body(url).size(), 1000u);
}

TEST(profile_survives_the_process) {
  const Directory d;
  const std::string url = https("/counted?key=disk&type=text/plain&control=max-age%3D1000");
  {
    Fixture f(d.path);
    f.body(https(withHeaders("set-cookie: kept=1; Max-Age=1000|set-cookie: session=1")));
    EXPECT_EQ(f.body(url), "1");
  }
  {
    Fixture f(d.path);
    const std::string echo = f.body(https("/echo"));
    EXPECT(contains(echo, "\"kept=1\""));
    EXPECT_EQ(f.body(url), "1");
    f.channel->send(ClearData{true, true});
    EXPECT(f.wait([&] { return f.cleared; }));
    EXPECT(f.body(https("/echo")).find("kept") == std::string::npos);
    EXPECT_EQ(f.body(url), "2");
  }
}

// ---- For scripts ----

namespace {

StartFetch request(const std::string& url, const std::string& method = "GET", std::vector<HttpHeader> headers = {},
                   std::optional<std::string_view> body = {}) {
  StartFetch m{.kind = FetchKind::Fetch, .url = url, .mode = RequestMode::Cors, .credentials = Credentials::SameOrigin, .method = method, .headers = std::move(headers)};
  if (body) m.body.push_back(*RequestBody::of(std::string(*body)));
  return m;
}

}  // namespace

TEST(scripts_choose_method_headers_and_body) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string echo =
      f.finish(*r, r->start(request(https("/echo"), "PUT",
                                    {{"Content-Type", "text/x"}, {"X-Mine", "1"}, {"Accept", "a/b"}, {"Cookie", "no=1"},
                                     {"Host", "evil"}, {"Origin", "evil"}, {"Sec-Fetch-Site", "evil"}},
                                    "some data")))
          .body;
  EXPECT(contains(echo, "\"method\": \"PUT\""));
  EXPECT(contains(echo, "\"body\": \"some data\""));
  EXPECT(contains(echo, R"(["x-mine", "1"])"));
  EXPECT(contains(echo, R"(["accept", "a/b"])"));
  EXPECT(contains(echo, R"(["content-type", "text/x"])"));
  EXPECT(contains(echo, R"(["sec-fetch-mode", "cors"])"));
  EXPECT(contains(echo, "[\"origin\", \"" + https("") + "\"]"));
  EXPECT(echo.find("evil") == std::string::npos);
  EXPECT(echo.find("no=1") == std::string::npos);
}

TEST(scripts_see_headers_but_no_cookies) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto& got = f.finish(*r, r->start(request(https(withHeaders("x-a: 1|set-cookie: c=2")))));
  const auto has = [&](std::string_view name) {
    return std::any_of(got.start->headers.begin(), got.start->headers.end(), [&](const HttpHeader& h) { return h.name == name; });
  };
  EXPECT(has("x-a"));
  EXPECT(!has("set-cookie"));
  EXPECT(contains(f.finish(*r, r->start(request(https("/echo")))).body, "c=2"));
  StartFetch without = request(https("/echo"));
  without.credentials = Credentials::Omit;
  EXPECT(f.finish(*r, r->start(std::move(without))).body.find("c=2") == std::string::npos);
  // An image has none, as only scripts could read them.
  EXPECT(f.fetch(*r, FetchKind::Stylesheet, https("/content?type=text/css")).start->headers.empty());
}

TEST(other_origins_have_to_agree) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto error = [&](StartFetch m) { return *f.finish(*r, r->start(std::move(m))).error; };
  const std::string own = https("");
  EXPECT_EQ(error(request(elsewhere(https("/hello")))), "blocked");
  EXPECT_EQ(error(request(https("/redirect-to?url=") + escape(elsewhere(https("/hello"))))), "blocked");
  EXPECT_EQ(*f.fetch(*r, FetchKind::Module, elsewhere(https("/hello"))).error, "blocked");
  StartFetch same = request(elsewhere(https("/cors")));
  same.mode = RequestMode::SameOrigin;
  EXPECT_EQ(error(std::move(same)), "blocked");
  EXPECT_EQ(error(request(elsewhere(https("/cors?origin=https://other.test")))), "blocked");

  const auto& got = f.finish(*r, r->start(request(elsewhere(https("/cors?expose-headers=X-Secret")))));
  EXPECT_EQ(*got.error, "");
  EXPECT(got.start->isCors && !got.start->isOpaque);
  EXPECT(contains(got.body, "[\"origin\", \"" + own + "\"]"));
  EXPECT(contains(got.body, R"(["sec-fetch-mode", "cors"])"));
  const auto has = [](const Renderer::Result& result, std::string_view name) {
    return std::any_of(result.start->headers.begin(), result.start->headers.end(), [&](const HttpHeader& h) { return h.name == name; });
  };
  EXPECT(has(got, "x-secret") && has(got, "content-type"));
  const auto& hidden = f.finish(*r, r->start(request(elsewhere(https("/cors?origin=*")))));
  EXPECT(hidden.start && !has(hidden, "x-secret") && has(hidden, "content-type"));
  // Its own origin needs no permission, and sees everything.
  const auto& mine = f.finish(*r, r->start(request(https("/cors?origin=https://other.test"))));
  EXPECT(mine.start && !mine.start->isCors && has(mine, "x-secret"));
}

TEST(cookies_for_other_origins) {
  Fixture f;
  f.channel->send(SetCookiePolicy{true});
  f.body(elsewhere(https(withHeaders("set-cookie: c=2; SameSite=None; Secure"))));
  const auto r = f.open(https("/hello"));
  const auto load = [&](const std::string& query, Credentials credentials) {
    StartFetch m = request(elsewhere(https("/cors" + query)));
    m.credentials = credentials;
    const auto& got = f.finish(*r, r->start(std::move(m)));
    return got.error->empty() ? got.body.find("c=2") != std::string::npos ? "cookie" : "none" : *got.error;
  };
  EXPECT_EQ(load("", Credentials::SameOrigin), "none");
  EXPECT_EQ(load("", Credentials::Include), "blocked");
  EXPECT_EQ(load("?origin=*&credentials", Credentials::Include), "blocked");
  EXPECT_EQ(load("?credentials", Credentials::Include), "cookie");
  EXPECT_EQ(load("?credentials", Credentials::Omit), "none");
}

TEST(unusual_requests_are_announced) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto load = [&](const std::string& query, const std::string& method, std::vector<HttpHeader> headers = {},
                        Credentials credentials = Credentials::SameOrigin) {
    StartFetch m = request(elsewhere(https("/cors?" + query)), method, std::move(headers));
    m.credentials = credentials;
    const auto& got = f.finish(*r, r->start(std::move(m)));
    if (!got.error->empty()) return *got.error;
    const size_t at = got.body.find("\"preflights\": ") + 14;
    return got.body.substr(at, got.body.find('}', at) - at);
  };
  // What a form can send is not.
  EXPECT_EQ(load("key=p1", "POST", {{"Content-Type", "text/plain"}, {"Accept", "a/b"}}), "0");
  EXPECT_EQ(load("key=p2", "PUT"), "blocked");
  EXPECT_EQ(load("key=p3&allow-methods=PUT", "PUT"), "1");
  EXPECT_EQ(load("key=p3&allow-methods=PUT", "PUT"), "1");  // it is remembered
  EXPECT_EQ(load("key=p4&allow-methods=PUT&max-age=0", "PUT"), "1");
  EXPECT_EQ(load("key=p4&allow-methods=PUT&max-age=0", "PUT"), "2");
  EXPECT_EQ(load("key=p5", "GET", {{"X-Mine", "1"}}), "blocked");
  EXPECT_EQ(load("key=p6&allow-headers=x-mine", "GET", {{"X-Mine", "1"}}), "1");
  EXPECT_EQ(load("key=p6&allow-headers=x-mine", "GET", {{"X-Other", "1"}}), "blocked");
  EXPECT_EQ(load("key=p7&allow-headers=content-type", "POST", {{"Content-Type", "application/json"}}), "1");
  EXPECT_EQ(load("key=p8&allow-headers=*", "GET", {{"X-Mine", "1"}}), "1");
  EXPECT_EQ(load("key=p9&allow-headers=*", "GET", {{"Authorization", "x"}}), "blocked");
  EXPECT_EQ(load("key=pa&allow-headers=*&credentials", "GET", {{"X-Mine", "1"}}, Credentials::Include), "blocked");
  EXPECT_EQ(load("key=pb&allow-methods=PUT&preflight=404", "PUT"), "blocked");
  EXPECT_EQ(load("key=pc&allow-methods=PUT&preflight=302&url=/hello", "PUT"), "blocked");
  // The permission does not replace that for the answer.
  EXPECT_EQ(load("key=pd&allow-methods=PUT&only-preflight", "PUT"), "blocked");
}

TEST(redirects_across_origins) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // Every one on the way has to agree. After two others, ours is not named.
  const std::string third = env("TWB_TEST_TCP_ONLY") + "/cors";
  const auto& got = f.finish(*r, r->start(request(elsewhere(https("/cors?url=")) + escape(third))));
  EXPECT_EQ(*got.error, "");
  EXPECT(contains(got.body, R"(["origin", "null"])"));
  EXPECT_EQ(*f.finish(*r, r->start(request(elsewhere(https("/redirect-to?url=")) + escape(third)))).error, "blocked");
  // Back at home, it stays a matter of others.
  EXPECT_EQ(*f.finish(*r, r->start(request(elsewhere(https("/cors?url=")) + escape(https("/hello"))))).error, "blocked");
  // A password is for one server only.
  const auto& moved = f.finish(*r, r->start(request(https("/redirect-to?url=") + escape(elsewhere(https("/cors"))), "GET", {{"Authorization", "x"}})));
  EXPECT(moved.start && moved.body.find("authorization") == std::string::npos);
  std::string named = elsewhere(https("/cors"));
  named.insert(8, "user:secret@");
  EXPECT_EQ(*f.finish(*r, r->start(request(https("/redirect-to?url=") + escape(named)))).error, "blocked");
}

TEST(requests_without_cors_learn_nothing) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto load = [&](const std::string& url, const std::string& method = "GET", std::vector<HttpHeader> headers = {}) {
    StartFetch m = request(url, method, std::move(headers));
    m.mode = RequestMode::NoCors;
    return f.finish(*r, r->start(std::move(m)));
  };
  const auto got = load(elsewhere(https("/redirect-to?url=/hello")));
  EXPECT(got.start && got.start->isOpaque);
  EXPECT_EQ(*got.error, "");
  EXPECT_EQ(got.start->status, 0);
  EXPECT(got.body.empty() && got.start->url.empty() && got.start->headers.empty() && got.start->mimeType.empty() && !got.start->isRedirected);
  EXPECT_EQ(*load(elsewhere(https("/hello")), "PUT").error, "blocked");
  const auto mine = load(https("/echo"), "POST", {{"X-Mine", "1"}, {"Accept", "a/b"}});
  EXPECT(contains(mine.body, "a/b"));
  EXPECT(mine.body.find("x-mine") == std::string::npos);
}

TEST(images_and_scripts_with_cors) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto load = [&](FetchKind kind, const std::string& url) {
    return f.finish(*r, r->start(StartFetch{.kind = kind, .url = url, .mode = RequestMode::Cors, .credentials = Credentials::SameOrigin}));
  };
  EXPECT_EQ(*load(FetchKind::Image, elsewhere(https(content("image/png", kPng)))).error, "blocked");
  const auto image = load(FetchKind::Image, elsewhere(https(content("image/png", kPng, "&headers=Access-Control-Allow-Origin:%20*"))));
  EXPECT(image.start && !image.start->isOpaque);
  EXPECT_EQ(*load(FetchKind::Script, elsewhere(https(content("text/javascript", "x")))).error, "blocked");
  EXPECT(!load(FetchKind::Script, elsewhere(https("/cors?type=text/javascript"))).start->isOpaque);
}

TEST(what_was_read_without_cors_is_kept_apart) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // The server says nothing of the permission when nobody asks.
  const std::string url = elsewhere(https("/counted?key=apart&type=text/javascript&control=max-age%3D100"));
  EXPECT_EQ(f.fetch(*r, FetchKind::Script, url).body, "1");
  EXPECT_EQ(f.fetch(*r, FetchKind::Script, url).body, "1");
  StartFetch m{.kind = FetchKind::Script, .url = url, .mode = RequestMode::Cors};
  EXPECT_EQ(*f.finish(*r, r->start(std::move(m))).error, "blocked");
}

// A script of a service worker is fetched around the cache when asked: its cache mode is honoured.
TEST(scripts_honour_the_cache_mode) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string url = https("/counted?key=script-mode&type=text/javascript&control=max-age%3D1000");
  EXPECT_EQ(f.fetch(*r, FetchKind::Script, url).body, "1");
  EXPECT_EQ(f.fetch(*r, FetchKind::Script, url).body, "1");  // fresh: from the cache
  StartFetch bypass{.kind = FetchKind::Script, .url = url, .cacheMode = CacheMode::Bypass};
  EXPECT_EQ(f.finish(*r, r->start(std::move(bypass))).body, "2");
}

// importScripts() of another origin without CORS: the status and the body still reach the browser, so it can be compared.
TEST(cross_origin_scripts_without_cors_keep_their_status_and_body) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string url = elsewhere(https("/counted?key=nocors-import&type=text/javascript&control=no-store"));
  const auto got = f.finish(*r, r->start(StartFetch{.kind = FetchKind::Script, .url = url, .mode = RequestMode::NoCors}));
  EXPECT_EQ(*got.error, "");
  EXPECT_EQ(got.start->status, 200);
  EXPECT_EQ(got.body, "1");
}

TEST(servers_may_keep_things_to_themselves) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto load = [&](const std::string& base, const std::string& policy) {
    return *f.fetch(*r, FetchKind::Image, base + content("image/png", kPng, "&headers=Cross-Origin-Resource-Policy:%20" + policy)).error;
  };
  const std::string sameSite = env("TWB_TEST_TCP_ONLY"), other = elsewhere(https(""));
  EXPECT_EQ(load(https(""), "same-origin"), "");
  EXPECT_EQ(load(sameSite, "same-origin"), "blocked");
  EXPECT_EQ(load(sameSite, "same-site"), "");
  EXPECT_EQ(load(other, "same-site"), "blocked");
  EXPECT_EQ(load(other, "cross-origin"), "");
}

TEST(referrer_policies) {
  Fixture f;
  const auto r = f.open(https("/hello?q"));
  const auto referrer = [&](const std::string& url, url::ReferrerPolicy policy) {
    const std::string echo = f.finish(*r, r->start(StartFetch{.kind = FetchKind::Stylesheet, .url = url, .referrerPolicy = policy})).body;
    const size_t at = echo.find("[\"referer\", \"");
    return at == std::string::npos ? "" : echo.substr(at + 13, echo.find('"', at + 13) - at - 13);
  };
  const std::string own = https("/echo?type=text/css"), other = elsewhere(own);
  using enum url::ReferrerPolicy;
  EXPECT_EQ(referrer(own, NoReferrer), "");
  EXPECT_EQ(referrer(own, Default), https("/hello?q"));
  EXPECT_EQ(referrer(other, Default), https("/"));
  EXPECT_EQ(referrer(own, Origin), https("/"));
  EXPECT_EQ(referrer(other, SameOrigin), "");
  EXPECT_EQ(referrer(other, UnsafeUrl), https("/hello?q"));
  // A form says no more in another header.
  StartFetch m = request(https("/echo"), "POST");
  m.mode = RequestMode::NoCors;
  m.referrerPolicy = NoReferrer;
  EXPECT(contains(f.finish(*r, r->start(std::move(m))).body, R"(["origin", "null"])"));
}

TEST(pages_come_with_their_policies) {
  Fixture f;
  const auto r = f.open(https(withHeaders("content-security-policy: default-src 'self'|content-security-policy: img-src *|x-other: 1")));
  const auto& page = f.finish(*r, 0);
  EXPECT_EQ(page.start->headers.size(), 1u);
  EXPECT_EQ(page.start->headers[0].name, "Content-Security-Policy");
  EXPECT_EQ(page.start->headers[0].value, "default-src 'self', img-src *");
}

TEST(policies_hold_for_redirects) {
  Fixture f;
  const auto r = f.open(https(withHeaders("content-security-policy: script-src 'self' 'nonce-n'; connect-src " + elsewhere(https("/nowhere")) +
                                          "|content-security-policy-report-only: default-src 'none'")));
  const auto to = [](const std::string& url) { return https("/redirect-to?url=" + escape(url)); };
  const auto script = [&](const std::string& url, const std::string& nonce = "") {
    StartFetch m{.kind = FetchKind::Script, .url = url};
    m.nonce = nonce;
    return f.finish(*r, r->start(std::move(m)));
  };
  const std::string file = content("text/javascript", "x");
  EXPECT_EQ(*script(to(https(file))).error, "");
  const auto refused = script(to(elsewhere(https(file))));
  EXPECT_EQ(*refused.error, "blocked");
  EXPECT_EQ(refused.forbiddenBy, uint64_t{1});  // the other one only reports
  EXPECT_EQ(*script(to(elsewhere(https(file))), "n").error, "");
  // Where a redirect may lead is a question of the host alone.
  EXPECT_EQ(*f.fetch(*r, FetchKind::Fetch, to(https("/hello"))).error, "blocked");
  EXPECT_EQ(*f.fetch(*r, FetchKind::Fetch, to(elsewhere(https("/cors?origin=*")))).error, "");
  EXPECT_EQ(*f.fetch(*r, FetchKind::Image, to(https(content("image/png", kPng)))).error, "");
  // One from a <meta> comes on top.
  r->channel.send(AddPolicy{"img-src 'none'; report-uri /x"});
  const auto image = f.fetch(*r, FetchKind::Image, to(https(content("image/png", kPng))));
  EXPECT_EQ(image.forbiddenBy, uint64_t{4});
}

TEST(reports_say_only_so_much) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  StartFetch m = request(elsewhere(https("/echo")), "DELETE", {{"X-Mine", "1"}}, "{}");
  m.kind = FetchKind::Report;
  const auto answer = f.finish(*r, r->start(std::move(m)));
  // It was sent, and nobody hears of the answer.
  EXPECT_EQ(*answer.error, "");
  EXPECT(answer.start->isOpaque && answer.start->status == 0 && answer.body.empty());
}

TEST(redirects_of_requests_with_a_body) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto after = [&](const std::string& status, const std::string& method) {
    return f.finish(*r, r->start(request(https("/redirect-to?status=" + status + "&url=/echo"), method, {{"Content-Type", "a/b"}}, "data"))).body;
  };
  EXPECT(contains(after("307", "POST"), "\"body\": \"data\""));
  for (const char* status : {"301", "302", "303"}) {
    const std::string echo = after(status, "POST");
    EXPECT(contains(echo, "\"method\": \"GET\""));
    EXPECT(contains(echo, "\"body\": \"\""));
    EXPECT(echo.find("a/b") == std::string::npos);
  }
  EXPECT(contains(after("302", "PUT"), "\"method\": \"PUT\""));
  StartFetch m = request(https("/redirect-to?url=/echo"));
  m.redirect = RedirectMode::Error;
  EXPECT_EQ(*f.finish(*r, r->start(std::move(m))).error, "redirected");
  m = request(https("/redirect-to?url=/echo"));
  m.redirect = RedirectMode::Manual;
  const auto& manual = f.finish(*r, r->start(std::move(m)));
  EXPECT_EQ(manual.start->status, 0);
  EXPECT_EQ(manual.body, "");
  EXPECT(f.finish(*r, r->start(request(https("/redirect-to?url=/echo")))).start->isRedirected);
}

// An import of another origin (importScripts, Cors): one that allows it is answered in full, with its status and its
// body, so the service worker can compare it; one that does not allow it is blocked.
TEST(cross_origin_imports_that_allow_cors_are_answered_in_full) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string url = elsewhere(https(content("text/javascript", "x()", "&headers=Access-Control-Allow-Origin:%20*")));
  const auto got = f.finish(*r, r->start(StartFetch{.kind = FetchKind::Script, .url = url, .mode = RequestMode::Cors,
                                                     .credentials = Credentials::SameOrigin}));
  EXPECT_EQ(*got.error, "");
  EXPECT(got.start && !got.start->isOpaque);
  EXPECT_EQ(got.start->status, 200);
  EXPECT_EQ(got.body, std::string("x()"));
  const std::string plain = elsewhere(https(content("text/javascript", "x()")));
  const auto refused = f.finish(*r, r->start(StartFetch{.kind = FetchKind::Script, .url = plain, .mode = RequestMode::Cors,
                                                        .credentials = Credentials::SameOrigin}));
  EXPECT_EQ(*refused.error, "blocked");
}

TEST(scripts_from_elsewhere_must_look_like_scripts) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto load = [&](const std::string& type, bool isOwn, const std::string& more = "") {
    const std::string url = https(content(type, "x()", more));
    return *f.fetch(*r, FetchKind::Script, isOwn ? url : elsewhere(url)).error;
  };
  for (const bool isOwn : {true, false}) {
    EXPECT_EQ(load("text/javascript", isOwn), "");
    EXPECT_EQ(load("text/plain", isOwn), "");
    EXPECT_EQ(load("image/png", isOwn), "blocked");
    EXPECT_EQ(load("application/json", isOwn), isOwn ? "" : "blocked");
    EXPECT_EQ(load("text/html", isOwn), isOwn ? "" : "blocked");
  }
  EXPECT(f.fetch(*r, FetchKind::Script, elsewhere(https(content("text/javascript", "x")))).start->isOpaque);
  EXPECT(!f.fetch(*r, FetchKind::Script, https(content("text/javascript", "x"))).start->isOpaque);
}

TEST(cookies_for_scripts) {
  Fixture f;
  const auto r = f.open(https(withHeaders("set-cookie: open=1|set-cookie: hidden=1; HttpOnly")));
  const auto cookies = [&](const std::string& path = "/hello") {
    const size_t before = r->cookies.size();
    r->channel.send(GetCookies{https(path)});
    EXPECT(f.wait([&] { return r->cookies.size() > before; }));
    return r->cookies.back();
  };
  EXPECT_EQ(cookies(), "open=1");
  for (const char* c : {"mine=2", "hidden=3", "x=4; HttpOnly", "deep=5; path=/deep"}) r->channel.send(SetCookie{https("/hello"), c});
  EXPECT_EQ(cookies(), "open=1; mine=2");
  EXPECT_EQ(cookies("/deep/er"), "deep=5; open=1; mine=2");
  EXPECT(contains(f.finish(*r, r->start(request(https("/echo")))).body, "hidden=1"));
  r->channel.send(GetCookies{elsewhere(https("/hello"))});
  EXPECT(f.wait([&] { return f.misbehaved.size() == 1; }));
}

TEST(forms_are_posted) {
  Fixture f;
  f.body(https(withHeaders("set-cookie: none=1; SameSite=None; Secure|set-cookie: lax=1")));
  const auto post = [&](const std::string& initiator) {
    const NavigationId id = ++f.lastNavigation;
    Navigate m{.navigation = id, .url = https("/echo"), .initiator = initiator, .contentType = "text/form"};
    m.post.push_back(*RequestBody::of(std::string("a=1")));
    f.channel->send(std::move(m));
    EXPECT(f.wait([&] { return f.ready.contains(id); }));
    const auto r = f.addRenderer();
    f.channel->send(Deliver{id, f.lastClient});
    return f.finish(*r, 0).body;
  };
  const std::string own = post(https("/hello"));
  EXPECT(contains(own, "\"method\": \"POST\""));
  EXPECT(contains(own, "\"body\": \"a=1\""));
  EXPECT(contains(own, R"(["content-type", "text/form"])"));
  EXPECT(contains(own, "lax=1"));
  // Another site must not act in the user's name.
  const std::string other = post(elsewhere(https("/hello")));
  EXPECT(contains(other, "none=1"));
  EXPECT(other.find("lax=1") == std::string::npos);
  EXPECT(contains(other, "[\"origin\", \"" + elsewhere(https("")) + "\"]"));
}

TEST(what_is_posted_leaves_the_cache) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string url = https("/counted?key=posted&control=max-age%3D1000");
  const std::string first = f.finish(*r, r->start(request(url))).body;
  EXPECT_EQ(f.finish(*r, r->start(request(url))).body, first);
  StartFetch m = request(url);
  m.cacheMode = CacheMode::NoStore;
  EXPECT(f.finish(*r, r->start(std::move(m))).body != first);
  EXPECT_EQ(f.finish(*r, r->start(request(url))).body, first);
  f.finish(*r, r->start(request(url, "POST", {}, "x")));
  EXPECT(f.finish(*r, r->start(request(url))).body != first);
}

// ---- Documents in frames ----

namespace {

struct Frames : Fixture {
  DocumentId last = 0;
  // The end of the fetch, and the number that the document would have.
  Renderer::Result frame(Renderer& r, const std::string& url, DocumentId parent = 0, bool isOpaque = false, DocumentId from = 0) {
    StartFetch m{.kind = FetchKind::Document, .url = url, .document = from};
    m.parent = parent;
    m.frame = ++last;
    m.isOpaque = isOpaque;
    return finish(r, r.start(std::move(m)));
  }
};

}  // namespace

TEST(frames_are_of_the_same_site) {
  Frames f;
  const auto r = f.open(https("/hello"));
  EXPECT(contains(f.frame(*r, https("/echo")).body, "iframe"));
  const auto other = f.frame(*r, elsewhere(https("/hello")));
  EXPECT(!other.start && !other.error->empty());
  const auto redirected = f.frame(*r, https("/redirect-to?url=" + escape(elsewhere(https("/hello")))));
  EXPECT(!redirected.start && !redirected.error->empty());
  EXPECT(f.misbehaved.empty());
}

TEST(pages_that_do_not_want_to_be_in_frames) {
  Frames f;
  const auto r = f.open(https("/hello"));
  const auto isShown = [&](const std::string& headers) { return f.frame(*r, https(withHeaders(headers))).start.has_value(); };
  EXPECT(!isShown("x-frame-options: DENY"));
  EXPECT(isShown("x-frame-options: SAMEORIGIN"));
  EXPECT(!isShown("content-security-policy: frame-ancestors 'none'"));
  EXPECT(isShown("content-security-policy: frame-ancestors 'self'"));
  // The policy counts, and the older header does not.
  EXPECT(isShown("content-security-policy: frame-ancestors 'self'|x-frame-options: DENY"));
  // All that are around it have to be right, and one without an origin never is.
  r->channel.send(AddDocument{++f.last, 0, 0, true});
  EXPECT(!f.frame(*r, https(withHeaders("x-frame-options: SAMEORIGIN")), f.last).start);
}

TEST(frames_and_the_policy_around_them) {
  Frames f;
  const auto r = f.open(https(withHeaders("content-security-policy: frame-src " + elsewhere(https("/hello")))));
  EXPECT_EQ(*f.frame(*r, https("/hello")).error, "");
  const DocumentId inner = f.last;
  const auto refused = f.frame(*r, https("/redirect-to?url=" + escape(https("/hello"))));
  EXPECT(!refused.start);
  EXPECT_EQ(refused.forbiddenBy, uint64_t{1});
  // It has a policy of its own: none.
  EXPECT_EQ(*f.frame(*r, https("/redirect-to?url=" + escape(https("/hello"))), inner).error, "");
}

// They are asked for like documents, and count as such from then on.
TEST(workers_have_a_policy_of_their_own) {
  Frames f;
  const auto r = f.open(https(withHeaders("content-security-policy: worker-src 'self'")));
  const auto worker = [&](const std::string& url, DocumentId from = 0) {
    StartFetch m = request(url);
    m.kind = FetchKind::Worker;
    m.document = from;
    m.frame = ++f.last;
    return f.finish(*r, r->start(std::move(m)));
  };
  EXPECT_EQ(*worker(https(withHeaders("content-security-policy: connect-src 'none'"))).error, "");
  const DocumentId own = f.last;
  StartFetch m = request(https("/redirect-to?url=" + escape(https("/hello"))));
  m.document = own;
  EXPECT_EQ(f.finish(*r, r->start(std::move(m))).forbiddenBy, uint64_t{1});
  EXPECT_EQ(*f.finish(*r, r->start(request(https("/redirect-to?url=" + escape(https("/hello")))))).error, "");
  // One from it belongs to it.
  EXPECT_EQ(*worker(https("/hello"), own).error, "");
  r->channel.send(RemoveDocument{f.last});
  r->channel.send(RemoveDocument{own});
  // Never those of others, whatever these say.
  EXPECT(!worker(elsewhere(https("/cors"))).error->empty());
  EXPECT(!worker(https("/redirect-to?url=") + escape(elsewhere(https("/cors")))).error->empty());
  EXPECT(f.misbehaved.empty());
}

TEST(documents_without_an_origin) {
  Frames f;
  const auto r = f.open(https(withHeaders("set-cookie: a=1")));
  EXPECT_EQ(*f.frame(*r, https("/hello"), 0, true).error, "");
  StartFetch m = request(https("/hello"));
  m.document = f.last;
  EXPECT(!f.finish(*r, r->start(std::move(m))).error->empty());  // of another origin now
  m = request(https("/cors?origin=null"));
  m.document = f.last;
  EXPECT_EQ(*f.finish(*r, r->start(std::move(m))).error, "");
  // A policy can take the origin away, too.
  EXPECT_EQ(*f.frame(*r, https(withHeaders("content-security-policy: sandbox allow-scripts"))).error, "");
  m = request(https("/hello"));
  m.document = f.last;
  EXPECT(!f.finish(*r, r->start(std::move(m))).error->empty());
  r->channel.send(GetCookies{https("/hello"), f.last});
  EXPECT(f.wait([&] { return f.misbehaved.size() == 1; }));
}

TEST(documents_that_are_not_there) {
  const auto misbehaves = [](const std::function<void(Renderer&)>& act) {
    Frames f;
    const auto r = f.open(https("/hello"));
    f.finish(*r, 0);
    act(*r);
    r->channel.send(GetCookies{https("/hello")});
    f.wait([&] { return !f.misbehaved.empty() || !r->cookies.empty(); });
    return !f.misbehaved.empty();
  };
  EXPECT(!misbehaves([](Renderer& r) {
    r.channel.send(AddDocument{1, 0, 0});
    r.channel.send(AddDocument{2, 1, 1});
    r.channel.send(RemoveDocument{2});
    r.channel.send(RemoveDocument{2});
    r.channel.send(RemoveDocument{1});
  }));
  EXPECT(misbehaves([](Renderer& r) { r.channel.send(RemoveDocument{0}); }));
  EXPECT(misbehaves([](Renderer& r) { r.channel.send(RemoveDocument{1}); }));
  EXPECT(misbehaves([](Renderer& r) { r.channel.send(AddDocument{1, 5, 0}); }));
  EXPECT(misbehaves([](Renderer& r) { r.channel.send(AddDocument{0, 0, 0}); }));
  EXPECT(misbehaves([](Renderer& r) { r.channel.send(GetCookies{https("/"), 3}); }));
  EXPECT(misbehaves([](Renderer& r) { r.channel.send(AddPolicy{"img-src *", 3}); }));
  EXPECT(misbehaves([](Renderer& r) {
    r.channel.send(AddDocument{1, 0, 0});
    r.channel.send(AddDocument{2, 1, 1});
    r.channel.send(RemoveDocument{1});
  }));
  EXPECT(misbehaves([](Renderer& r) {
    for (DocumentId i = 1; i < 2002; ++i) r.channel.send(AddDocument{i, 0, 0});
  }));
  EXPECT(misbehaves([](Renderer& r) {
    StartFetch m{.kind = FetchKind::Image, .url = https("/hello")};
    m.document = 4;
    r.start(std::move(m));
  }));
}

TEST(documents_that_go_while_others_load) {
  Frames f;
  const auto r = f.open(https("/hello"));
  r->channel.send(AddDocument{++f.last, 0, 0});
  const DocumentId first = f.last;
  // Where a link in it leads is still loaded when it is gone.
  StartFetch m{.kind = FetchKind::Document, .url = https("/hello"), .document = first};
  m.frame = ++f.last;
  const FetchId next = r->start(std::move(m));
  StartFetch image{.kind = FetchKind::Image, .url = https("/silent"), .document = first};
  const FetchId dropped = r->start(std::move(image));
  r->channel.send(RemoveDocument{first});
  EXPECT_EQ(*f.finish(*r, next).error, "");
  EXPECT(!r->results[dropped].error);
  EXPECT(f.misbehaved.empty());
}

// ---- WebSockets ----

namespace {
std::string webSocket(std::string url) { return "ws" + url.substr(4); }
// "code reason", or "code reason: problem" if it was no clean end.
std::string endOf(Fixture& f, Renderer& r, SocketId s) {
  if (!f.wait([&] { return r.sockets[s].end.has_value(); })) return "none";
  const SocketClosed& m = *r.sockets[s].end;
  return std::to_string(m.code) + " " + m.reason + (m.isClean ? "" : ": " + m.problem);
}
}  // namespace

// The pong to a ping of the server waits behind a large message that the page has queued, and is still answered: only the
// pongs that wait are limited.
TEST(web_socket_answers_a_ping_while_a_large_message_waits) {
  Fixture f;
  const auto r = f.open(http("/hello"));
  const SocketId s = r->connect(webSocket(http("/ws")));
  auto& socket = r->sockets[s];
  EXPECT(f.wait([&] { return socket.isOpen; }));
  // The server answers "ping, then wait" with a ping of its own, whose pong it answers with "pong: are you there", and reads nothing
  // for half a second: the large message waits meanwhile.
  const std::string large(20u << 20, 'y');
  r->say(s, std::string("ping, then wait"));
  r->say(s, large);
  EXPECT(f.wait([&] { return socket.messages.size() == 2; }));
  EXPECT(std::count(socket.messages.begin(), socket.messages.end(), large) == 1);
  EXPECT(std::count(socket.messages.begin(), socket.messages.end(), std::string("pong: are you there")) == 1);
  r->channel.send(CloseSocket{s, 3001, "done"});
  EXPECT_EQ(endOf(f, *r, s), "3001 done");
}

TEST(web_socket_talks) {
  Fixture f;
  const std::string kPicture = "/content?hex=89504e470d0a1a0a";
  for (const bool isSecure : {false, true}) {
    const auto r = f.open(isSecure ? https("/hello") : http("/hello"));
    const SocketId s = r->connect(webSocket((isSecure ? https("/ws") : http("/ws")) + "?protocol=b"), {"a", "b"});
    auto& socket = r->sockets[s];
    EXPECT(f.wait([&] { return socket.isOpen; }));
    EXPECT_EQ(socket.protocol, "b");
    const std::string large(1500000, 'x');
    for (const std::string& one : {std::string("one"), std::string(), std::string("ping"), std::string("parts"), large}) r->say(s, one);
    r->say(s, std::string("\0\xFF", 2), false);
    EXPECT(f.wait([&] { return socket.messages.size() == 7; }));
    EXPECT_EQ(socket.messages[0], "one");
    EXPECT_EQ(socket.messages[1], "");
    EXPECT_EQ(socket.messages[2] == "pong: are you there" ? socket.messages[3] : socket.messages[2], "one two three");
    EXPECT(std::count(socket.messages.begin(), socket.messages.end(), large) == 1);
    EXPECT(std::count(socket.messages.begin(), socket.messages.end(), std::string("binary \0\xFF", 9)) == 1);
    EXPECT_EQ(socket.sent, 3 + 4 + 5 + large.size() + 2);
    r->channel.send(CloseSocket{s, 3001, "done"});
    EXPECT_EQ(endOf(f, *r, s), "3001 done");
    r->say(s, "too late");
    EXPECT_EQ(f.finish(*r, r->start(FetchKind::Image, isSecure ? https(kPicture) : http(kPicture))).error.value_or("none"), "");
    EXPECT(!r->closed);
  }
}

TEST(web_socket_ends) {
  Fixture f;
  const auto r = f.open(http("/hello"));
  const auto after = [&](const std::string& path, const std::string& message) {
    const SocketId s = r->connect(webSocket(http(path)));
    EXPECT(f.wait([&] { return r->sockets[s].isOpen || r->sockets[s].end; }));
    r->say(s, message);
    return endOf(f, *r, s);
  };
  EXPECT_EQ(after("/ws", "close"), "4001 enough");
  EXPECT_EQ(after("/ws", "hang up"), "1006 : the server has hung up");
  EXPECT_EQ(after("/ws?send=8100c10178", ""), "1006 : the server does not keep to the protocol");
  EXPECT_EQ(after("/ws?send=8800", ""), "1005 ");
  // Before it is open, and when the server does not care.
  SocketId s = r->connect(webSocket(http("/silent")));
  r->channel.send(CloseSocket{s, 1005, ""});
  EXPECT(endOf(f, *r, s).starts_with("1006 : "));
  s = r->connect(webSocket(http("/ws?ignores=1")));
  EXPECT(f.wait([&] { return r->sockets[s].isOpen; }));
  r->channel.send(CloseSocket{s, 1000, ""});
  EXPECT_EQ(endOf(f, *r, s), "1006 : the server does not answer");
}

TEST(web_socket_refusals) {
  Fixture f;
  const auto r = f.open(http("/hello"));
  const auto why = [&](const std::string& url, std::vector<std::string> protocols = {}) { return endOf(f, *r, r->connect(url, std::move(protocols))); };
  EXPECT_EQ(why(webSocket(http("/hello"))), "1006 : the server answered with 200");
  EXPECT_EQ(why(webSocket(http("/redirect"))), "1006 : the server answered with 302");
  EXPECT_EQ(why(webSocket(http("/raw/garbage"))), "1006 : the server does not speak HTTP");
  EXPECT_EQ(why(webSocket(http("/ws?accept=x"))), "1006 : the server has given a wrong answer to the key");
  EXPECT_EQ(why(webSocket(http("/ws")), {"a"}), "1006 : the server has not chosen a protocol");
  EXPECT_EQ(why(http("/ws")), "1006 : invalid URL");
  EXPECT_EQ(why("ws://127.0.0.1:25/"), "1006 : this port is for something else");
  EXPECT(why("ws://127.0.0.1:2/").starts_with("1006 : connection failed"));
  EXPECT(why("wss" + env("TWB_TEST_UNTRUSTED").substr(5) + "/ws").starts_with("1006 : certificate invalid"));
  const auto secure = f.open(https("/hello"));
  EXPECT_EQ(endOf(f, *secure, secure->connect("ws://example.com/")), "1006 : a secure page cannot use an insecure connection");
}

TEST(web_socket_says_who_asks) {
  Fixture f;
  const auto r = f.open(http("/content?type=text/html&headers=Set-Cookie:%20own=1"));
  const auto told = [&](const std::string& url) {
    const SocketId s = r->connect(url);
    EXPECT(f.wait([&] { return !r->sockets[s].messages.empty(); }));
    return r->sockets[s].messages.empty() ? "" : r->sockets[s].messages[0];
  };
  const std::string own = told(webSocket(http("/ws?told=1")));
  EXPECT(contains(own, "\"origin\": \"" + env("TWB_TEST_HTTP") + "\""));
  EXPECT(contains(own, "\"cookie\": \"own=1\""));
  EXPECT(contains(own, "\"sec-fetch-site\": \"same-origin\""));
  // The cookies of others are blocked.
  const std::string other = told(webSocket(elsewhere(http("/ws?told=1&headers=Set-Cookie:%20other=1"))));
  EXPECT(other.find("cookie") == std::string::npos);
  EXPECT(told(webSocket(elsewhere(http("/ws?told=1")))).find("cookie") == std::string::npos);
}

TEST(web_socket_waits_for_the_renderer) {
  Fixture f;
  const auto r = f.open(http("/hello"));
  r->acknowledge = false;
  const SocketId s = r->connect(webSocket(http("/ws")));
  EXPECT(f.wait([&] { return r->sockets[s].isOpen; }));
  for (int i = 0; i < 40; ++i) r->say(s, std::string(100000, 'x'));
  EXPECT(f.wait([&] { return r->sockets[s].messages.size() > 5; }));
  pass(f.loop, 300ms);
  EXPECT(r->sockets[s].messages.size() < 20);
}

TEST(web_sockets_of_bad_renderers) {
  Fixture f;
  const auto isCutOff = [&](RendererToNetwork m) {
    const auto r = f.open(http("/hello"));
    f.finish(*r, 0);
    const size_t before = f.misbehaved.size();
    r->channel.send(std::move(m));
    return f.wait([&] { return f.misbehaved.size() > before; });
  };
  EXPECT(isCutOff(OpenSocket{0, "ws://a/", 0}));
  EXPECT(isCutOff(OpenSocket{1, "ws://a/", 7}));
  EXPECT(isCutOff(OpenSocket{1, "ws://a/", 0, {"a\r\nCookie: b"}}));
  EXPECT(isCutOff(SendToSocket{1, true, Bytes::of("x")}));
  EXPECT(isCutOff(CloseSocket{1, 1000, ""}));
  EXPECT(isCutOff(SocketDataUsed{1, 1}));
}

TEST(files_are_sent_as_they_are_read) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  char path[] = "/tmp/twb-upload-XXXXXX";
  UniqueFd fd(::mkstemp(path));
  std::string text(3'000'000, 'x');
  text += "end";
  EXPECT_EQ(::write(fd.get(), text.data(), text.size()), static_cast<ssize_t>(text.size()));
  Content content(std::string("start"));
  content.append(Content(Content::File::of(UniqueFd(::open(path, O_RDONLY | O_CLOEXEC)))));
  content.append(std::string("!"));

  StartFetch m = request(https("/echo"), "POST");
  m.body.push_back(*RequestBody::of(content));
  m.wantsProgress = true;
  const auto& got = f.finish(*r, r->start(std::move(m)));
  EXPECT(contains(got.body, "\"body\": \"startxxx") && contains(got.body, "xend!\""));
  EXPECT_EQ(got.sent, uint64_t{3'000'009});

  // It is shorter now than when the user chose it.
  EXPECT_EQ(::ftruncate(fd.get(), 10), 0);
  EXPECT(!RequestBody::of(content));

  // What a page claims that is not so.
  StartFetch lie = request(https("/echo"), "POST");
  RequestBody body;
  body.files.push_back(UniqueFd(::open(path, O_RDONLY | O_CLOEXEC)));
  body.pieces.push_back({1, 5, 6});
  lie.body.push_back(std::move(body));
  EXPECT(contains(*f.finish(*r, r->start(std::move(lie))).error, "cannot be read"));
  ::unlink(path);

  // Another origin is asked before anybody listens to what goes there.
  StartFetch far = request(elsewhere(https("/cors?key=progress")), "POST", {}, "data");
  far.wantsProgress = true;
  EXPECT(contains(f.finish(*r, r->start(std::move(far))).body, "\"preflights\": 1"));
}

// ---- Worker hosts ----

TEST(hosted_client_loads_its_worker_script) {
  Fixture f;
  auto r = f.addHost(https("/hello"));
  // Its worker is a document of the host, and a fetch of the host is no page before.
  StartFetch m = request(https("/hello"));
  m.kind = FetchKind::Worker;
  m.document = 0;
  m.frame = 1;
  const auto& got = f.finish(*r, r->start(std::move(m)));
  EXPECT_EQ(*got.error, "");
  EXPECT(got.start && got.start->status == 200);
  EXPECT(contains(got.body, "hello"));
  EXPECT(f.misbehaved.empty());
  // A second worker of the host is answered too.
  StartFetch again = request(https("/hello"));
  again.kind = FetchKind::Worker;
  again.frame = 2;
  EXPECT_EQ(*f.finish(*r, r->start(std::move(again))).error, "");
  EXPECT(f.misbehaved.empty());
}

TEST(opaque_host_fetches_with_origin_null_and_no_cookies_or_referrer) {
  Fixture f;
  f.body(https(withHeaders("set-cookie: a=1")));
  auto r = f.addHost("data:,", true);
  // Its origin is null: a cross-origin request is answered only if the server allows all, and sends no referrer.
  const auto& ok = f.finish(*r, r->start(request(elsewhere(https("/cors?origin=*")))));
  EXPECT_EQ(*ok.error, "");
  EXPECT(contains(ok.body, R"(["origin", "null"])"));
  EXPECT(ok.body.find("\"referer\"") == std::string::npos);
  // A server that allows another origin only is refused.
  EXPECT_EQ(*f.finish(*r, r->start(request(elsewhere(https("/cors?origin=https://other.test"))))).error, "blocked");
  // Its cookies are not sent, not even with credentials: include, since the request is cross-site to it.
  StartFetch with = request(https("/cors?origin=null&credentials"));
  with.credentials = Credentials::Include;
  const auto& got = f.finish(*r, r->start(std::move(with)));
  EXPECT_EQ(*got.error, "");
  EXPECT(got.body.find("\"cookie\"") == std::string::npos);
  // The same cookie does reach its server from a page of that server, so the test means something.
  EXPECT(contains(f.body(https("/echo")), "a=1"));
  EXPECT(f.misbehaved.empty());
}

// Two clients with a page each fetch the same address at once: each gets its answer.
TEST(same_address_from_two_pages_at_once_both_answer) {
  Fixture f;
  auto a = f.open(https("/"));
  auto b = f.open(https("/"));
  const FetchId ia = a->start(request(https("/echo?same=1")));
  const FetchId ib = b->start(request(https("/echo?same=1")));
  EXPECT_EQ(*f.finish(*a, ia).error, "");
  EXPECT_EQ(*f.finish(*b, ib).error, "");
  EXPECT(f.misbehaved.empty());
}

// A page and an opaque host fetch the same address with credentials at once: both get their answers.
TEST(same_address_from_a_page_and_an_opaque_host_both_answer) {
  Fixture f;
  f.body(https(withHeaders("set-cookie: a=1")));
  auto page = f.open(https("/"));
  auto host = f.addHost("data:,", true);
  const std::string url = https("/cors?origin=null&credentials");
  StartFetch fromPage = request(url);
  fromPage.credentials = Credentials::Include;
  StartFetch fromHost = request(url);
  fromHost.credentials = Credentials::Include;
  const FetchId ip = page->start(std::move(fromPage));
  const FetchId ih = host->start(std::move(fromHost));
  EXPECT_EQ(*f.finish(*page, ip).error, "");
  EXPECT_EQ(*f.finish(*host, ih).error, "");
  EXPECT(f.misbehaved.empty());
}

// ---- Answers of service workers ----

namespace {

// The head, as the browser passes it on.
Bytes encodedHead(const ServiceResponseHead& head) {
  const auto bytes = ipc::encode(head);
  return Bytes::of(std::string(bytes.begin(), bytes.end()));
}
ServiceResponseHead answerWith(ServiceResponseType type, uint16_t status, std::vector<HttpHeader> headers = {},
                               const std::string& url = "") {
  ServiceResponseHead head;
  head.type = type;
  head.status = status;
  head.headers = std::move(headers);
  head.url = url;
  return head;
}
ServiceResponseHead basic(std::vector<HttpHeader> headers = {}, uint16_t status = 200) {
  return answerWith(ServiceResponseType::Basic, status, std::move(headers));
}
// A piece of the body that is not too long for a message.
constexpr size_t kPiece = 16 * 1024;

// Sends the body in pieces, as a page does: no more than a window's worth unacknowledged. `send` gets the bytes and
// `acknowledged` says how many pieces were used so far; `from` is the first piece that is not sent yet.
void streamPieces(Fixture& f, const std::function<void(Bytes)>& send, const std::function<size_t()>& acknowledged,
                  const std::string& body, size_t& from) {
  for (size_t at = from * kPiece; at < body.size(); at += kPiece, ++from) {
    EXPECT(f.wait([&] { return from - acknowledged() < kServiceFetchWindow; }));
    send(Bytes::of(body.substr(at, kPiece)));
  }
}

// Answers a fetch or frame with a head and body, and returns its response once it has ended.
Renderer::Result answered(Fixture& f, Renderer& r, StartFetch m, const ServiceResponseHead& head, const std::string& body) {
  m.answer.push_back(encodedHead(head));
  const FetchId id = r.start(std::move(m));
  size_t from = 0;
  streamPieces(
      f, [&](Bytes b) { r.channel.send(AnswerData{id, std::move(b)}); }, [&] { return r.answersUsed[id]; }, body, from);
  r.channel.send(AnswerEnd{id});
  return f.finish(r, id);
}
StartFetch fetchOf(const std::string& url, FetchKind kind = FetchKind::Fetch) {
  StartFetch m;
  m.kind = kind;
  m.url = url;
  return m;
}

// An opaque redirect to this address, with the status the worker gives.
ServiceResponseHead redirectTo(uint16_t status, const std::string& location) {
  ServiceResponseHead head = answerWith(ServiceResponseType::OpaqueRedirect, status);
  head.location = location;
  return head;
}

// A navigation answered with this head. Waits until it is ready or has failed.
NavigationId answeredNavigation(Fixture& f, const std::string& url, const ServiceResponseHead& head) {
  const NavigationId id = ++f.lastNavigation;
  Navigate m{.navigation = id, .url = url};
  m.answer.push_back(encodedHead(head));
  f.channel->send(std::move(m));
  EXPECT(f.wait([&] { return f.ready.contains(id) || f.failed.contains(id); }));
  return id;
}

}  // namespace

TEST(answers_replace_the_request) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // Nothing listens at this address, so the answer is all there is.
  const auto& res = answered(f, *r, fetchOf(https("/silent")), basic({{"content-type", "text/plain"}}), "answer");
  EXPECT_EQ(res.body, "answer");
  EXPECT_EQ(*res.error, "");
  EXPECT_EQ(res.start->status, 200);
  EXPECT_EQ(res.start->mimeType, "text/plain");
  EXPECT_EQ(res.start->url, https("/silent"));
  EXPECT(f.misbehaved.empty());
}

TEST(answers_of_a_head_that_names_another_address_keep_it) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto& res = answered(f, *r, fetchOf(https("/silent")), basic({{"content-type", "text/plain"}}, 200), "x");
  EXPECT_EQ(res.start->url, https("/silent"));
  auto head = basic({{"content-type", "text/plain"}});
  head.url = https("/hello");
  const auto& moved = answered(f, *r, fetchOf(https("/silent")), head, "moved");
  EXPECT_EQ(moved.start->url, https("/hello"));
  EXPECT_EQ(moved.body, "moved");
  EXPECT_EQ(*moved.error, "");
}

TEST(answers_of_every_kind_get_the_checks_of_their_kind) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string png(kPng);
  const auto image = answered(f, *r, fetchOf(https("/silent"), FetchKind::Image), basic(), png);
  EXPECT_EQ(image.start->mimeType, "image/png");
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent"), FetchKind::Image), basic(), "<p>no</p>").error, "blocked");
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent"), FetchKind::Stylesheet), basic({{"content-type", "text/plain"}}), "a{}").error,
            "blocked");
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent"), FetchKind::Stylesheet), basic({{"content-type", "text/css"}}), "a{}").error, "");
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent"), FetchKind::Script), basic({{"content-type", "image/png"}}), png).error, "blocked");
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent"), FetchKind::Script), basic({{"content-type", "text/javascript"}}), "1").error, "");
  // Another origin's HTML is blocked for scripts, but this origin's is not.
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent"), FetchKind::Script), basic({{"content-type", "text/html"}}), "1").error, "");
  EXPECT_EQ(*answered(f, *r, fetchOf(elsewhere(https("/silent")), FetchKind::Script),
                      answerWith(ServiceResponseType::Opaque, 0, {{"content-type", "text/html"}}), "1")
                 .error,
            "blocked");
  EXPECT(f.misbehaved.empty());
}

TEST(answer_types_are_checked_against_the_request) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // The error of an answer to a fetch in this mode and with this redirect handling, or "" if it is fine.
  const auto outcome = [&](RequestMode mode, RedirectMode redirect, const ServiceResponseHead& head) {
    StartFetch m = fetchOf(https("/silent"));
    m.mode = mode;
    m.redirect = redirect;
    return *answered(f, *r, std::move(m), head, "x").error;
  };
  // A response of another origin cannot answer a request for the same origin.
  EXPECT_EQ(outcome(RequestMode::SameOrigin, RedirectMode::Follow, answerWith(ServiceResponseType::Cors, 200)), "blocked");
  EXPECT_EQ(outcome(RequestMode::SameOrigin, RedirectMode::Follow, basic()), "");
  // An opaque response only answers requests without CORS.
  EXPECT_EQ(outcome(RequestMode::Cors, RedirectMode::Follow, answerWith(ServiceResponseType::Opaque, 0)), "blocked");
  EXPECT_EQ(outcome(RequestMode::Cors, RedirectMode::Follow, answerWith(ServiceResponseType::Cors, 200)), "");
  // An opaque redirect is only for requests that are not followed, and a redirect only for those that are.
  EXPECT_EQ(outcome(RequestMode::NoCors, RedirectMode::Follow, redirectTo(0, https("/hello"))), "blocked");
  EXPECT_EQ(outcome(RequestMode::NoCors, RedirectMode::Manual, redirectTo(0, https("/hello"))), "");
  auto redirected = basic();
  redirected.isRedirected = true;
  EXPECT_EQ(outcome(RequestMode::NoCors, RedirectMode::Follow, redirected), "");
  EXPECT_EQ(outcome(RequestMode::NoCors, RedirectMode::Manual, redirected), "blocked");
  EXPECT(f.misbehaved.empty());
}

TEST(answers_are_sniffed_like_responses) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
  frame.frame = 1;
  const auto& page = answered(f, *r, std::move(frame), basic(), "<!doctype html><p>hi</p>");
  EXPECT_EQ(page.start->mimeType, "text/html");
  EXPECT_EQ(*page.error, "");
  StartFetch image = fetchOf(https("/silent"), FetchKind::Image);
  EXPECT_EQ(answered(f, *r, std::move(image), basic(), std::string(kPng)).start->mimeType, "image/png");
  EXPECT(f.misbehaved.empty());
}

TEST(answers_stream_over_many_windows) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  std::string body;
  for (int i = 0; body.size() < 2 * 1024 * 1024; ++i) body += static_cast<char>('a' + i % 26) + std::string(1000, 'x');
  const auto& res = answered(f, *r, fetchOf(https("/silent")), basic({{"content-type", "text/plain"}}), body);
  EXPECT(res.body == body);
  EXPECT_EQ(*res.error, "");
  EXPECT(res.largest <= 32 * 1024);
  EXPECT(f.misbehaved.empty());
}

TEST(answers_wait_for_a_slow_reader) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  r->acknowledge = false;
  StartFetch m = fetchOf(https("/silent"));
  m.answer.push_back(encodedHead(basic({{"content-type", "application/octet-stream"}})));
  const FetchId id = r->start(std::move(m));
  const std::string piece(64 * 1024, 'p');
  size_t sent = 0;
  // Sends what the window allows: the page takes nothing yet.
  const auto fill = [&] {
    while (sent < 32 && sent - r->answersUsed[id] < kServiceFetchWindow) {
      r->channel.send(AnswerData{id, Bytes::of(piece)});
      ++sent;
    }
  };
  fill();
  pass(f.loop, 300ms);
  EXPECT(r->answersUsed[id] < 32);
  // The page reads what it has, and the answer goes on.
  r->channel.send(DataUsed{id, static_cast<uint32_t>(r->results[id].body.size())});
  r->acknowledge = true;
  EXPECT(f.wait([&] {
    fill();
    return r->answersUsed[id] == 32;
  }));
  r->channel.send(AnswerEnd{id});
  EXPECT_EQ(f.finish(*r, id).body.size(), 32 * piece.size());
  EXPECT(f.misbehaved.empty());
}

TEST(answers_of_frames_have_their_policies_and_frame_options) {
  Frames f;
  const auto r = f.open(https("/hello"));
  StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
  frame.frame = ++f.last;
  const auto& policy = answered(f, *r, std::move(frame),
                                basic({{"content-type", "text/html"}, {"content-security-policy", "img-src 'none'"}}), "<p>");
  EXPECT_EQ(*policy.error, "");
  bool hasPolicy = false;
  for (const HttpHeader& h : policy.start->headers) hasPolicy |= h.name == "Content-Security-Policy";
  EXPECT(hasPolicy);
  StartFetch denied = fetchOf(https("/silent"), FetchKind::Document);
  denied.frame = ++f.last;
  EXPECT_EQ(*answered(f, *r, std::move(denied), basic({{"content-type", "text/html"}, {"x-frame-options", "DENY"}}),
                      "<p>")
                 .error,
            "refused");
  StartFetch elsewhere_ = fetchOf(elsewhere(https("/silent")), FetchKind::Document);
  elsewhere_.frame = ++f.last;
  EXPECT_EQ(*answered(f, *r, std::move(elsewhere_), basic({{"content-type", "text/html"}}), "<p>").error, "blocked");
  EXPECT(f.misbehaved.empty());
}

TEST(answers_redirect_to_where_they_lead) {
  Frames f;
  const auto r = f.open(https("/hello"));
  // A document is followed to where the redirect leads, and a status that is no redirect counts as 302.
  for (const uint16_t status : {302, 0}) {
    StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
    frame.frame = ++f.last;
    const auto& res = answered(f, *r, std::move(frame), redirectTo(status, https("/hello")), "");
    EXPECT_EQ(*res.error, "");
    EXPECT_EQ(res.start->url, https("/hello"));
    EXPECT_EQ(res.body, "hello\n");
  }
  // A page is followed the same way.
  const NavigationId id = answeredNavigation(f, https("/silent"), redirectTo(301, https("/hello")));
  EXPECT_EQ(f.ready[id].url, https("/hello"));
  // A fetch with a manual redirect gets where it leads, if the request is for the origin of the page.
  auto manual = fetchOf(https("/x#frag"));
  manual.redirect = RedirectMode::Manual;
  const auto& fetched = answered(f, *r, std::move(manual), redirectTo(302, "/hello?x"), "");
  EXPECT_EQ(*fetched.error, "");
  EXPECT_EQ(fetched.start->status, 0);
  EXPECT_EQ(fetched.start->location, https("/hello?x#frag"));
  // A fetch that follows redirects may not be told of one it cannot see.
  EXPECT_EQ(*answered(f, *r, fetchOf(https("/silent")), redirectTo(302, https("/hello")), "").error, "blocked");
  EXPECT(f.misbehaved.empty());
}

TEST(answers_without_a_body_have_none) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto& empty = answered(f, *r, fetchOf(https("/silent")), basic({{"content-type", "text/plain"}}, 204), "not sent");
  EXPECT_EQ(empty.body, "");
  EXPECT_EQ(*empty.error, "");
  StartFetch head = fetchOf(https("/silent"));
  head.method = "HEAD";
  const auto& headed = answered(f, *r, std::move(head), basic({{"content-type", "text/plain"}}), "not sent either");
  EXPECT_EQ(headed.body, "");
  EXPECT_EQ(*headed.error, "");
  EXPECT(f.misbehaved.empty());
}

TEST(answers_that_are_opaque_keep_what_scripts_may_not_see) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string other = elsewhere(https("/silent"));
  const auto opaque = [](std::vector<HttpHeader> headers) { return answerWith(ServiceResponseType::Opaque, 200, std::move(headers)); };
  // Without wantsOpaque, nothing of it reaches the page.
  const auto& hidden = answered(f, *r, fetchOf(other), opaque({{"content-type", "image/png"}, {"x-secret", "1"}}), std::string(kPng));
  EXPECT_EQ(hidden.start->url, "");
  EXPECT(hidden.start->headers.empty());
  EXPECT_EQ(hidden.body, "");
  // With it, the address, status and type are there, with the two headers of other origins, and the body.
  StartFetch wanted = fetchOf(other);
  wanted.wantsOpaque = true;
  const auto& shown = answered(f, *r, std::move(wanted),
                               opaque({{"content-type", "image/png"}, {"x-secret", "1"}, {"x-content-type-options", "nosniff"}}),
                               std::string(kPng));
  EXPECT_EQ(shown.start->url, other);
  EXPECT(shown.start->isOpaque);
  EXPECT_EQ(shown.start->mimeType, "image/png");
  EXPECT_EQ(shown.body, std::string(kPng));
  EXPECT_EQ(shown.start->headers.size(), 2u);
  EXPECT_EQ(shown.start->headers[0].name, "Content-Type");
  EXPECT_EQ(shown.start->headers[0].value, "image/png");
  EXPECT_EQ(shown.start->headers[1].name, "X-Content-Type-Options");
  // A type that no page gets either is not shown at all, not even by a script's wish.
  StartFetch json = fetchOf(other);
  json.wantsOpaque = true;
  const auto& blocked = answered(f, *r, std::move(json), opaque({{"content-type", "application/json"}}), "{}");
  EXPECT_EQ(blocked.start->url, "");
  EXPECT_EQ(blocked.body, "");
  EXPECT_EQ(*blocked.error, "");
  EXPECT(f.misbehaved.empty());
}

TEST(document_numbers_may_come_out_of_order) {
  Frames f;
  const auto r = f.open(https("/hello"));
  const auto startAt = [&](DocumentId number) {
    StartFetch m = fetchOf(https("/hello"), FetchKind::Document);
    m.frame = number;
    return f.finish(*r, r->start(std::move(m)));
  };
  EXPECT_EQ(*startAt(3).error, "");
  EXPECT_EQ(*startAt(2).error, "");
  EXPECT_EQ(*startAt(5).error, "");
  EXPECT_EQ(*startAt(4).error, "");
  r->channel.send(RemoveDocument{2});
  EXPECT(f.misbehaved.empty());
}

TEST(document_numbers_come_once) {
  const auto misbehaves = [](const std::function<void(Renderer&, Fixture&)>& act) {
    Frames f;
    const auto r = f.open(https("/hello"));
    act(*r, f);
    r->channel.send(GetCookies{https("/hello")});
    f.wait([&] { return !f.misbehaved.empty() || !r->cookies.empty(); });
    return !f.misbehaved.empty();
  };
  const auto start = [](Renderer& r, DocumentId number) {
    StartFetch m = fetchOf(https("/hello"), FetchKind::Document);
    m.frame = number;
    r.start(std::move(m));
  };
  EXPECT(!misbehaves([&](Renderer& r, Fixture&) { start(r, 3); start(r, 2); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { start(r, 3); start(r, 2); start(r, 2); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { start(r, 3); start(r, 3); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { start(r, 0); }));
  // A number that was used up by RemoveDocument does not come back.
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    start(r, 3);
    start(r, 1);
    r.channel.send(RemoveDocument{1});
    start(r, 1);
  }));
}

// The bad answers, which the renderer may not send: each makes the renderer misbehave.
TEST(bad_answers_make_renderers_misbehave) {
  const auto misbehaves = [](const std::function<void(Renderer&, Fixture&)>& act) {
    Fixture f;
    const auto r = f.open(https("/hello"));
    act(*r, f);
    f.wait([&] { return !f.misbehaved.empty(); });
    return !f.misbehaved.empty();
  };
  // Starts a fetch with these answers, each an encoded head or other bytes.
  const auto answer = [](Renderer& r, FetchKind kind, auto... heads) {
    StartFetch m = fetchOf(https("/silent"), kind);
    (m.answer.push_back(std::move(heads)), ...);
    return r.start(std::move(m));
  };
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { r.channel.send(AnswerData{r.start(fetchOf(https("/silent"))), Bytes::of("x")}); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { r.channel.send(AnswerEnd{r.start(fetchOf(https("/silent")))}); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { r.channel.send(AnswerData{0, Bytes::of("x")}); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { r.channel.send(AnswerEnd{0}); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    answer(r, FetchKind::Fetch, encodedHead(basic()), encodedHead(basic()));
  }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { answer(r, FetchKind::Fetch, Bytes::of("garbage")); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { answer(r, FetchKind::Fetch, encodedHead(basic({}, 700))); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { answer(r, FetchKind::Fetch, encodedHead(basic({}, 99))); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    answer(r, FetchKind::Fetch, encodedHead(basic({{"x-bad", "one\r\ntwo"}})));
  }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) { answer(r, FetchKind::Report, encodedHead(basic())); }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    const FetchId id = answer(r, FetchKind::Fetch, encodedHead(basic()));
    r.channel.send(AnswerData{id, Bytes::of(std::string(kMaxServiceFetchPiece + 1, 'x'))});
  }));
  // Pieces after the end, and a second end, while the fetch still waits for its data to be read.
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    r.acknowledge = false;
    const FetchId id = answer(r, FetchKind::Fetch, encodedHead(basic()));
    r.channel.send(AnswerData{id, Bytes::of("one")});
    r.channel.send(AnswerEnd{id});
    r.channel.send(AnswerData{id, Bytes::of("two")});
  }));
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    r.acknowledge = false;
    const FetchId id = answer(r, FetchKind::Fetch, encodedHead(basic()));
    r.channel.send(AnswerData{id, Bytes::of("one")});
    r.channel.send(AnswerEnd{id});
    r.channel.send(AnswerEnd{id});
  }));
  // Without a reader, the page's frame is a download that waits; the window is then full at 16 pieces.
  EXPECT(misbehaves([&](Renderer& r, Fixture&) {
    StartFetch m = fetchOf(https("/silent"), FetchKind::Document);
    m.frame = 1;
    m.answer.push_back(encodedHead(basic({{"content-disposition", "attachment"}, {"content-type", "text/plain"}})));
    const FetchId id = r.start(std::move(m));
    for (int i = 0; i <= static_cast<int>(kServiceFetchWindow); ++i) r.channel.send(AnswerData{id, Bytes::of("p")});
  }));
}

TEST(answers_are_acknowledged_after_a_cancel) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  r->acknowledge = false;
  StartFetch m = fetchOf(https("/silent"));
  m.answer.push_back(encodedHead(basic({{"content-type", "text/plain"}})));
  const FetchId id = r->start(std::move(m));
  r->channel.send(AnswerData{id, Bytes::of("one")});
  r->channel.send(AnswerData{id, Bytes::of("two")});
  r->channel.send(CancelFetch{id});
  for (int i = 0; i < 4; ++i) r->channel.send(AnswerData{id, Bytes::of("late")});
  r->channel.send(AnswerEnd{id});
  EXPECT(f.wait([&] { return r->answersUsed[id] == 6; }));
  EXPECT(f.misbehaved.empty());
}

TEST(downloads_of_answers_are_saved_with_their_pieces) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // The frame is a download, which waits; its pieces come with it and are saved after.
  StartFetch m = fetchOf(https("/silent"), FetchKind::Document);
  m.frame = 1;
  m.answer.push_back(encodedHead(basic({{"content-disposition", "attachment; filename=a.txt"}, {"content-type", "text/plain"}})));
  const FetchId id = r->start(std::move(m));
  r->channel.send(AnswerData{id, Bytes::of("first ")});
  r->channel.send(AnswerData{id, Bytes::of("second")});
  r->channel.send(AnswerEnd{id});
  const auto& res = f.finish(*r, id);
  EXPECT_EQ(res.start->status, 204);
  EXPECT(f.wait([&] { return !f.found.empty(); }));
  EXPECT_EQ(f.save(f.found[0].ready.navigation), "first second");
  EXPECT(f.misbehaved.empty());
}

TEST(navigation_answers_wait_for_delivery_and_go_on_after_it) {
  Fixture f;
  const NavigationId id = answeredNavigation(f, https("/silent"), basic({{"content-type", "text/html"}}));
  EXPECT_EQ(f.ready[id].mimeType, "text/html");
  // Before delivery the pieces are kept, up to the window; the rest come after it.
  const std::string body = "<p>a long body";
  f.channel->send(NavigationAnswerData{id, Bytes::of(body.substr(0, 5))});
  f.channel->send(NavigationAnswerData{id, Bytes::of(body.substr(5))});
  pass(f.loop, 100ms);
  EXPECT_EQ(f.answersUsed[id], 0u);
  auto r = f.addRenderer();
  f.channel->send(Deliver{id, f.lastClient});
  f.channel->send(NavigationAnswerEnd{id});
  EXPECT_EQ(f.finish(*r, 0).body, body);
  EXPECT_EQ(f.answersUsed[id], 2u);
  EXPECT(f.misbehaved.empty());
}

TEST(navigation_answers_are_saved_with_their_pieces) {
  Fixture f;
  const NavigationId id =
      answeredNavigation(f, https("/silent"), basic({{"content-disposition", "attachment"}, {"content-type", "text/plain"}}));
  EXPECT(f.ready[id].isDownload);
  f.channel->send(NavigationAnswerData{id, Bytes::of("saved ")});
  char path[] = "/tmp/twb-answer-XXXXXX";
  const int fd = ::mkstemp(path);
  ::unlink(path);
  f.channel->send(SaveNavigation{id, UniqueFd(::fcntl(fd, F_DUPFD_CLOEXEC, 0))});
  f.channel->send(NavigationAnswerData{id, Bytes::of("later")});
  f.channel->send(NavigationAnswerEnd{id});
  EXPECT(f.wait([&] { return f.saved.contains(id); }));
  std::string out(static_cast<size_t>(::lseek(fd, 0, SEEK_END)), '\0');
  EXPECT_EQ(::pread(fd, out.data(), out.size(), 0), static_cast<ssize_t>(out.size()));
  ::close(fd);
  EXPECT_EQ(out, "saved later");
  EXPECT(f.misbehaved.empty());
}

TEST(cancelled_navigation_answers_are_ignored) {
  Fixture f;
  const NavigationId id = answeredNavigation(f, https("/silent"), basic({{"content-type", "text/html"}}));
  f.channel->send(NavigationAnswerData{id, Bytes::of("one")});
  f.channel->send(CancelNavigation{id});
  f.channel->send(NavigationAnswerData{id, Bytes::of("two")});
  f.channel->send(NavigationAnswerEnd{id});
  pass(f.loop, 100ms);
  EXPECT(f.misbehaved.empty());
  EXPECT(f.failed.empty());
}

TEST(navigation_answers_that_are_wrong_fail_the_navigation) {
  Fixture f;
  const NavigationId bad = ++f.lastNavigation;
  Navigate m{.navigation = bad, .url = https("/silent")};
  m.answer.push_back(Bytes::of("garbage"));
  f.channel->send(std::move(m));
  EXPECT(f.wait([&] { return f.failed.contains(bad); }));
  // Too many pieces before the page is delivered: the answer is wrong, so the navigation fails.
  const NavigationId id = answeredNavigation(f, https("/silent"), basic({{"content-type", "text/html"}}));
  for (int i = 0; i <= static_cast<int>(kServiceFetchWindow); ++i) f.channel->send(NavigationAnswerData{id, Bytes::of("p")});
  EXPECT(f.wait([&] { return f.failed.contains(id); }));
  EXPECT(f.misbehaved.empty());
}

TEST(answers_store_no_cookies) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const auto& res = answered(f, *r, fetchOf(https("/silent")), basic({{"content-type", "text/plain"}, {"set-cookie", "a=1"}}), "x");
  EXPECT_EQ(*res.error, "");
  for (const HttpHeader& h : res.start->headers) EXPECT(!equalsIgnoreAsciiCase(h.name, "set-cookie"));
  r->channel.send(GetCookies{https("/silent")});
  EXPECT(f.wait([&] { return !r->cookies.empty(); }));
  EXPECT_EQ(r->cookies.back(), "");
  EXPECT(f.misbehaved.empty());
}

TEST(opaque_answers_are_no_pages) {
  Frames f;
  const auto r = f.open(https("/hello"));
  // A page of another origin is not shown as a page of this one, whatever the answer says.
  StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
  frame.frame = ++f.last;
  EXPECT_EQ(*answered(f, *r, std::move(frame), answerWith(ServiceResponseType::Opaque, 0, {{"content-type", "text/html"}}), "<p>").error,
            "blocked");
  const NavigationId id =
      answeredNavigation(f, https("/silent"), answerWith(ServiceResponseType::Opaque, 0, {{"content-type", "text/html"}}));
  EXPECT(f.failed.contains(id));
  EXPECT_EQ(f.failed[id].error, "blocked");
  EXPECT(f.misbehaved.empty());
}

TEST(redirects_of_answers_are_followed_as_those_of_servers) {
  Frames f;
  const auto r = f.open(https("/hello"));
  // A script's Response.redirect is a redirect like any other, relative to the address that was asked for.
  const auto redirected = basic({{"location", "/hello"}}, 302);
  const auto& fetched = answered(f, *r, fetchOf(https("/silent")), redirected, "not sent");
  EXPECT_EQ(*fetched.error, "");
  EXPECT_EQ(fetched.start->url, https("/hello"));
  EXPECT_EQ(fetched.body, "hello\n");
  StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
  frame.frame = ++f.last;
  const auto& page = answered(f, *r, std::move(frame), redirected, "");
  EXPECT_EQ(*page.error, "");
  EXPECT_EQ(page.start->url, https("/hello"));
  EXPECT_EQ(page.body, "hello\n");
  StartFetch manual = fetchOf(https("/silent"));
  manual.redirect = RedirectMode::Manual;
  const auto& told = answered(f, *r, std::move(manual), redirected, "");
  EXPECT_EQ(*told.error, "");
  EXPECT_EQ(told.start->location, https("/hello"));
  StartFetch refused = fetchOf(https("/silent"));
  refused.redirect = RedirectMode::Error;
  EXPECT_EQ(*answered(f, *r, std::move(refused), redirected, "").error, "redirected");
  EXPECT(f.misbehaved.empty());
}

TEST(redirected_answers_send_the_method_and_body_again) {
  Frames f;
  const auto r = f.open(https("/hello"));
  // A 307 repeats the POST with its body, and the answer's own body is not sent.
  const auto redirected = basic({{"location", "/echo"}}, 307);
  StartFetch m = fetchOf(https("/silent"));
  m.method = "POST";
  m.mode = RequestMode::SameOrigin;
  m.body.push_back(*RequestBody::of(std::string("payload")));
  const auto& res = answered(f, *r, std::move(m), redirected, "answer");
  EXPECT_EQ(*res.error, "");
  EXPECT(res.body.find("\"method\": \"POST\"") != std::string::npos);
  EXPECT(res.body.find("\"body\": \"payload\"") != std::string::npos);
  StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
  frame.frame = ++f.last;
  frame.method = "POST";
  frame.body.push_back(*RequestBody::of(std::string("form")));
  const auto& page = answered(f, *r, std::move(frame), redirected, "");
  EXPECT_EQ(*page.error, "");
  EXPECT(page.body.find("\"body\": \"form\"") != std::string::npos);
  EXPECT(f.misbehaved.empty());
}

TEST(answers_keep_long_status_texts_and_addresses_that_are_no_http) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  auto long_status = basic({{"content-type", "text/plain"}});
  long_status.statusText = std::string(300, 's');
  const auto& status = answered(f, *r, fetchOf(https("/silent")), long_status, "x");
  EXPECT_EQ(*status.error, "");
  EXPECT_EQ(status.start->statusText.size(), 200u);
  // A data: address is shown as it is, while the checks stay with the address that was asked for.
  auto data = basic({{"content-type", "text/plain"}});
  data.url = "data:text/plain,hi";
  const auto& shown = answered(f, *r, fetchOf(https("/silent")), data, "x");
  EXPECT_EQ(*shown.error, "");
  EXPECT_EQ(shown.start->url, "data:text/plain,hi");
  EXPECT_EQ(shown.body, "x");
  // An address that does not parse, or that is too long, is replaced by the one that was asked for.
  auto unparsed = basic({{"content-type", "text/plain"}});
  unparsed.url = "not a url";
  EXPECT_EQ(answered(f, *r, fetchOf(https("/silent")), unparsed, "x").start->url, https("/silent"));
  auto too_long = basic({{"content-type", "text/plain"}});
  too_long.url = "data:" + std::string(network::kMaxUrlLength, 'a');
  EXPECT_EQ(answered(f, *r, fetchOf(https("/silent")), too_long, "x").start->url, https("/silent"));
  EXPECT(f.misbehaved.empty());
}

TEST(opaque_redirects_without_a_location) {
  Frames f;
  const auto r = f.open(https("/hello"));
  // A page has nowhere to go without a location.
  StartFetch frame = fetchOf(https("/silent"), FetchKind::Document);
  frame.frame = ++f.last;
  EXPECT_EQ(*answered(f, *r, std::move(frame), redirectTo(302, ""), "").error, "invalid redirect");
  // A fetch that is not followed is told of the redirect as before, without a failure.
  StartFetch manual = fetchOf(https("/silent"));
  manual.redirect = RedirectMode::Manual;
  EXPECT_EQ(*answered(f, *r, std::move(manual), redirectTo(0, ""), "").error, "");
  EXPECT(f.misbehaved.empty());
}

TEST(downloads_of_answers_end_when_the_renderer_goes_away) {
  Fixture f;
  auto r = f.open(https("/hello"));
  // The frame is a download that waits for the rest of its answer.
  StartFetch m = fetchOf(https("/silent"), FetchKind::Document);
  m.frame = 1;
  m.answer.push_back(encodedHead(basic({{"content-disposition", "attachment; filename=a.txt"}, {"content-type", "text/plain"}})));
  const FetchId id = r->start(std::move(m));
  r->channel.send(AnswerData{id, Bytes::of("first ")});
  EXPECT(f.wait([&] { return !f.found.empty(); }));
  r->channel.send(AnswerData{id, Bytes::of("second")});
  r.reset();  // no end comes from the renderer
  const NavigationId saved = f.found[0].ready.navigation;
  f.channel->send(SaveNavigation{saved, UniqueFd(::open("/dev/null", O_WRONLY | O_CLOEXEC))});
  EXPECT(f.wait([&] { return f.saved.contains(saved); }));
  EXPECT(!f.saved[saved].error.empty());
}

TEST(answer_pieces_of_a_download_that_may_not_happen_are_acknowledged) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // The sandbox forbids the download, so the pieces that come after it are used up as they come.
  StartFetch m = fetchOf(https("/silent"), FetchKind::Document);
  m.frame = 1;
  m.mayDownload = false;
  m.answer.push_back(encodedHead(basic({{"content-disposition", "attachment"}, {"content-type", "text/plain"}})));
  const FetchId id = r->start(std::move(m));
  r->channel.send(AnswerData{id, Bytes::of("one")});
  const auto& res = f.finish(*r, id);
  EXPECT_EQ(*res.error, "");
  EXPECT_EQ(res.start->status, 204);
  r->channel.send(AnswerData{id, Bytes::of("two")});
  r->channel.send(AnswerData{id, Bytes::of("three")});
  r->channel.send(AnswerEnd{id});
  EXPECT(f.wait([&] { return r->answersUsed[id] == 3; }));
  EXPECT(f.misbehaved.empty());
}

TEST(answer_pieces_after_a_failed_fetch_are_acknowledged) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  // A response of another origin fails the fetch at its head; what comes after is used up.
  StartFetch m = fetchOf(https("/silent"));
  m.mode = RequestMode::SameOrigin;
  m.answer.push_back(encodedHead(answerWith(ServiceResponseType::Cors, 200)));
  const FetchId id = r->start(std::move(m));
  EXPECT(f.wait([&] { return r->results[id].error.has_value(); }));
  EXPECT_EQ(*r->results[id].error, "blocked");
  r->channel.send(AnswerData{id, Bytes::of("one")});
  r->channel.send(AnswerData{id, Bytes::of("two")});
  r->channel.send(AnswerEnd{id});
  EXPECT(f.wait([&] { return r->answersUsed[id] == 2; }));
  EXPECT(f.misbehaved.empty());
}

TEST(navigation_answer_pieces_after_a_failed_navigation_are_ignored) {
  Fixture f;
  const NavigationId id =
      answeredNavigation(f, https("/silent"), answerWith(ServiceResponseType::Opaque, 0, {{"content-type", "text/html"}}));
  EXPECT(f.failed.contains(id));
  f.channel->send(NavigationAnswerData{id, Bytes::of("<p>")});
  f.channel->send(NavigationAnswerData{id, Bytes::of("<p>")});
  f.channel->send(NavigationAnswerEnd{id});
  pass(f.loop, 100ms);
  EXPECT_EQ(f.answersUsed[id], 0u);
  EXPECT(f.misbehaved.empty());
}

TEST(wanted_opaque_bodies_follow_their_types) {
  Frames f;
  const auto r = f.open(https("/hello"));
  const std::string other = elsewhere(https("/silent"));
  // The body that a script gets of another origin's response, as it is asked for with wantsOpaque.
  const auto wanted = [&](std::vector<HttpHeader> headers, const std::string& body) -> Renderer::Result {
    StartFetch m = fetchOf(other);
    m.wantsOpaque = true;
    return answered(f, *r, std::move(m), answerWith(ServiceResponseType::Opaque, 200, std::move(headers)), body);
  };
  // Those that a page would show as a document are never there.
  for (const char* type : {"application/json", "text/json", "application/vnd.api+json", "text/html", "text/xml", "application/xml"}) {
    EXPECT_EQ(wanted({{"content-type", type}}, "{}").body, "");
  }
  EXPECT_EQ(wanted({{"content-type", "text/plain"}, {"x-content-type-options", "nosniff"}}, "text").body, "");
  // Images, scripts and stylesheets are complete, and so is plain text without nosniff.
  EXPECT_EQ(wanted({{"content-type", "image/png"}}, std::string(kPng)).body, std::string(kPng));
  EXPECT_EQ(wanted({{"content-type", "text/javascript"}}, "1").body, "1");
  EXPECT_EQ(wanted({{"content-type", "text/css"}}, "a{}").body, "a{}");
  EXPECT_EQ(wanted({{"content-type", "text/plain"}}, "text").body, "text");
  EXPECT(f.misbehaved.empty());
}

TEST(opaque_answers_keep_the_type_that_a_page_needs) {
  Fixture f;
  const auto r = f.open(https("/hello"));
  const std::string other = elsewhere(https("/silent"));
  // What the worker gets of another origin, as it is asked for with wantsOpaque: its Content-Type is kept.
  StartFetch wanted = fetchOf(other);
  wanted.wantsOpaque = true;
  const auto& shown =
      answered(f, *r, std::move(wanted), answerWith(ServiceResponseType::Opaque, 200, {{"content-type", "text/css"}}), "a{}");
  EXPECT_EQ(shown.start->mimeType, "text/css");
  EXPECT(shown.start->isOpaque);
  EXPECT_EQ(shown.start->headers.size(), 1u);
  EXPECT_EQ(shown.start->headers[0].name, "Content-Type");
  EXPECT_EQ(shown.start->headers[0].value, "text/css");
  // The worker answers with what it has, and the page uses the stylesheet: it is of the type, though opaque.
  const auto answerSheet = [&](std::vector<HttpHeader> headers) {
    StartFetch m = fetchOf(other, FetchKind::Stylesheet);
    m.mode = ipc::RequestMode::NoCors;
    return answered(f, *r, std::move(m), answerWith(ServiceResponseType::Opaque, 200, std::move(headers)), "a{}");
  };
  const auto& sheet = answerSheet(shown.start->headers);
  EXPECT_EQ(*sheet.error, "");
  EXPECT(sheet.start && sheet.start->isOpaque);
  EXPECT_EQ(sheet.start->mimeType, "text/css");
  // Without a type it is refused, as the page would refuse it.
  EXPECT_EQ(*answerSheet({}).error, "blocked");
  // A script with nosniff needs its type too.
  const auto answerScript = [&](std::vector<HttpHeader> headers) {
    StartFetch m = fetchOf(other, FetchKind::Script);
    m.mode = ipc::RequestMode::NoCors;
    return answered(f, *r, std::move(m), answerWith(ServiceResponseType::Opaque, 200, std::move(headers)), "1");
  };
  EXPECT_EQ(*answerScript({{"x-content-type-options", "nosniff"}}).error, "blocked");
  EXPECT_EQ(*answerScript({{"content-type", "text/javascript"}, {"x-content-type-options", "nosniff"}}).error, "");
  EXPECT(f.misbehaved.empty());
}

TEST(navigation_answers_let_go_after_the_browser_is_gone) {
  Fixture f;
  // The page waits for delivery with a piece that is not used up yet, when the browser goes.
  const NavigationId id = answeredNavigation(f, https("/silent"), basic({{"content-type", "text/html"}}));
  f.channel->send(NavigationAnswerData{id, Bytes::of("<p>")});
  f.channel.reset();
  EXPECT(f.wait([&] { return !f.exited.empty(); }));
  EXPECT_EQ(f.exited, "exit status 0");
  f.exited.clear();
}
