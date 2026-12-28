#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <string>
#include <thread>

#include "base/content.h"
#include "base/event_loop.h"
#include "base/form_header.h"
#include "base/sha2.h"
#include "base/strings.h"
#include "test.h"

using namespace twb;
using namespace std::chrono_literals;

namespace {

struct Pair {
  UniqueFd a, b;
  Pair() {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0) {
      a.reset(fds[0]);
      b.reset(fds[1]);
    }
  }
};

}  // namespace

TEST(strings) {
  EXPECT_EQ(toAsciiLower("AbC-9\xC4"), "abc-9\xC4");
  EXPECT(equalsIgnoreAsciiCase("Content-Type", "content-type"));
  EXPECT(!equalsIgnoreAsciiCase("a", "ab"));
  EXPECT_EQ(trimHttpSpace(" \t a b\t"), "a b");
  EXPECT_EQ(trimHttpSpace(" \t "), "");
  EXPECT(isHttpToken("X-Foo"));
  EXPECT(!isHttpToken(""));
  EXPECT(!isHttpToken("a b"));
  EXPECT(!isHttpToken("a:"));
}

TEST(loop_runs_tasks_in_order) {
  EventLoop loop;
  std::string log;
  loop.post([&] {
    log += 'a';
    loop.post([&] { log += 'c'; loop.quit(); });
  });
  loop.post([&] { log += 'b'; });
  loop.run();
  EXPECT_EQ(log, "abc");
}

TEST(loop_post_from_other_thread) {
  EventLoop loop;
  int count = 0;
  std::thread t([&] {
    for (int i = 0; i < 1000; ++i) loop.post([&] { ++count; });
    loop.post([&] { loop.quit(); });
  });
  loop.run();
  t.join();
  EXPECT_EQ(count, 1000);
}

TEST(loop_quit_before_run) {
  EventLoop loop;
  loop.quit();
  loop.run();
  EXPECT(true);
}

TEST(loop_timers_fire_in_due_order) {
  EventLoop loop;
  std::string log;
  loop.addTimer(20ms, [&] { log += 'b'; loop.quit(); });
  loop.addTimer(5ms, [&] { log += 'a'; });
  const auto cancelled = loop.addTimer(1ms, [&] { log += 'x'; });
  loop.cancelTimer(cancelled);
  loop.cancelTimer(cancelled);
  loop.run();
  EXPECT_EQ(log, "ab");
}

TEST(loop_timer_cancels_another_due_timer) {
  EventLoop loop;
  std::string log;
  EventLoop::TimerId second = 0;
  loop.addTimer(0ms, [&] { log += 'a'; loop.cancelTimer(second); });
  second = loop.addTimer(0ms, [&] { log += 'x'; });
  loop.addTimer(5ms, [&] { loop.quit(); });
  loop.run();
  EXPECT_EQ(log, "a");
}

TEST(loop_rearming_zero_timer_does_not_starve_fds) {
  EventLoop loop;
  Pair p;
  bool readable = false;
  std::function<void()> rearm = [&] { loop.addTimer(0ms, rearm); };
  rearm();
  loop.watch(p.a.get(), EPOLLIN, [&](uint32_t) { readable = true; loop.quit(); });
  EXPECT_EQ(::write(p.b.get(), "x", 1), 1);
  loop.run();
  EXPECT(readable);
}

TEST(loop_watch_removed_by_another_callback) {
  // Both are ready in the same batch; whichever runs first removes the other.
  EventLoop loop;
  Pair p, q;
  int calls = 0;
  loop.watch(p.a.get(), EPOLLIN, [&](uint32_t) { ++calls; loop.unwatch(q.a.get()); });
  loop.watch(q.a.get(), EPOLLIN, [&](uint32_t) { ++calls; loop.unwatch(p.a.get()); });
  EXPECT_EQ(::write(p.b.get(), "x", 1), 1);
  EXPECT_EQ(::write(q.b.get(), "x", 1), 1);
  loop.post([&] { loop.quit(); });
  loop.run();
  EXPECT_EQ(calls, 1);
}

TEST(loop_callback_replaces_its_own_watch) {
  EventLoop loop;
  Pair p;
  std::string log;
  const std::string captured(100, 'a');  // on the heap, so ASan sees misuse
  loop.watch(p.a.get(), EPOLLIN, [&, captured](uint32_t) {
    loop.watch(p.a.get(), EPOLLIN, [&](uint32_t) { log += 'b'; loop.unwatch(p.a.get()); loop.quit(); });
    log += captured[99];
  });
  EXPECT_EQ(::write(p.b.get(), "x", 1), 1);
  loop.run();
  EXPECT_EQ(log, "ab");
}

TEST(loop_drop_tasks_destroys_unrun_tasks) {
  EventLoop loop;
  int ran = 0;
  int destroyed = 0;
  // The deleter runs once, when the last copy of the token goes away.
  auto token = std::shared_ptr<void>(nullptr, [&](void*) { ++destroyed; });
  loop.post([&ran, token] { ++ran; });
  loop.post([&ran, token] { ++ran; });
  token.reset();
  EXPECT_EQ(destroyed, 0);
  loop.dropTasks();
  EXPECT_EQ(ran, 0);
  EXPECT_EQ(destroyed, 1);
  // Nothing is left to run: the loop only stops because of the quit posted here.
  loop.post([&] { loop.quit(); });
  loop.run();
  EXPECT_EQ(ran, 0);
}

TEST(loop_drop_tasks_drops_the_task_that_a_destroyed_task_posts) {
  EventLoop loop;
  int ran = 0;
  int destroyed = 0;
  auto token = std::shared_ptr<void>(nullptr, [&](void*) { ++destroyed; });
  // Destroying this task posts a second one, which holds the token. Dropping
  // the first task must go on and drop the second one as well.
  auto poster = std::shared_ptr<void>(nullptr, [&loop, &ran, token](void*) {
    loop.post([&ran, token] { ++ran; });
  });
  loop.post([&ran, poster = std::move(poster)] { ++ran; });
  token.reset();
  EXPECT_EQ(destroyed, 0);
  loop.dropTasks();
  EXPECT_EQ(ran, 0);
  EXPECT_EQ(destroyed, 1);
}

TEST(loop_drop_tasks_with_nothing_posted) {
  EventLoop loop;
  loop.dropTasks();
  loop.dropTasks();
  EXPECT(true);
}

TEST(form_headers_have_safe_values) {
  EXPECT(isFormHeader("Accept", "text/html, */*"));
  EXPECT(!isFormHeader("accept", "\""));
  EXPECT(!isFormHeader("accept", std::string(129, 'a')));
  EXPECT(isFormHeader("Accept-Language", "nl-BE, nl;q=0.5"));
  EXPECT(!isFormHeader("content-language", "@"));
  EXPECT(isFormHeader("Content-Type", " Text/Plain;charset=utf-8"));
  EXPECT(!isFormHeader("content-type", "application/json"));
  EXPECT(!isFormHeader("x-mine", "1"));
  EXPECT(!isFormHeader("range", "bytes=0-"));
}

TEST(sha2_of_all_lengths) {
  const auto hex = [](const std::string& s) {
    std::string out;
    for (const char c : s) {
      out += "0123456789abcdef"[static_cast<uint8_t>(c) >> 4];
      out += "0123456789abcdef"[c & 15];
    }
    return out;
  };
  EXPECT_EQ(hex(sha2(Sha2::Sha256, "")).substr(0, 24), "e3b0c44298fc1c149afbf4c8");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, "")).substr(0, 24), "38b060a751ac96384cd9327e");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, "")).substr(0, 24), "cf83e1357eefb8bdf1542850");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, "abc")).substr(0, 24), "ba7816bf8f01cfea414140de");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, "abc")).substr(0, 24), "cb00753f45a35e8bb5a03d69");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, "abc")).substr(0, 24), "ddaf35a193617abacc417349");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(55, 'a'))).substr(0, 24), "9f4390f8d30c2dd92ec9f095");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(55, 'a'))).substr(0, 24), "5d91ac7e74e62b5c728904b4");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(55, 'a'))).substr(0, 24), "b0220c772cbf6c1822e2cb38");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(56, 'b'))).substr(0, 24), "a5fc6e203a4c2b657d0d1538");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(56, 'b'))).substr(0, 24), "504bd2388c018bb5703c6dd3");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(56, 'b'))).substr(0, 24), "af5fc8e26d3a65180cc5346a");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(64, 'c'))).substr(0, 24), "52b6419d27bd7f547cee3b92");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(64, 'c'))).substr(0, 24), "7b80be1ec3de0cd4cca79d1c");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(64, 'c'))).substr(0, 24), "ce733117f9963859337176b7");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(111, 'd'))).substr(0, 24), "1ca87c53f40b66fcfb5ff3f2");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(111, 'd'))).substr(0, 24), "b9c021b6ece0e3416f6ece8c");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(111, 'd'))).substr(0, 24), "82d48d663483b21d0708eb75");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(112, 'e'))).substr(0, 24), "5cf14f5d258c33179c1d5974");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(112, 'e'))).substr(0, 24), "cb89260d637b255a794c2453");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(112, 'e'))).substr(0, 24), "eb9510e87348870a55ce5ecc");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(127, 'f'))).substr(0, 24), "d9b301b0381939fad360831a");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(127, 'f'))).substr(0, 24), "eeec43721bb22cb11425ee09");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(127, 'f'))).substr(0, 24), "5d184da198f7970b1a707014");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(128, 'g'))).substr(0, 24), "5bf1fee04a85c12d427a8ae8");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(128, 'g'))).substr(0, 24), "8ea021e5575f14ea81f29bda");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(128, 'g'))).substr(0, 24), "30194545b0447e2c3d405bf1");
  EXPECT_EQ(hex(sha2(Sha2::Sha256, std::string(1000, 'h'))).substr(0, 24), "8e9e8d4af9fc86df53d6d05b");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, std::string(1000, 'h'))).substr(0, 24), "c3316553a41c1fa78641c454");
  EXPECT_EQ(hex(sha2(Sha2::Sha512, std::string(1000, 'h'))).substr(0, 24), "3bfc27bc0ad1182b3184f41b");
  EXPECT_EQ(hex(sha2(Sha2::Sha384, "abc")),
            "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
}

TEST(contents_of_memory_and_files) {
  char path[] = "/tmp/twb-content-XXXXXX";
  UniqueFd fd(::mkstemp(path));
  EXPECT_EQ(::write(fd.get(), "0123456789", 10), ssize_t{10});
  const auto file = Content::File::of(UniqueFd(::open(path, O_RDONLY | O_CLOEXEC)));
  Content c(std::string("ab"));
  c.append(Content(file).slice(2, 5));
  c.append(std::string("yz"));
  c.append(std::string());
  EXPECT_EQ(c.size(), uint64_t{9});
  EXPECT_EQ(c.sizeInMemory(), uint64_t{4});
  EXPECT_EQ(c.parts().size(), size_t{3});
  EXPECT_EQ(*c.all(9), "ab23456yz");
  EXPECT(!c.all(8));
  EXPECT_EQ(*c.slice(1, 3).all(9), "b23");
  EXPECT_EQ(*c.slice(6, 100).all(9), "6yz");
  EXPECT(c.slice(9, 1).empty() && c.slice(100, 1).empty() && c.slice(3, 0).empty());
  char two[2];
  EXPECT(c.read(8, two) == size_t{1} && two[0] == 'z' && c.read(9, two) == size_t{0});
  c.append(c);
  EXPECT_EQ(*c.all(18), "ab23456yzab23456yz");
  EXPECT_EQ(::write(fd.get(), "more", 4), ssize_t{4});
  EXPECT(!c.all(18) && c.slice(0, 2).all(2));
  ::unlink(path);
  EXPECT(!Content::File::of(UniqueFd(::open("/dev/null", O_RDONLY | O_CLOEXEC))) && !Content::File::of(UniqueFd()));
}
