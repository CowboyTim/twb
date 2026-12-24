#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "bindings/scripts.h"
#include "css/style_engine.h"
#include "gfx/canvas.h"
#include "html/encoding.h"
#include "html/parser.h"
#include "layout/layout.h"
#include "renderer/font_set.h"
#include "renderer/image_store.h"
#include "renderer/page_host.h"

namespace twb::renderer {

struct PageOptions {
  bool javascript = false;
  uint32_t historyLength = 1;
  std::string historyState, referrer;
};

// One document: loads it, lays it out, draws it, runs its scripts and reacts to
// the user. Everything that the user can do with links and forms works without
// scripts, too.
class Page final : private bindings::Client {
 public:
  Page(PageHost& host, const ipc::Viewport& viewport, PageOptions options = {});
  ~Page() override;

  // Returns nullopt if there is nothing to show yet, or nothing new.
  std::optional<gfx::Frame> paint();
  // Everything has been loaded, and painted by the last paint().
  bool isComplete() const;

  void resize(const ipc::Viewport& viewport);

  // The response to fetch 0 is the document itself.
  void onResponseStart(const ipc::ResponseStart& m);
  void onResponseData(const ipc::ResponseData& m);
  void onResponseEnd(const ipc::ResponseEnd& m);
  void onImageDecoded(ipc::ImageDecoded m);
  void onDecoderGone();
  void onFont(uint32_t request, const UniqueFd& file, const gfx::FontOptions& options);

  void onPointer(const ipc::PointerEvent& m);
  void onWheel(const ipc::WheelEvent& m);
  void onKey(const ipc::KeyPressed& m);
  void onText(const std::string& text);
  void onPaste(const std::string& text);

  // Scrolls there once the page is large enough, unless the user scrolls first.
  void scrollLater(float x, float y);
  // Shows a part of the page that was shown before.
  void returnTo(const std::string& url, float x, float y, const std::string& state = "");
  void onHistoryChanged(uint32_t length) { options_.historyLength = length; }
  // Another page has changed localStorage.
  void onStorageChanged(const std::optional<std::u16string>& key, const std::optional<std::u16string>& oldValue,
                        const std::optional<std::u16string>& newValue, const std::string& url);
  // What was drawn before is gone, and has to be sent again.
  void surfaceLost();

  const dom::Document& document() const { return document_; }
  bindings::Context* context() { return context_.get(); }  // null without scripts
  float scrollX() const { return scrollX_; }
  float scrollY() const { return scrollY_; }

 private:
  using Clock = std::chrono::steady_clock;
  enum class Kind { None, Html, Text, Image, Unsupported };

  // A stylesheet from a URL.
  struct LinkedSheet {
    std::shared_ptr<const css::Stylesheet> sheet;  // null while loading or if it failed
    bool isLoading = false;
    std::string bytes, charset, url;  // as they arrive
    bool isCss = false, isOpaque = false;
    std::string integrity = {};
  };
  struct InlineSheet {
    std::string text;
    std::shared_ptr<const css::Stylesheet> sheet;  // null if the policy forbids it
    bool isKnown = false;
  };

  // An image whose `load` event is still to come.
  struct WatchedImage {
    std::string source;
    // Keeps the element while it is not in the document. Null once it is done.
    std::shared_ptr<js::Handle<bindings::NodeWrapper>> wrapper;
  };
  // What a click has changed already, in case a listener objects.
  struct Activation {
    dom::Element* element = nullptr;
    bool wasChecked = false, wasIndeterminate = false;
    dom::Element* checkedBefore = nullptr;  // of the group of radio buttons
  };
  enum class Drag { None, Text, Range, List };

  void parse(std::string_view html);
  void finishDocument();
  // Runs the scripts that the parser has come to, and goes on after them.
  void pump();
  void startScripts();
  // Everything that comes from outside ends with this.
  void afterTask();
  void fireLoad();
  void sweep();
  void changed();  // the document, a stylesheet, an image or a font
  void watchImage(dom::Element& img);
  void settleImages();
  bool isDocumentDone() const { return kind_ != Kind::None && documentDone_; }

  // ---- Loading ----
  // Everything that the page loads goes through here.
  ipc::FetchId load(ipc::StartFetch request);
  // Asked by load(), and for URLs that need no fetch.
  bool mayLoad(const ipc::StartFetch& request);
  url::ReferrerPolicy effective(url::ReferrerPolicy p) const { return p == url::ReferrerPolicy::Default ? referrerPolicy_ : p; }

  // ---- The policy of the page ----
  void takePolicies(const std::vector<ipc::HttpHeader>& headers);
  void addMetaPolicy(const std::string& text);
  void checkEnd(const ipc::ResponseEnd& m);
  bool allowsTarget(const char* directive, const url::Url& target);
  void report(const std::vector<csp::Violation>& violations, dom::Element* element);
  bool allowsInline(csp::Inline what, const std::string& source, const csp::Credentials& credentials, dom::Element* element,
                    bool isQuiet) override;
  bool allowsEval(const std::string& source) override;
  bool allowsStyle(dom::Element& e) override;
  bool allowsConnection(const std::string& address) override;
  bool hidesNonces() override { return policies_.hasHeader(); }
  bool requiresTrustedTypes() override { return policies_.requiresTrustedTypes(); }
  bool allowsUntrusted(const std::string& sink, const std::string& source) override;
  bool allowsTrustedTypePolicy(const std::string& name, bool isKnown) override;

  // ---- Stylesheets ----
  void updateSheets();
  // How to load it; an imported one is loaded like the one that wants it.
  struct SheetTerms {
    ipc::RequestMode mode = ipc::RequestMode::NoCors;
    ipc::Credentials credentials = ipc::Credentials::Include;
    url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
    std::string nonce = {}, integrity = {};
  };
  void addSheet(const std::string& url, const std::string& media, const SheetTerms& terms, int depth,
                std::vector<css::AuthorSheet>& out);
  void addImports(const css::Stylesheet& sheet, int depth, std::vector<css::AuthorSheet>& out);
  std::shared_ptr<const css::Stylesheet> parseSheet(std::string_view text, const std::string& base);
  void finishSheet(LinkedSheet& sheet);

  // ---- Layout ----
  bool mayLayOut();
  // For a script that asks, at once and with the fonts that are there.
  void layOut(bool isForced);
  void ensureLayout();
  void restoreControlScroll();
  css::Viewport cssViewport() const;
  void moveTo(float x, float y);  // scrolls
  void scrollBy(float dx, float dy) { moveTo(scrollX_ + dx, scrollY_ + dy); }
  bool scrollToFragment(const std::string& fragment);

  // ---- Input ----
  void updateHover();
  void setInteraction(const css::Interaction& next);
  static const dom::Element* linkAround(const dom::Node* node);
  void follow(const dom::Element& link, bool inNewTab);
  // Wherever a link, a form or a script leads.
  void open(const url::Url& target, ipc::LinkTarget where, bool replace,
            url::ReferrerPolicy policy = url::ReferrerPolicy::Default);
  void moveToFragment(const url::Url& target, bool replace);
  static ipc::LinkTarget targetOf(const std::string& name);

  // These send an event, and return false if a listener objects. Without
  // scripts nobody does.
  bool sendMouse(const char* type, dom::Node& target, const ipc::PointerEvent& m, bool bubbles = true,
                 dom::Node* related = nullptr);
  bool sendKey(const char* type, const ipc::KeyPressed& m, const std::string& text = "");
  bool sendInput(const char* type, dom::Element& target, const char* inputType, const std::string& data);
  bool send(const char* type, dom::Node& target, bool bubbles, bool cancelable = false);
  void sendFocus(const char* type, dom::Element& target, bool bubbles, dom::Element* related);
  void movePointer(dom::Element* to, const ipc::PointerEvent& m);

  dom::Element* elementUnderPointer() const;
  void press(dom::Element& target, const ipc::PointerEvent& m);
  void release(dom::Element* target, const ipc::PointerEvent& m);
  void click(dom::Element& target, const ipc::PointerEvent& m, const char* type = "click");
  void drag();

  // ---- Focus ----
  bool isFocusable(const dom::Element& e) const;
  void focus(dom::Element* e, bool byKeyboard);
  void focusNext(bool isBackwards);
  void updateTextInput();
  void commitText();  // sends `change` if the text is another since the control got the focus

  // ---- Controls ----
  template <typename Edit>
  void edit(dom::Element& control, const char* inputType, const std::string& data, Edit change);
  bool onEditKey(dom::Element& control, const ipc::KeyPressed& m);
  void moveCursor(dom::Element& control, size_t to, bool select);
  std::optional<size_t> lineAbove(dom::Element& control, bool isBelow);
  void showCursor(dom::Element& control);
  bool onSelectKey(dom::Element& select, const ipc::KeyPressed& m);
  bool onControlKey(dom::Element& control, const ipc::KeyPressed& m);
  void openList(dom::Element& select);
  void closeOverlay();
  void highlight(int index);
  void choose(dom::Element& select, int index);
  void clickOption(dom::Element& option, const ipc::PointerEvent& m);
  void setRange(dom::Element& range, float x);
  void controlChanged(dom::Element& control, bool isInput, bool isChange);
  void submitImplicitly(dom::Element& control);
  void sendForm(dom::Element& form, dom::Element* submitter);  // after checking it

  // ---- For scripts ----
  uint32_t fetch(bindings::FetchRequest request, bindings::FetchHandler handler) override;
  void cancelFetch(uint32_t id) override;
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override;
  void console(const std::string& level, const std::string& text) override { host_.console(level, text); }
  void documentChanged() override { changed(); }
  void scheduleFrame() override { host_.scheduleFrame(); }
  bool hasPendingSheets() override;
  void resumeParser() override;
  void parserScriptStarts() override { scriptStarts_.push_back(parser_->beginScript()); }
  void parserScriptEnds() override {
    parser_->endScript(scriptStarts_.back());
    scriptStarts_.pop_back();
  }
  void writeDocument(const std::string& html) override;
  void openDocument() override;
  void closeDocument() override;
  bindings::Metrics metrics(const dom::Element& e) override;
  std::optional<css::ComputedStyle> style(const dom::Element& e, std::optional<css::PseudoElement> pseudo) override;
  dom::Element* elementAt(float x, float y) override;
  void scrollTo(float x, float y) override;
  void scrollIntoView(const dom::Element& e) override;
  std::pair<float, float> scrollPosition() override { return {scrollX_, scrollY_}; }
  css::Viewport viewport() override { return cssViewport(); }
  bool matchesMedia(const std::string& query) override { return styles_.matchesMedia(query); }
  bindings::ImageState imageState(const dom::Element& img) override { return images_.stateOf(img); }
  void imageChanged(dom::Element& img) override;
  void metaChanged(dom::Element& meta, bool isNew) override;
  void setFocus(dom::Element* e) override { focus(e, false); }
  dom::Element* focused() override { return focus_ && focus_->isConnected() ? focus_ : nullptr; }
  void reportInvalid(dom::Element& control) override;
  dom::Element* beforeClick(dom::Node& target) override;
  void afterClick(dom::Element& activated, bool isCancelled, bool isTrusted, float x, float y) override;
  void submit(dom::Element& form, dom::Element* submitter) override;
  void navigate(const std::string& url, bool replace) override;
  void reload() override { host_.goInHistory(0); }
  void go(int offset) override { host_.goInHistory(offset); }
  uint32_t historyLength() override { return options_.historyLength; }
  void openWindow(const std::string& url) override;
  void setUrl(const std::string& url, bool replace) override;
  std::string cookies() override;
  void setCookie(const std::string& cookie) override;
  bindings::StorageArea* storage(bool isSession) override;

  PageHost& host_;
  PageOptions options_;
  ipc::Viewport viewport_;
  dom::Document document_;
  std::optional<url::Url> url_;
  std::optional<url::Url> baseUrl_;
  url::ReferrerPolicy referrerPolicy_ = url::ReferrerPolicy::Default;
  std::set<const dom::Element*> metas_;  // that have been looked at, without scripts
  csp::Policies policies_;
  std::unordered_map<ipc::FetchId, std::pair<csp::Load, std::string>> policyFetches_;  // with their first addresses
  int reports_ = 0;                                                                      // sent
  std::optional<std::string> refusedBase_;                                               // so that it is reported once
  int status_ = 0;                                                                       // of the page
  Kind kind_ = Kind::None;
  bool documentDone_ = false;  // parsed to its end
  bool inputEnded_ = false;    // all of it is there
  bool isOpened_ = false;      // by document.open(), and not closed yet
  std::unique_ptr<html::DocumentDecoder> decoder_;
  std::unique_ptr<html::Parser> parser_;
  std::vector<size_t> scriptStarts_;  // for the parser, of those that run now
  std::unique_ptr<bindings::Context> context_;
  bool isPumping_ = false;
  bool isLoadFired_ = false;
  bool wasLaidOutWhole_ = false;  // so all images of the document are known
  size_t sweepAt_ = 2000;         // nodes
  std::unordered_map<ipc::FetchId, std::shared_ptr<bindings::FetchHandler>> scriptFetches_;
  uint32_t lastLocalFetch_ = 0x80000000;  // of data: URLs, which no other process sees
  std::unordered_map<const dom::Element*, WatchedImage> watchedImages_;
  std::vector<std::shared_ptr<js::Handle<bindings::NodeWrapper>>> changedImages_;  // since the last task
  size_t imageEventsDue_ = 0;
  bool scrollEventIsDue_ = false;
  std::vector<uint8_t> imageFile_;
  std::string title_;

  FontSet fonts_;
  ImageStore images_;
  css::StyleEngine styles_;
  std::map<std::string, LinkedSheet> linkedSheets_;  // by URL
  std::unordered_map<ipc::FetchId, LinkedSheet*> sheetFetches_;
  std::unordered_map<const dom::Element*, InlineSheet> inlineSheets_;

  std::unique_ptr<layout::Layout> layout_;
  bool needsLayout_ = true;
  uint64_t changes_ = 1, layoutChanges_ = 0, sheetsChanges_ = 0;  // counts, and up to where each has got
  bool isShown_ = false;    // it is time to show something
  bool isDraft_ = false;    // the layout, for lack of fonts
  bool hoverIsOld_ = false;
  bool needsPaint_ = false;
  std::optional<Clock::time_point> layoutTimer_;  // the earliest one that is running
  std::optional<Clock::time_point> sheetDeadline_;  // when to stop waiting for them
  Clock::time_point nextLayout_{};
  gfx::GlyphCache glyphs_;

  float scrollX_ = 0, scrollY_ = 0;
  std::optional<std::pair<float, float>> scrollGoal_;
  bool hasScrolled_ = false;  // so do not jump to the fragment any more
  std::optional<std::pair<float, float>> pointer_;  // device pixels
  css::Interaction interaction_;
  dom::Element* pointerTarget_ = nullptr;  // that has got `mouseover`
  dom::Element* pressTarget_ = nullptr;
  bool wasPressPrevented_ = false;
  uint8_t clicks_ = 1;
  float imageX_ = 0, imageY_ = 0;  // within an image button that was clicked
  uint32_t buttons_ = 0;  // as in MouseEvent
  bool opensTab_ = false;  // the click that is going on
  Drag drag_ = Drag::None;
  dom::Element* dragged_ = nullptr;

  dom::Element* focus_ = nullptr;
  bool showsRing_ = false;
  bool isFocusChecked_ = false;  // for `autofocus`
  std::string textAtFocus_;
  std::optional<float> cursorX_;  // where moving up and down started
  bool dropsText_ = false;        // the key was handled by a script
  dom::Element* spacePressed_ = nullptr;
  std::set<dom::Element*> scrolledControls_;
  dom::Element* showsCursorOf_ = nullptr;  // once it is laid out
  layout::Overlay overlay_;
  std::pair<bool, gfx::Rect> textInput_{};
  std::vector<Activation> activations_;
  ipc::Cursor cursor_ = ipc::Cursor::Default;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::renderer
