#pragma once

#include <chrono>
#include <mutex>
#include <thread>

#include "js/vm.h"

namespace {

using Clock = std::chrono::steady_clock;

// Ends scripts that take too long.
class Watchdog {
 public:
  Watchdog() {
    std::thread([this] {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const std::lock_guard lock(mutex_);
        if (vm_ && Clock::now() > end_) vm_->terminate();
      }
    }).detach();
  }
  void watch(twb::js::VM* vm) {
    const std::lock_guard lock(mutex_);
    vm_ = vm;
    end_ = Clock::now() + std::chrono::milliseconds(50);
  }

 private:
  std::mutex mutex_;
  twb::js::VM* vm_ = nullptr;
  Clock::time_point end_;
};

}  // namespace
