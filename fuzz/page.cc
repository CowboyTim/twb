#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>

#include "base/log.h"
#include "renderer/page.h"

// An HTML document with its styles, as a hostile site would send it, through
// parsing, layout, painting and some input.

namespace {

using namespace twb;

class Host final : public renderer::PageHost {
 public:
  Host() : page(*this, {500, 400, 1}) {}

  ipc::FetchId fetch(ipc::FetchKind, const std::string&) override {
    fetches.push_back(++lastFetch);
    return lastFetch;
  }
  void decodeImage(uint32_t request, std::span<const uint8_t>) override { decodes.push_back(request); }
  void requestFont(ipc::RequestFont r) override { fonts.push_back(std::move(r)); }
  void followLink(const std::string&, ipc::LinkTarget) override {}
  void wentToPart(const std::string&) override {}
  void setTitle(const std::string&) override {}
  void setCursor(ipc::Cursor) override {}
  void scheduleFrame() override {}
  void runAfter(std::chrono::milliseconds, std::function<void()>) override {}

  void paint() {
    page.resize({500, 400, 1});  // lifts the limit on how often it is laid out
    for (int i = 0; i < 4; ++i) {
      for (const auto& r : std::exchange(fonts, {})) {
        static const UniqueFd font = gfx::openSystemFont();
        page.onFont(r.request, r.codepoint ? UniqueFd() : UniqueFd(::dup(font.get())), {});
      }
      const auto frame = page.paint();
      if (!frame) continue;
      for (const auto& item : frame->items) {
        // The GPU process would refuse the frame and end the page.
        const auto check = [](const gfx::Rect& r) {
          for (const float v : {r.x, r.y, r.w, r.h}) TWB_CHECK(std::abs(v) < 1 << 23);
          TWB_CHECK(r.w >= 0 && r.h >= 0);
        };
        if (const auto* f = std::get_if<gfx::FillRect>(&item)) check(f->rect);
        if (const auto* d = std::get_if<gfx::DrawImage>(&item)) check(d->rect), check(d->tile);
        if (const auto* c = std::get_if<gfx::PushClip>(&item)) check(c->rect);
        if (const auto* g = std::get_if<gfx::DrawGlyphs>(&item)) {
          for (const auto& glyph : g->glyphs) check({glyph.x, glyph.y, 0, 0});
        }
      }
    }
  }

  uint32_t lastFetch = 0;
  std::deque<uint32_t> fetches, decodes;
  std::vector<ipc::RequestFont> fonts;
  renderer::Page page;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Host h;
  h.page.onResponseStart({0, "https://example.com/", 200, "text/html", "utf-8"});
  const size_t half = size / 2;
  h.page.onResponseData({0, {data, data + half}});
  h.paint();
  h.page.onResponseData({0, {data + half, data + size}});
  h.page.onResponseEnd({0, ""});
  h.paint();
  for (const uint32_t id : std::exchange(h.fetches, {})) {
    h.page.onResponseStart({id, "https://example.com/x", 200, "text/css", ""});
    h.page.onResponseData({id, {data, data + half}});
    h.page.onResponseEnd({id, ""});
  }
  for (const uint32_t id : std::exchange(h.decodes, {})) {
    h.page.onImageDecoded({id, 3, 2, ipc::SharedBlob::create(std::vector<uint8_t>(24))});
  }
  h.paint();
  for (const float at : {5.f, 50.f, 300.f}) {
    h.page.onPointer({ipc::PointerAction::Press, ipc::PointerButton::Left, at, at});
    h.page.onPointer({ipc::PointerAction::Release, ipc::PointerButton::Left, at, at});
  }
  h.page.onKey({ipc::Key::End});
  h.paint();
  return 0;
}
