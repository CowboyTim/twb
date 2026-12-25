#include "bindings/context.h"

namespace twb::bindings {
namespace {

class NullClient final : public Client {
 public:
  uint32_t fetch(FetchRequest, FetchHandler) override { return 0; }
  void cancelFetch(uint32_t) override {}
  void runAfter(std::chrono::milliseconds, std::function<void()>) override {}
  void console(const std::string&, const std::string&) override {}
  void documentChanged() override {}
  void scheduleFrame() override {}
  bool hasPendingSheets() override { return false; }
  void resumeParser() override {}
  void parserScriptStarts() override {}
  void parserScriptEnds() override {}
  void writeDocument(const std::string&) override {}
  void openDocument() override {}
  void closeDocument() override {}
  Metrics metrics(const dom::Element&) override { return {}; }
  std::optional<css::ComputedStyle> style(const dom::Element&, std::optional<css::PseudoElement>) override { return std::nullopt; }
  dom::Element* elementAt(float, float) override { return nullptr; }
  void scrollTo(float, float) override {}
  using Client::scrollPosition;
  using Client::scrollTo;
  std::pair<float, float> scrollPosition() override { return {}; }
  css::Viewport viewport() override { return {0, 0, 1}; }
  bool matchesMedia(const std::string&) override { return false; }
  ImageState imageState(const dom::Element&) override { return {}; }
  void imageChanged(dom::Element&) override {}
  void metaChanged(dom::Element&, bool) override {}
  bool allowsInline(csp::Inline, const std::string&, const csp::Credentials&, dom::Element*, bool) override { return false; }
  bool allowsEval(const std::string&) override { return false; }
  bool allowsStyle(dom::Element&) override { return false; }
  bool allowsBase(const url::Url&) override { return true; }
  bool allowsConnection(const std::string&) override { return false; }
  bool hidesNonces() override { return true; }
  bool requiresTrustedTypes() override { return false; }
  bool allowsUntrusted(const std::string&, const std::string&) override { return false; }
  bool allowsTrustedTypePolicy(const std::string&, bool) override { return false; }
  void setFocus(dom::Element*) override {}
  dom::Element* focused() override { return nullptr; }
  void reportInvalid(dom::Element&) override {}
  dom::Element* beforeClick(dom::Node&) override { return nullptr; }
  void afterClick(dom::Element&, bool, bool, float, float) override {}
  void submit(dom::Element&, dom::Element*) override {}
  void navigate(const std::string&, bool) override {}
  void reload() override {}
  void go(int) override {}
  uint32_t historyLength() override { return 0; }
  Frame* openWindow(const std::string&, const std::string&) override { return nullptr; }
  void setUrl(const std::string&, bool) override {}
  std::string cookies() override { return ""; }
  void setCookie(const std::string&) override {}
  StorageArea* storage(bool) override { return nullptr; }
};

}  // namespace

Client& nullClient() {
  static NullClient client;
  return client;
}

}  // namespace twb::bindings
