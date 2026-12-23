#include "net/alt_svc.h"

#include <cstdint>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::net;
  const std::string_view value(reinterpret_cast<const char*>(data), size);
  if (const auto header = parseAltSvc(value)) {
    if (header->clear != header->services.empty()) std::abort();
    for (const AltService& s : header->services) {
      if (s.protocol.empty() || s.port == 0) std::abort();
    }
  }
  AltSvcCache cache;
  cache.update("o", 443, value, {});
  return 0;
}
