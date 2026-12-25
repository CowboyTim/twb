#include <algorithm>
#include <span>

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
    const gpu::DrawList list = compositor.compose(100, 100);
    uint32_t batches = 0, quads = 0;
    for (const gpu::Pass& pass : list.passes) {
      TWB_CHECK(pass.first == batches);
      batches += pass.count;
      const bool isCanvas = pass.target == gpu::Pass::kCanvas;
      TWB_CHECK(isCanvas || pass.target < list.targets.size());
      for (const gpu::Batch& b : std::span(list.batches).subspan(pass.first, pass.count)) {
        TWB_CHECK(b.first == quads);
        quads += b.count;
        for (const gpu::TextureId id : {b.texture, b.backdrop}) {
          if (!(id & gpu::kTargetBit) || id == gpu::Pass::kCanvas) continue;
          TWB_CHECK((id & ~gpu::kTargetBit) < list.targets.size() && (id & ~gpu::kTargetBit) != pass.target);
        }
        for (const gpu::Quad& q : std::span(list.quads).subspan(b.first, b.count)) {
          TWB_CHECK(std::max({q.transform, q.shape, q.paint, q.clips}) < list.data.size());
          // Nothing may escape the area given to this surface.
          const gfx::Rect& c = q.clip;
          TWB_CHECK(!isCanvas || c.empty() || (c.x >= 10 && c.y >= 10 && c.right() <= 90 && c.bottom() <= 90));
        }
      }
    }
    TWB_CHECK(batches == list.batches.size() && quads == list.quads.size());
  }
  return 0;
}
