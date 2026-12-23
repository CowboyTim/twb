#include "gfx/display_list.h"

#include "ipc/serialize.h"

namespace twb::gfx {
namespace {
constexpr size_t kMaxFrameBytes = 256u << 20;
}

ipc::SharedBlob packFrame(Frame frame) {
  return ipc::SharedBlob::create(ipc::encode(std::move(frame)));
}

std::optional<Frame> unpackFrame(const ipc::SharedBlob& blob) {
  const auto map = blob.map(kMaxFrameBytes);
  if (!map) return std::nullopt;
  return ipc::decode<Frame>(map->bytes());
}

}  // namespace twb::gfx
