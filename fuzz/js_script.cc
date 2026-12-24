#include <chrono>
#include <cstdint>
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

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static auto* watchdog = new Watchdog();
  twb::js::VM vm;
  vm.heap().setLimit(size_t{64} << 20);
  // Collects all the time for some of them, to find values that are not kept alive.
  if (size % 4 == 0) vm.heap().setStress(13);
  watchdog->watch(&vm);
  vm.runScriptUtf8({reinterpret_cast<const char*>(data), size}, "fuzz");
  if (!vm.isTerminating()) {
    vm.takeException();
    vm.runJobs();
  }
  watchdog->watch(nullptr);
  return 0;
}
