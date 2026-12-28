#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/unique_fd.h"

namespace twb {

// Single-threaded epoll loop with tasks and timers. Every method except post()
// and quit() must be called on the thread that runs the loop.
//
// Callbacks may freely add, change or remove watches and timers, including
// their own.
class EventLoop {
 public:
  using Clock = std::chrono::steady_clock;
  using Task = std::function<void()>;
  using FdCallback = std::function<void(uint32_t events)>;
  using TimerId = uint64_t;  // never 0

  EventLoop();
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  // Runs until quit(). A quit() that came before run() makes it return at once.
  void run();
  void quit();

  // For embedding in another loop: fd() becomes readable when posted tasks or
  // watches are ready, and runPending() handles those without blocking. It
  // returns false once quit() was called. Timers do not make fd() readable.
  int fd() const { return epoll_.get(); }
  bool runPending() { return iterate(0); }

  // Runs the task on a later iteration, in posting order. Thread-safe.
  void post(Task task);
  // Destroys the posted tasks that have not run, without running them, for an
  // owner that is going away. Destroying a task may post another, and that one
  // is dropped too. Must be called on the thread that runs the loop.
  void dropTasks();

  TimerId addTimer(std::chrono::milliseconds delay, Task task);
  void cancelTimer(TimerId id);  // unknown or fired ids are ignored

  // Watches fd for EPOLLIN/EPOLLOUT, replacing any earlier watch on it. The
  // caller must unwatch() before closing fd.
  void watch(int fd, uint32_t events, FdCallback callback);
  void unwatch(int fd);

 private:
  struct Watch {
    uint64_t id;
    std::shared_ptr<FdCallback> callback;
  };

  bool iterate(int timeoutMs);
  void wake();
  void runPosted();
  void runTimers();
  int nextTimeoutMs();

  UniqueFd epoll_;
  UniqueFd wake_;
  uint64_t nextId_ = 1;  // 0 marks the wake-up fd
  std::unordered_map<int, Watch> watches_;
  std::unordered_map<uint64_t, int> watchFds_;
  std::map<std::pair<Clock::time_point, TimerId>, Task> timers_;
  std::unordered_map<TimerId, Clock::time_point> timerDue_;

  std::mutex mutex_;  // guards the two below
  std::vector<Task> posted_;
  bool quit_ = false;
};

}  // namespace twb
