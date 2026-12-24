#include <cstdint>

#include "js/vm.h"
#include "watchdog.h"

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
