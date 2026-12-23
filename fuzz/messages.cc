#include "ipc/messages.h"

// Input from any process that could be compromised.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  using namespace twb::ipc;
  if (size == 0) return 0;
  const std::span<const uint8_t> bytes(data + 1, size - 1);
  // Descriptors only need to be present; invalid ones are fine here.
  std::vector<UniqueFd> fds(data[0] >> 4);
  switch (data[0] & 3) {
    case 0: decode<RendererToGpu>(bytes, fds); break;
    case 1: decode<RendererToBrowser>(bytes, fds); break;
    case 2: decode<GpuToBrowser>(bytes, fds); break;
    case 3: decode<GpuToRenderer>(bytes, fds); break;
  }
  return 0;
}
