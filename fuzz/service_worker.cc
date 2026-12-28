// Reads damaged records of service worker registrations. Whatever decodes is
// written again the same way, and that decodes to the same thing.

#include <cstdint>
#include <string>
#include <string_view>

#include "base/log.h"
#include "browser/service_worker_store.h"

using namespace twb;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  setLogLevel(LogLevel::Fatal);
  const std::string_view input(reinterpret_cast<const char*>(data), size);
  const auto record = browser::ServiceWorkerStore::decode(input);
  if (!record) return 0;
  const std::string text = browser::ServiceWorkerStore::encode(*record);
  const auto again = browser::ServiceWorkerStore::decode(text);
  TWB_CHECK(again && browser::ServiceWorkerStore::encode(*again) == text);
  return 0;
}
