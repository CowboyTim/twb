#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "bindings/context.h"
#include "css/font_face.h"
#include "renderer/font_set.h"

namespace twb::renderer {

// The fonts of one document: those that it brings itself, by @font-face rules and
// scripts, and those of the system. A font is loaded when text wants it, and
// something else is used until then.
class WebFonts final : public layout::FontProvider, public bindings::FontBook {
 public:
  using Fetcher = std::function<ipc::FetchId(ipc::StartFetch)>;
  using Filter = std::function<bool(const ipc::StartFetch&)>;
  using Blobs = std::function<std::shared_ptr<const std::string>(const std::string&)>;
  // `bringUpToDate` does the layout, which loads what it needs. `onChange` is told
  // when text looks different. Without `system` (in a worker), only the fonts of the
  // document are used; local() sources never load.
  WebFonts(FontSet* system, Fetcher fetch, Filter mayLoad, Blobs blobs, std::function<void()> bringUpToDate, std::function<void()> onChange)
      : system_(system), fetch_(std::move(fetch)), mayLoad_(std::move(mayLoad)), blobs_(std::move(blobs)),
        bringUpToDate_(std::move(bringUpToDate)), onChange_(std::move(onChange)) {}
  WebFonts(FontSet& system, Fetcher fetch, Filter mayLoad, Blobs blobs, std::function<void()> bringUpToDate, std::function<void()> onChange)
      : WebFonts(&system, std::move(fetch), std::move(mayLoad), std::move(blobs), std::move(bringUpToDate), std::move(onChange)) {}

  // Those of the stylesheets. What is the same as before stays loaded.
  void setRules(const std::vector<std::shared_ptr<const css::FontFaceRule>>& rules);

  const gfx::Font* fontFor(const css::ComputedStyle& style, char32_t character) override;

  // These return whether the message was about a font of this document.
  bool onResponseStart(const ipc::ResponseStart& m);
  bool onResponseData(ipc::FetchId fetch, std::span<const uint8_t> bytes);
  bool onResponseEnd(const ipc::ResponseEnd& m);
  // Fonts of the system have come.
  void systemChanged();

  bool isWaiting() const { return loading_ > 0; }

  // bindings::FontBook
  std::vector<uint32_t> faces() override;
  const css::FontFaceRule* rule(uint32_t id) override;
  State state(uint32_t id) override;
  bool isFromSheet(uint32_t id) override;
  uint32_t create(css::FontFaceRule rule, std::optional<std::string> file) override;
  void change(uint32_t id, css::FontFaceRule rule) override;
  void load(uint32_t id) override;
  void use(uint32_t id, bool isUsed) override;
  std::vector<uint32_t> matching(const css::ComputedStyle& font, const std::string& text) override;
  bool isSettled() override;

 private:
  struct Instance {  // variable fonts have one for each weight
    uint16_t weight;
    bool bold, italic;  // imitated
    std::unique_ptr<gfx::Font> font;
  };
  struct Face {
    uint32_t id = 0;
    std::shared_ptr<const css::FontFaceRule> rule;
    State state = State::Unloaded;
    bool isFromSheet = false, isUsed = false;
    size_t next = 0;  // the source to try next
    std::vector<uint8_t> file;
    bool isUseless = false;
    gfx::FontData data;
    std::string local;  // or the name of an installed font
    std::vector<Instance> instances;
  };
  // One step in the search for a font, in the order of font-family.
  struct Step {
    std::vector<Face*> faces;  // with one look; the last one that has the character counts
    std::vector<std::string> families;  // or these, of the system
  };
  using Key = std::tuple<std::vector<std::string>, uint16_t, bool>;

  Face* find(uint32_t id);
  std::vector<Face*> bestOf(const std::string& family, uint16_t weight, bool italic);
  const std::vector<Step>& stepsFor(const css::ComputedStyle& style);
  const gfx::Font* fontOf(Face& face, const css::ComputedStyle& style);
  void start(Face& face);
  void tryNext(Face& face);
  void finish(Face& face, State state);
  bool useFile(Face& face, std::vector<uint8_t> file);
  void facesChanged();

  FontSet* const system_;  // null in a worker
  const Fetcher fetch_;
  const Filter mayLoad_;
  const Blobs blobs_;
  const std::function<void()> bringUpToDate_, onChange_;
  std::deque<std::unique_ptr<Face>> faces_;
  // Whatever a layout may still point to.
  std::vector<std::unique_ptr<gfx::Font>> oldFonts_;
  std::map<Key, std::vector<Step>> steps_;
  const std::vector<Step>* lastSteps_ = nullptr;
  Key lastKey_;
  std::unordered_map<ipc::FetchId, uint32_t> fetching_;
  size_t loading_ = 0;
  uint32_t lastId_ = 0;
};

}  // namespace twb::renderer
