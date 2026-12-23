#include "../tests/gpu/fake_textures.h"
#include "gpu/compositor.h"
#include "ipc/serialize.h"

// A frame as a renderer would send it. The first byte says how many bytes the
// first of two frames has, to cover resources that outlive a frame.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  if (size == 0) return 0;
  const std::span<const uint8_t> all(data + 1, size - 1);
  const size_t split = std::min<size_t>(size_t{data[0]} * 4, all.size());

  gpu::FakeTextures textures;
  gpu::Compositor compositor(textures);
  compositor.addSurface(gpu::Compositor::kRoot);
  compositor.addSurface(1);
  gfx::Frame root;
  root.items.push_back(gfx::EmbedSurface{1, {10, 10, 80, 80}});
  TWB_CHECK(compositor.submit(gpu::Compositor::kRoot, std::move(root)));
  for (const auto part : {all.first(split), all.subspan(split)}) {
    auto frame = ipc::decode<gfx::Frame>(part);
    if (!frame || !compositor.submit(1, std::move(*frame))) continue;
    for (const gpu::Quad& q : compositor.compose(100, 100).quads) {
      // Nothing may escape the area given to this surface.
      TWB_CHECK(q.clip.x >= 10 && q.clip.y >= 10 && q.clip.right() <= 90 && q.clip.bottom() <= 90);
    }
  }
  return 0;
}
