#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>

#include <limits>
#include <thread>

#include "ipc/channel.h"
#include "ipc/messages.h"
#include "ipc/request_body.h"
#include "ipc/shared_blob.h"
#include "test.h"

using namespace twb;
using namespace twb::ipc;

namespace {

enum class Color : uint8_t { Red, Green, kLast = Green };

struct Inner {
  std::vector<uint16_t> list;
  std::string text;
  template <typename V> void visit(V& v) { v(list, text); }
};
struct Ping {
  uint32_t n = 0;
  bool flag = false;
  float x = 0;
  Color color = Color::Red;
  std::vector<Inner> inner;
  template <typename V> void visit(V& v) { v(n, flag, x, color, inner); }
};
struct WithFd {
  UniqueFd fd;
  template <typename V> void visit(V& v) { v(fd); }
};
struct Big {
  std::string data;
  template <typename V> void visit(V& v) { v(data); }
};
using Message = std::variant<Ping, WithFd, Big>;
using TestChannel = Channel<Message, Message>;

struct Peers {
  EventLoop loop;
  std::vector<Message> got;
  std::string closed;
  UniqueFd raw;  // the far end
  std::unique_ptr<TestChannel> near;
  Peers() {
    auto [a, b] = createSocketPair();
    raw = std::move(b);
    near = std::make_unique<TestChannel>(
        loop, std::move(a), [this](Message m) { got.push_back(std::move(m)); },
        [this](std::string_view reason) { closed = reason; });
  }
  void turn() { for (int i = 0; i < 4; ++i) loop.runPending(); }
};

}  // namespace

TEST(roundtrip) {
  Ping p{7, true, 1.5f, Color::Green, {{{1, 2, 3}, "abc"}, {}}};
  const auto out = decode<Message>(encode<Message>(p));
  EXPECT(out && std::holds_alternative<Ping>(*out));
  if (!out) return;
  const Ping& q = std::get<Ping>(*out);
  EXPECT_EQ(q.n, 7u);
  EXPECT(q.flag && q.color == Color::Green && q.x == 1.5f);
  EXPECT_EQ(q.inner.size(), 2u);
  EXPECT_EQ(q.inner[0].text, "abc");
  EXPECT_EQ(q.inner[0].list[2], 3);
}

TEST(rejects_every_truncation_and_extra_bytes) {
  auto bytes = encode<Message>(Ping{7, true, 1.5f, Color::Green, {{{1, 2, 3}, "abc"}}});
  for (size_t n = 0; n < bytes.size(); ++n) {
    EXPECT(!decode<Message>(std::span(bytes).first(n)));
  }
  bytes.push_back(0);
  EXPECT(!decode<Message>(bytes));
}

TEST(rejects_invalid_values) {
  const auto good = encode<Message>(Ping{});
  // Layout: index 4, n 4, flag 1, x 4, color 1, count 4.
  const auto with = [&](size_t at, std::initializer_list<uint8_t> v) {
    auto b = good;
    std::copy(v.begin(), v.end(), b.begin() + static_cast<long>(at));
    return decode<Message>(b).has_value();
  };
  EXPECT(with(8, {1}));
  EXPECT(!with(0, {3}));                       // unknown message
  EXPECT(!with(8, {2}));                       // bool
  EXPECT(!with(9, {0, 0, 0xC0, 0x7F}));        // NaN
  EXPECT(!with(9, {0, 0, 0x80, 0x7F}));        // infinity
  EXPECT(!with(13, {2}));                      // enum
  EXPECT(!with(14, {0xFF, 0xFF, 0xFF, 0xFF})); // count far beyond the input
}

TEST(fd_count_must_match) {
  std::vector<UniqueFd> none;
  EXPECT(!decode<Message>(std::vector<uint8_t>{1, 0, 0, 0}, none));
  std::vector<UniqueFd> one;
  one.emplace_back(::open("/dev/null", O_RDONLY | O_CLOEXEC));
  const auto ping = encode<Message>(Ping{});
  EXPECT(!decode<Message>(ping, one));
}

TEST(channel_delivers_in_order_with_fds) {
  Peers p;
  TestChannel far(p.loop, std::move(p.raw), [](Message) {}, [](std::string_view) {});
  // More than the socket buffer holds, so part of it is queued.
  for (uint32_t i = 0; i < 500; ++i) far.send(Big{std::string(5000, 'a') + std::to_string(i)});
  far.send(WithFd{UniqueFd(::open("/dev/null", O_RDONLY | O_CLOEXEC))});
  for (int i = 0; i < 300 && p.got.size() < 501; ++i) p.loop.runPending();
  EXPECT_EQ(p.got.size(), 501u);
  if (p.got.size() != 501) return;
  for (uint32_t i = 0; i < 500; ++i) {
    EXPECT(std::get<Big>(p.got[i]).data.ends_with("a" + std::to_string(i)));
  }
  EXPECT(::fcntl(std::get<WithFd>(p.got[500]).fd.get(), F_GETFD) == FD_CLOEXEC);
}

TEST(channel_reports_peer_exit_after_its_last_message) {
  Peers p;
  const auto bytes = encode<Message>(Ping{});
  EXPECT(::send(p.raw.get(), bytes.data(), bytes.size(), 0) > 0);
  p.raw.reset();
  p.turn();
  EXPECT_EQ(p.got.size(), 1u);
  EXPECT_EQ(p.closed, "closed by peer");
  p.near->send(Ping{});  // ignored
}

TEST(channel_closes_on_garbage) {
  Peers p;
  EXPECT(::send(p.raw.get(), "\xFFgarbage", 8, 0) > 0);
  p.turn();
  EXPECT_EQ(p.closed, "malformed message");

  Peers q;
  const std::vector<char> big(kMaxMessageSize + 1);
  EXPECT(::send(q.raw.get(), big.data(), big.size(), 0) > 0);
  q.turn();
  EXPECT_EQ(q.closed, "oversized message");
}

TEST(channel_gives_up_on_a_peer_that_never_reads) {
  Peers p;
  for (int i = 0; i < 10000; ++i) p.near->send(Big{std::string(1000, 'x')});
  EXPECT_EQ(p.closed, "");
  p.turn();
  EXPECT_EQ(p.closed, "cannot send");
}

TEST(channel_that_waits_loses_nothing) {
  Peers p;
  p.near->waitWhenFull();
  std::thread reader([fd = p.raw.get()] {
    std::vector<uint8_t> bytes(kMaxMessageSize);
    std::vector<UniqueFd> none;
    for (uint32_t i = 0; i < 10000;) {
      const ssize_t n = ::recv(fd, bytes.data(), bytes.size(), 0);
      if (n <= 0) {
        std::this_thread::yield();
        continue;
      }
      const auto m = decode<Message>(std::span(bytes).first(static_cast<size_t>(n)), none);
      EXPECT(m && std::get<Big>(*m).data == std::to_string(i));
      ++i;
    }
  });
  for (uint32_t i = 0; i < 10000; ++i) p.near->send(Big{std::to_string(i)});
  while (p.near->queued() > 0) p.loop.runPending();
  reader.join();
  p.turn();
  EXPECT_EQ(p.closed, "");
}

TEST(channel_destroyed_by_its_handler) {
  EventLoop loop;
  auto [a, b] = createSocketPair();
  std::unique_ptr<TestChannel> channel;
  int calls = 0;
  channel = std::make_unique<TestChannel>(
      loop, std::move(a), [&](Message) { ++calls; channel.reset(); }, [&](std::string_view) { ++calls; });
  const auto bytes = encode<Message>(Ping{});
  for (int i = 0; i < 2; ++i) EXPECT(::send(b.get(), bytes.data(), bytes.size(), 0) > 0);
  loop.runPending();
  loop.runPending();
  EXPECT_EQ(calls, 1);
}

TEST(shared_blob) {
  const std::string text(100000, 'z');
  const auto bytes = std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size());
  SharedBlob blob = SharedBlob::create(bytes);
  const auto map = blob.map(1 << 20);
  EXPECT(map && map->bytes().size() == text.size() && map->bytes()[99999] == 'z');
  EXPECT(!blob.map(99999));
  EXPECT(::write(blob.fd.get(), "x", 1) < 0);
  EXPECT(::mmap(nullptr, 1, PROT_WRITE, MAP_SHARED, blob.fd.get(), 0) == MAP_FAILED);
  blob.size += 1;
  EXPECT(!blob.map(1 << 20));
  EXPECT(SharedBlob::create({}).map(0).has_value());
}

TEST(shared_blob_must_be_sealed) {
  SharedBlob open{UniqueFd(::memfd_create("t", MFD_CLOEXEC | MFD_ALLOW_SEALING)), 4};
  EXPECT(::ftruncate(open.fd.get(), 4) == 0);
  EXPECT(!open.map(100));
  EXPECT(::fcntl(open.fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) == 0);
  EXPECT(!open.map(100));  // still writable
  SharedBlob file{UniqueFd(::open("/proc/self/exe", O_RDONLY | O_CLOEXEC)), 4};
  EXPECT(!file.map(100));
}

TEST(waiting_for_an_answer_keeps_the_other_messages) {
  Peers p;
  TestChannel far(p.loop, std::move(p.raw), [](Message) {}, [](std::string_view) {});
  far.send(Ping{1});
  far.send(Ping{2});
  far.send(Big{"answer"});
  far.send(Ping{3});
  const auto answer = p.near->waitFor<Big>();
  EXPECT(answer && answer->data == "answer");
  EXPECT(p.got.empty());
  far.send(Ping{4});
  p.turn();
  p.turn();
  EXPECT_EQ(p.got.size(), size_t{4});
  for (size_t i = 0; i < p.got.size(); ++i) EXPECT_EQ(std::get<Ping>(p.got[i]).n, static_cast<uint32_t>(i + 1));
}

TEST(waiting_ends_without_an_answer) {
  Peers p;
  EXPECT(!p.near->waitFor<Big>(std::chrono::milliseconds(20)));
  const auto ping = encode<Message>(Ping{5});
  EXPECT(::send(p.raw.get(), ping.data(), ping.size(), 0) > 0);
  p.raw.reset();
  EXPECT(!p.near->waitFor<Big>());
  EXPECT_EQ(p.closed, "");
  for (int i = 0; i < 4; ++i) p.turn();
  EXPECT_EQ(p.got.size(), size_t{1});
  EXPECT_EQ(p.closed, "closed by peer");
}

TEST(handlers_can_wait_too) {
  Peers p;
  std::vector<uint32_t> got;
  std::string answer;
  auto [a, b] = createSocketPair();
  std::unique_ptr<TestChannel> near;
  near = std::make_unique<TestChannel>(
      p.loop, std::move(a),
      [&](Message m) {
        got.push_back(std::get<Ping>(m).n);
        if (got.size() == 1) answer = near->waitFor<Big>().value_or(Big{}).data;
      },
      [](std::string_view) {});
  TestChannel far(p.loop, std::move(b), [](Message) {}, [](std::string_view) {});
  for (uint32_t i = 1; i <= 3; ++i) far.send(Ping{i});
  far.send(Big{"x"});
  for (int i = 0; i < 4; ++i) p.turn();
  EXPECT_EQ(answer, "x");
  EXPECT(got == (std::vector<uint32_t>{1, 2, 3}));
}

TEST(bodies_of_requests) {
  Content all(std::string("form"));
  std::vector<std::string> paths;
  for (int i = 0; i < 100; ++i) {
    char path[] = "/tmp/twb-body-XXXXXX";
    const UniqueFd fd(::mkstemp(path));
    const std::string text = std::to_string(i) + std::string(static_cast<size_t>(i), '.');
    EXPECT_EQ(::write(fd.get(), text.data(), text.size()), static_cast<ssize_t>(text.size()));
    paths.push_back(path);
    all.append(Content(Content::File::of(UniqueFd(::open(path, O_RDONLY | O_CLOEXEC)))));
    all.append(std::string("|"));
  }
  auto body = RequestBody::of(all);
  // The small ones have been copied, as a message takes only so many.
  EXPECT(body && body->files.size() == 64 && body->files.size() <= kMaxMessageFds);
  const auto back = body->take();
  EXPECT(back && *back->all(1 << 20) == *all.all(1 << 20));
  for (const std::string& p : paths) ::unlink(p.c_str());

  EXPECT(RequestBody::of({})->take()->empty());
  EXPECT(!RequestBody::of(std::string(kMaxRequestBody + 1, 'x')));
  for (const RequestBody::Piece piece : {RequestBody::Piece{0, 0, 3}, {0, 3, 1}, {0, ~uint64_t{0}, 2}, {1, 0, 1}, {0, 1, ~uint64_t{0}}}) {
    RequestBody lie = std::move(*RequestBody::of(std::string("ab")));
    lie.pieces[0] = piece;
    EXPECT(!lie.take());
  }
}

TEST(clipboard_messages_round_trip) {
  const auto asked = decode<RendererToBrowser>(encode<RendererToBrowser>(AskClipboard{42}));
  EXPECT(asked && std::holds_alternative<AskClipboard>(*asked));
  if (asked) EXPECT_EQ(std::get<AskClipboard>(*asked).request, 42u);
  const auto answer = decode<BrowserToRenderer>(encode<BrowserToRenderer>(ClipboardAnswer{7, true, "some text"}));
  EXPECT(answer && std::holds_alternative<ClipboardAnswer>(*answer));
  if (answer) {
    const ClipboardAnswer& a = std::get<ClipboardAnswer>(*answer);
    EXPECT(a.request == 7 && a.isAllowed && a.text == "some text");
  }
  const auto none = decode<BrowserToRenderer>(encode<BrowserToRenderer>(ClipboardAnswer{8, false, ""}));
  EXPECT(none && !std::get<ClipboardAnswer>(*none).isAllowed);
  // A question has a kind that the browser knows; any other is refused.
  const auto kinds = encode<RendererToBrowser>(AskUser{1, static_cast<QuestionKind>(QuestionKind::Clipboard)});
  EXPECT(decode<RendererToBrowser>(kinds));
  EXPECT(!decode<RendererToBrowser>(encode<RendererToBrowser>(AskUser{1, static_cast<QuestionKind>(5)})));
}

TEST(service_worker_messages_come_back_as_they_were) {
  RegistrationInfo info{.id = 3, .scope = "https://a.test/", .active = {{.id = 9, .registration = 3, .stage = ServiceWorkerStage::Activated, .url = "https://a.test/sw.js"}}};
  const auto list = encode<std::vector<RegistrationInfo>>({info});
  const auto answer = decode<BrowserToRenderer>(encode<BrowserToRenderer>(
      ServiceWorkerAnswer{.request = 5, .registrations = Bytes::of(std::string(list.begin(), list.end())), .value = true}));
  EXPECT(answer && std::holds_alternative<ServiceWorkerAnswer>(*answer));
  if (!answer) return;
  const std::string bytes = std::get<ServiceWorkerAnswer>(*answer).registrations.take(kMaxServiceWorkerList).value_or("");
  const auto back = decode<std::vector<RegistrationInfo>>({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
  EXPECT(back && back->size() == 1 && back->at(0).active.size() == 1 && back->at(0).active[0].id == 9 && back->at(0).scope == info.scope);
  // A stage that there is not is refused.
  info.active[0].stage = static_cast<ServiceWorkerStage>(4);
  EXPECT(!decode<RegistrationInfo>(encode(info)));
}
