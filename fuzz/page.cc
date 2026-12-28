#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>

#include "gfx/frame_check.h"
#include "base/log.h"
#include "renderer/cache_router.h"
#include "renderer/page.h"
#include "renderer/remote_ports.h"

#ifdef TWB_FUZZ_SCRIPTS
#include "watchdog.h"
constexpr bool kHasScripts = true;
#else
constexpr bool kHasScripts = false;
#endif

// An HTML document with its styles, as a hostile site would send it, through
// parsing, layout, painting and some input. With scripts in another target.

namespace {

using namespace twb;

class Storage final : public bindings::StorageArea {
 public:
  const std::map<std::u16string, std::u16string>& items() override { return items_; }
  bool set(const std::u16string& key, const std::u16string& value) override { return items_[key] = value, true; }
  void remove(const std::u16string& key) override { items_.erase(key); }
  void clear() override { items_.clear(); }

 private:
  std::map<std::u16string, std::u16string> items_;
};

class Host final : public renderer::PageHost {
 public:
  Host() : page(*this, {500, 400, 1}, {.javascript = kHasScripts}) {}

  using PageHost::fetch;
  ipc::FetchId fetch(ipc::StartFetch) override {
    fetches.push_back(++lastFetch);
    return lastFetch;
  }
  void cancelFetch(ipc::FetchId id) override { std::erase(fetches, id); }
  void addPolicy(const std::string&, ipc::DocumentId) override {}
  void addDocument(const ipc::AddDocument& m) override { TWB_CHECK(m.document > lastDocument), lastDocument = m.document; }
  void removeDocument(ipc::DocumentId) override {}
  ipc::DocumentId lastDocument = 0;
  void decodeImage(uint32_t request, std::span<const uint8_t>) override { decodes.push_back(request); }
  void nextFrame(uint32_t request) override { decodes.push_back(request); }
  void closeImage(uint32_t) override {}
  void requestFont(ipc::RequestFont r) override { fonts.push_back(std::move(r)); }
  bool waitForFont() override { return false; }
  void followLink(ipc::FollowLink) override {}
  void askForFiles(ipc::AskForFiles) override {}
  void askClipboard(ipc::AskClipboard) override {}
  // Answers every question the same way, as the input says.
  ipc::UserAnswered askUser(ipc::AskUser m) override {
    questions++;
    return {m.request, acceptsQuestions};
  }
  bool acceptsQuestions = false;
  uint32_t questions = 0;
  void saveBytes(const std::string&, const std::string&, std::string_view) override {}
  void wentToPart(ipc::WentToPart) override {}
  void goInHistory(int) override {}
  void setTextInput(bool, const gfx::Rect&) override {}
  void setClipboard(const std::string&) override {}
  void console(const std::string&, const std::string&) override {}
  std::string cookies(const std::string&, ipc::DocumentId) override { return cookie; }
  void broadcast(const std::string&, const std::string&) override {}
  void setCookie(const std::string&, const std::string& c, ipc::DocumentId) override { cookie = c; }
  bindings::StorageArea* storage(bool isSession) override { return isSession ? &session : &local; }
  void setTitle(const std::string&) override {}
  void setCursor(ipc::Cursor) override {}
  void scheduleFrame() override {}
  void runAfter(std::chrono::milliseconds, std::function<void()> task) override { tasks.push_back(std::move(task)); }

  // As many as a page could have started, but not those that go on for ever.
  void settle() {
    for (int i = 0; i < 50 && !tasks.empty(); ++i) {
      const auto task = std::move(tasks.front());
      tasks.pop_front();
      task();
    }
  }

  void paint() {
    page.resize({500, 400, 1});  // lifts the limit on how often it is laid out
    for (int i = 0; i < 4; ++i) {
      for (const auto& r : std::exchange(fonts, {})) {
        static const UniqueFd font = gfx::openSystemFont();
        page.onFont(r.request, r.codepoint ? UniqueFd() : UniqueFd(::dup(font.get())), {});
      }
      const auto frame = page.paint();
      if (!frame) continue;
      // The GPU process would refuse the frame and end the page.
      TWB_CHECK(gfx::areValid(frame->items, [](gfx::ImageId id) { return id != 0; }, true, false));
    }
  }

  uint32_t lastFetch = 0;
  std::string cookie;
  Storage session, local;
  std::deque<std::function<void()>> tasks;
  std::deque<uint32_t> fetches, decodes;
  std::vector<ipc::RequestFont> fonts;
  renderer::RemotePorts& remotePorts() override { return ports; }
  renderer::CacheRouter& cacheRouter() override { return caches; }
  void toBrowser(ipc::RendererToBrowser) override {}
  renderer::RemotePorts ports{poster(), [](ipc::RendererToBrowser) {}};
  renderer::CacheRouter caches{[](ipc::RendererToBrowser) {}};
  renderer::Page page;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
#ifdef TWB_FUZZ_SCRIPTS
  static auto* watchdog = new Watchdog();
#endif
  Host h;
  ipc::ResponseStart start{0, "https://example.com/", 200, "text/html", "utf-8"};
  // Everything is a violation, and yet goes on, so that both paths are taken.
  if (size % 4 == 1) {
    start.headers = {{"Content-Security-Policy", "img-src data:; style-src-attr 'none'"},
                     {"Content-Security-Policy-Report-Only", "default-src 'report-sample'; report-uri /tell"}};
  }
  h.page.onResponseStart(start);
#ifdef TWB_FUZZ_SCRIPTS
  js::VM& vm = h.page.context()->vm();
  vm.heap().setLimit(size_t{64} << 20);
  if (size % 4 == 0) vm.heap().setStress(97);
  watchdog->watch(&vm);
  const struct Off {
    ~Off() { watchdog->watch(nullptr); }
  } off;
#endif
  const size_t half = size / 2;
  h.page.onResponseData({0, {data, data + half}});
  h.paint();
  h.page.onResponseData({0, {data + half, data + size}});
  h.page.onResponseEnd({0, ""});
  h.settle();
  h.paint();
  for (const uint32_t id : std::exchange(h.fetches, {})) {
    h.page.onResponseStart({id, "https://example.com/x", 200, kHasScripts ? "text/javascript" : "text/css", ""});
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
  // Between events the browser may ask whether the page can be left, hide or show the tab, or leave it. What it does
  // then comes from the input, and a page that was left may go on, as after a Stop.
  h.acceptsQuestions = size > 0 && (data[size - 1] & 1);
  h.page.onText("x");  // the user has used the page
  for (size_t i = 0; i < std::min<size_t>(size, 12); ++i) {
    switch (data[i] % 6) {
      case 0: h.page.askToLeave(); break;
      case 1: h.page.setVisible(false); break;
      case 2: h.page.setVisible(true); break;
      case 3: h.page.unload(); break;
      case 4: h.page.onKey({ipc::Key::End}); break;
      default: h.settle(); break;
    }
  }
  h.paint();
  if (kHasScripts) {
    // What a page has kept in the history comes back to it as bytes.
    h.page.returnTo("https://example.com/#a", 0, 0, {reinterpret_cast<const char*>(data), size});
    h.page.onStorageChanged(u"key", std::nullopt, u"value", "https://example.com/");
    h.page.onText("text");
    using ipc::Key;
    for (const Key k : {Key::Enter, Key::Up, Key::Backspace, Key::Home, Key::Down, Key::Delete}) h.page.onKey({.key = k});
    h.page.onPaste("one\ntwo");
    for (const char c : {'b', 'z', 'a', 'x', 'z', 'y'}) h.page.onKey({.key = Key::Character, .character = static_cast<uint32_t>(c), .ctrl = true});
    h.settle();
  }
  h.paint();
  return 0;
}
