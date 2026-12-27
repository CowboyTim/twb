#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "bindings/frames.h"
#include "gfx/canvas.h"
#include "ipc/messages.h"
#include "ipc/network_messages.h"
#include "renderer/font_set.h"
#include "renderer/page_host.h"
#include "url/url.h"

namespace twb::renderer {

class Page;

// What the page and all documents in its frames have together.
struct Tab : std::enable_shared_from_this<Tab> {
  explicit Tab(PageHost& h) : host(h), fonts(h) {}

  static constexpr size_t kMaxFrames = 500;  // the network process takes a few more
  static constexpr int kMaxFrameDepth = 20;

  // Frees it as soon as no script is running and nobody above on the stack uses
  // it. In the order in which they came, so that a frame goes before the
  // document that it was in.
  void bury(std::shared_ptr<void> gone) {
    graves.push_back(std::move(gone));
    if (graves.size() > 1) return;
    host.runAfter(std::chrono::milliseconds(0), [tab = weak_from_this()] {
      if (const auto t = tab.lock()) t->dig();
    });
  }
  void dig() {
    for (auto& g : std::exchange(graves, {})) g = nullptr;
  }

  PageHost& host;
  Page* page = nullptr;  // the outermost one
  std::string origin;    // of that; the only one with a storage area
  std::string site;
  FontSet fonts;
  gfx::GlyphCache glyphs;
  // Documents of the same origin can reach each other.
  std::map<std::string, std::weak_ptr<bindings::World>> worlds;
  uint32_t historyLength = 1;
  ipc::Cursor cursor = ipc::Cursor::Default;

  // Forms whose answer is about to be asked for.
  struct Submit {
    uint64_t number;
    const Page* page;
    const dom::Element* form;
    const bindings::Frame* frame;  // where it goes; null for a new tab
  };
  std::vector<Submit> plannedSubmits;
  uint64_t lastSubmit = 0;

  // The user has done something in the tab, which is what makes leaving it worth a question.
  bool isUsed = false;
  // How many documents here are in beforeunload, pagehide, visibilitychange or unload. Nothing that they start
  // may navigate, and no dialog is shown meanwhile.
  int leaving = 0;
  bool isHidden = false;  // of the tab, which the documents in it follow

  uint32_t lastChoice = 0;  // of files, by the user
  uint32_t lastLocalFetch = 0x80000000;  // of what no other process sees
  uint32_t lastClipboardRead = 0;        // of the pages of the tab, which the browser answers
  ipc::ImageRequestId lastImage = 0;
  ipc::DocumentId lastDocument = 0;
  size_t frames = 0, images = 0;
  uint64_t imageBytes = 0;
  std::vector<gfx::ImageId> goneImages;  // that the GPU process may still have
  std::vector<std::shared_ptr<void>> graves;
};

}  // namespace twb::renderer
