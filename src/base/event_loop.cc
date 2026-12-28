#include "base/event_loop.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>

#include "base/log.h"

namespace twb {

EventLoop::EventLoop()
    : epoll_(::epoll_create1(EPOLL_CLOEXEC)), wake_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
  TWB_CHECK(epoll_ && wake_) << std::strerror(errno);
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.u64 = 0;
  TWB_CHECK(::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, wake_.get(), &ev) == 0)
      << std::strerror(errno);
}

EventLoop::~EventLoop() = default;

void EventLoop::wake() {
  const uint64_t one = 1;
  // EAGAIN means the counter is already non-zero, which wakes the loop too.
  [[maybe_unused]] ssize_t n = ::write(wake_.get(), &one, sizeof one);
}

void EventLoop::post(Task task) {
  {
    std::lock_guard lock(mutex_);
    posted_.push_back(std::move(task));
  }
  wake();
}

void EventLoop::dropTasks() {
  for (;;) {
    // Swap under the lock, then destroy outside it: a destructor may call post(),
    // which takes the same lock, and destroying tasks in posted_ would change it.
    std::vector<Task> tasks;
    {
      std::lock_guard lock(mutex_);
      tasks.swap(posted_);
    }
    if (tasks.empty()) return;
    tasks.clear();  // a task posted by one of these is picked up by the next pass
  }
}

void EventLoop::quit() {
  {
    std::lock_guard lock(mutex_);
    quit_ = true;
  }
  wake();
}

EventLoop::TimerId EventLoop::addTimer(std::chrono::milliseconds delay, Task task) {
  const TimerId id = nextId_++;
  const auto due = Clock::now() + std::max(delay, std::chrono::milliseconds(0));
  timers_.emplace(std::pair{due, id}, std::move(task));
  timerDue_.emplace(id, due);
  return id;
}

void EventLoop::cancelTimer(TimerId id) {
  const auto it = timerDue_.find(id);
  if (it == timerDue_.end()) return;
  timers_.erase({it->second, id});
  timerDue_.erase(it);
}

void EventLoop::watch(int fd, uint32_t events, FdCallback callback) {
  const auto old = watches_.find(fd);
  const bool existed = old != watches_.end();
  if (existed) watchFds_.erase(old->second.id);

  // A fresh id per watch means events queued for an earlier one are dropped.
  const uint64_t id = nextId_++;
  epoll_event ev{};
  ev.events = events;
  ev.data.u64 = id;
  TWB_CHECK(::epoll_ctl(epoll_.get(), existed ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &ev) == 0)
      << "fd " << fd << ": " << std::strerror(errno);
  watches_.insert_or_assign(fd, Watch{id, std::make_shared<FdCallback>(std::move(callback))});
  watchFds_.emplace(id, fd);
}

void EventLoop::unwatch(int fd) {
  const auto it = watches_.find(fd);
  if (it == watches_.end()) return;
  ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, fd, nullptr);
  watchFds_.erase(it->second.id);
  watches_.erase(it);
}

void EventLoop::runPosted() {
  std::vector<Task> tasks;
  {
    std::lock_guard lock(mutex_);
    tasks.swap(posted_);
  }
  for (Task& task : tasks) task();
}

void EventLoop::runTimers() {
  // Timers added by these callbacks wait for the next iteration, so that a
  // zero-delay timer that re-arms itself cannot starve file descriptors.
  const auto now = Clock::now();
  const TimerId limit = nextId_;
  auto it = timers_.begin();
  while (it != timers_.end() && it->first.first <= now) {
    if (it->first.second >= limit) {
      ++it;
      continue;
    }
    Task task = std::move(it->second);
    timerDue_.erase(it->first.second);
    timers_.erase(it);
    task();
    it = timers_.begin();  // the callback may have changed the map
  }
}

int EventLoop::nextTimeoutMs() {
  if (timers_.empty()) return -1;
  const auto left = timers_.begin()->first.first - Clock::now();
  const auto ms = std::chrono::ceil<std::chrono::milliseconds>(left).count();
  return static_cast<int>(std::clamp<int64_t>(ms, 0, std::numeric_limits<int>::max()));
}

bool EventLoop::iterate(int timeoutMs) {
  {
    std::lock_guard lock(mutex_);
    if (quit_) {
      quit_ = false;
      return false;
    }
  }
  std::array<epoll_event, 64> events;
  const int n =
      ::epoll_wait(epoll_.get(), events.data(), static_cast<int>(events.size()), timeoutMs);
  TWB_CHECK(n >= 0 || errno == EINTR) << std::strerror(errno);
  for (int i = 0; i < n; ++i) {
    // epoll_event is packed, so copy its fields instead of referring to them.
    const uint64_t id = events[static_cast<size_t>(i)].data.u64;
    const uint32_t ready = events[static_cast<size_t>(i)].events;
    if (id == 0) {
      uint64_t count;
      [[maybe_unused]] ssize_t r = ::read(wake_.get(), &count, sizeof count);
      continue;
    }
    const auto fd = watchFds_.find(id);
    if (fd == watchFds_.end()) continue;
    // Keeps the callback alive if it removes its own watch.
    const auto callback = watches_.at(fd->second).callback;
    (*callback)(ready);
  }
  runTimers();
  runPosted();
  return true;
}

void EventLoop::run() {
  while (iterate(nextTimeoutMs())) {
  }
}

}  // namespace twb
