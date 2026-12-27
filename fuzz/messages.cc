#include <fcntl.h>

#include "ipc/messages.h"
#include "ipc/request_body.h"

// Input from any process that could be compromised.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  using namespace twb::ipc;
  if (size == 0) return 0;
  const std::span<const uint8_t> bytes(data + 1, size - 1);
  // Descriptors only need to be present; invalid ones are fine here.
  std::vector<UniqueFd> fds(data[0] >> 4);
  if ((data[0] & 12) == 12) {
    // What is to be sent, with files that are there.
    for (UniqueFd& fd : fds) fd = UniqueFd(::open(data[0] & 1 ? "/proc/self/exe" : "/dev/null", O_RDONLY | O_CLOEXEC));
    if (auto body = decode<RequestBody>(bytes, fds)) {
      if (const auto content = body->take()) {
        char some[100];
        (void)content->read(content->size() / 2, some);
        (void)content->slice(1, content->size()).all(1000);
      }
    }
    return 0;
  }
  switch (data[0] & 3) {
    case 0: decode<RendererToGpu>(bytes, fds); break;
    case 1: decode<RendererToBrowser>(bytes, fds); break;
    case 2: decode<GpuToBrowser>(bytes, fds); break;
    case 3: decode<GpuToRenderer>(bytes, fds); break;
  }
  return 0;
}
