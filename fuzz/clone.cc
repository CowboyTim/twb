// Reads damaged copies of values, as another page could send them. What can be read
// has to give the same when it is copied again.

#include <cstdint>

#include "base/log.h"
#include "bindings/context.h"
#include "bindings/objects.h"
#include "url/url.h"
#include "watchdog.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  static auto* watchdog = new Watchdog();
  dom::Document document;
  bindings::Context c(bindings::nullClient(), document, *url::Url::parse("https://a.test/"));
  js::VM& vm = c.vm();
  vm.heap().setLimit(size_t{64} << 20);
  if (size % 4 == 0) vm.heap().setStress(13);
  watchdog->watch(&vm);
  {
    const bindings::Context::Entry entry(c);
    const js::Value v = bindings::parseClone(c, std::string(reinterpret_cast<const char*>(data), size));
    if (!vm.hasException()) {
      const std::string again = bindings::serializeClone(c, v);
      if (!vm.hasException()) {
        bindings::parseClone(c, again);
        TWB_CHECK(!vm.hasException() || vm.isTerminating());
      }
    }
    if (!vm.isTerminating()) vm.takeException();
  }
  watchdog->watch(nullptr);
  return 0;
}
