#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <string>
#include <thread>

#include "base/event_loop.h"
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
