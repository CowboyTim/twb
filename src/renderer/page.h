#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "bindings/scripts.h"
#include "css/animator.h"
#include "css/style_engine.h"
#include "gfx/canvas.h"
#include "html/encoding.h"
#include "html/parser.h"
#include "html/xml_parser.h"
#include "layout/layout.h"
#include "renderer/font_set.h"
#include "renderer/image_store.h"
#include "renderer/page_host.h"
#include "renderer/tab.h"
#include "renderer/web_fonts.h"
#include "renderer/worker_thread.h"

namespace twb::renderer {

class TextEdit;

class ChildFrame;
struct ServiceWorkerStart;

// What a document without an address of its own has from the one that made it.
struct Inherited {
  url::Url url;  // of that one, which counts for policies and cookies
  std::optional<url::Url> base = {};
  std::string origin = {};
  std::shared_ptr<bindings::World> world = nullptr;  // null: it has none, or cannot be reached
  csp::Policies policies = {};
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
};

struct PageOptions {
  bool javascript = false;
  uint32_t historyLength = 1;
  std::string historyState = {}, referrer = {};
  // The rest is for documents in frames.
  std::shared_ptr<Tab> tab = nullptr;
  std::shared_ptr<bindings::Frame> frame = nullptr;
  ChildFrame* holder = nullptr;
  ipc::DocumentId document = 0;
  uint32_t sandbox = 0;  // see csp::Sandbox
  std::optional<Inherited> inherited = {};
};

// So that it stands for itself in HTML.
std::string escapedHtml(std::string_view text);

// One document: loads it, lays it out, draws it, runs its scripts and reacts to
// the user. Everything that the user can do with links and forms works without
// scripts, too.
class Page final : private bindings::Client, private bindings::Frame::Owner, private WorkerServices {
 public:
  Page(PageHost& host, const ipc::Viewport& viewport, PageOptions options = {});
  ~Page() override;

  // Returns nullopt if there is nothing to show yet, or nothing new.
  std::optional<gfx::Frame> paint();
  // Everything has been loaded, and painted by the last paint().
  bool isComplete() const;

  void resize(const ipc::Viewport& viewport);

  // The response to fetch 0 is the document itself. These return whether it was
  // about this document, or one in a frame of it.
  bool onResponseStart(const ipc::ResponseStart& m);
  bool onFetchProgress(const ipc::FetchProgress& m);
  bool onResponseData(const ipc::ResponseData& m);
  bool onFile(ipc::GiveFile m);
  bool onFilesGiven(const ipc::FilesGiven& m);
  bool onClipboardAnswer(const ipc::ClipboardAnswer& m);
  bool onResponseEnd(const ipc::ResponseEnd& m);
  // The same for WebSockets.
  bool onSocket(const ipc::SocketOpened& m);
  bool onSocket(const ipc::SocketData& m);
  bool onSocket(const ipc::SocketSent& m);
  bool onSocket(const ipc::SocketClosed& m);
  bool onImageDecoded(ipc::ImageDecoded m) { return takeImage(m); }
  void onDecoderGone();
  void onFont(uint32_t request, const UniqueFd& file, const gfx::FontOptions& options);

  void onPointer(const ipc::PointerEvent& m);
  // These return whether it had an effect. If not, it may have one further out.
  bool onWheel(const ipc::WheelEvent& m);
  bool onKey(const ipc::KeyPressed& m);
  void onText(const std::string& text);
  void onPaste(const std::string& text);

  // Scrolls there once the page is large enough, unless the user scrolls first.
  void scrollLater(float x, float y);
  // Of a worker host, which has no document from the network: the empty one at this address, with scripts.
  void startAsHost(const std::string& address);
  // Loads and starts the script of the shared worker that this host runs. `handler` tells how it goes on.
  void runSharedWorker(const bindings::SharedRequest& request, bindings::WorkerHandler handler);
  // A page has connected to the shared worker of this host.
  void acceptConnection(std::shared_ptr<bindings::PortEnd> end);

  // ---- Service workers. The page side is in page_service_workers.cc; the host side in service_worker_host.cc ----
  // Browser notices: each goes to the document it names. A document that is gone gets none, and its ports are closed.
  void clientAdded(const ipc::ClientAdded& m);
  void controllerChanged(const ipc::ControllerChanged& m);
  void messageFromServiceWorker(ipc::MessageFromServiceWorker m);
  void registrationChanged(const ipc::RegistrationChanged& m);
  // For a document: its own answer. For a host of a service worker (document 0): the answer goes to its worker.
  void serviceAnswered(const ipc::ServiceWorkerAnswer& m);
  // Only for a host of a service worker: starts its script; `handler` tells how it goes on.
  void runServiceWorker(const ipc::StartServiceWorker& start, bindings::WorkerHandler handler);
  void storedImport(const ipc::StoredImport& m);
  void serviceWorkerEvent(const ipc::ServiceWorkerEvent& m);
  void clientsFound(const ipc::ClientsFound& m);
  // Only for a host of a service worker: the `fetch` event of its worker, and what the browser says of it. A host with no
  // worker answers an event that it cannot run as an error.
  void serviceFetch(ipc::ServiceWorkerFetch m);
  void stopServiceFetch(uint32_t event);
  void servicePieceUsed(uint32_t event);
  // Shows a part of the page that was shown before.
  void returnTo(const std::string& url, float x, float y, const std::string& state = "");
  void onHistoryChanged(uint32_t length) { tab_->historyLength = length; }
  // Another page has changed localStorage.
  void onBroadcast(const std::string& name, const std::string& message);
  void onStorageChanged(const std::optional<std::u16string>& key, const std::optional<std::u16string>& oldValue,
                        const std::optional<std::u16string>& newValue, const std::string& url);
  // What was drawn before is gone, and has to be sent again.
  void surfaceLost();
  // Whether the user lets the page be left, after beforeunload in it and in its frames; see ipc::AskToLeave. Asks
  // the user if an objecting document is one that the user has used. Also for a frame that is replaced.
  bool askToLeave();
  // Its event handlers for the end: pagehide, visibilitychange and unload, in it and in its frames. Once.
  void unload();
  // Whether the user can see the tab; see ipc::VisibilityChanged.
  void setVisible(bool isVisible);

  const dom::Document& document() const { return document_; }
  bindings::Context* context() { return context_.get(); }  // null without scripts
  // Where something is to be seen after scrolling. Same: wherever it is.
  enum class Edge : uint8_t { Same, Start, Center, End, Nearest };
  float scrollX() const { return scrollX_; }
  float scrollY() const { return scrollY_; }

 private:
  friend class ChildFrame;
  using Clock = std::chrono::steady_clock;
  enum class Kind { None, Html, Text, Image, Unsupported };

  // A stylesheet from a URL.
  struct LinkedSheet {
    std::shared_ptr<const css::Stylesheet> sheet;  // null while loading or if it failed
    bool isLoading = false;
    std::string bytes, charset, url;  // as they arrive
    bool isCss = false, isOpaque = false;
    std::string integrity = {};
    bool isWanted = false;  // not only by <link rel=preload>
  };
  struct InlineSheet {
    std::string text;
    std::shared_ptr<const css::Stylesheet> sheet;  // null if the policy forbids it
    bool isKnown = false;
    std::shared_ptr<css::SheetModel> model = nullptr;  // once a script has asked for it
  };
  // The one that a <link> refers to.
  struct SheetOfLink {
    LinkedSheet* file = nullptr;
    std::shared_ptr<const css::Stylesheet> original = nullptr;  // that the model was made from
    std::shared_ptr<css::SheetModel> model = nullptr;
    const LinkedSheet* told = nullptr;  // about which there has been an event, or will be
  };
  // `load` or `error`, once all of this is there.
  struct SheetEvent {
    std::shared_ptr<js::Handle<bindings::NodeWrapper>> wrapper;
    const LinkedSheet* file;
    std::vector<const LinkedSheet*> imports;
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
  enum class Drag { None, Text, Range, List, Thumb, Select };

  void parse(std::string_view html);
  void finishDocument();
  // What to show for one with an error, or with nothing that has a look.
  void finishXml(const html::XmlParser& parser);
  // Runs the scripts that the parser has come to, and goes on after them.
  void pump();
  void startScripts();
  // Everything that comes from outside ends with this.
  void afterTask();
  void fireLoad();
  void fireLoadEvents();
  void sweep();
  void changed();  // the document, a stylesheet, an image or a font
  void watchImage(dom::Element& img);
  void settleImages();
  bool isDocumentDone() const { return kind_ != Kind::None && documentDone_; }

  // ---- Leaving and visibility ----
  // Whether a beforeunload handler objected, and whether the user can be asked about it: not in a sandbox.
  struct Objection {
    bool objects = false, canAsk = false;
  };
  Objection beforeUnload();  // here and in all frames
  bool mayShowDialogs() const;
  void refreshVisibility();  // as the tab is now, here and in all frames
  // The <iframe>s as they are now. Scripts may remove them, so look each one up with childOf() before using it.
  std::vector<const dom::Element*> frameElements() const;
  bool isUnloaded_ = false;  // its end has been fired, and nothing may go out any more
  bool isWorkerHost_ = false;  // an empty page that runs a shared worker, at any address; see startAsHost()
  // Page side of service workers (page_service_workers.cc). Null where the document may not have any.
  std::unique_ptr<bindings::ServiceWorkerClient> serviceClient_;
  std::unique_ptr<CacheClientOf> cache_;  // of the document; made when it has caches that are not opaque
  // Clients of documents that have gone: their contexts still release their caches through them, until they are replaced.
  std::vector<std::unique_ptr<CacheClientOf>> retiredCaches_;
  void retireCache();
  // This document has sent AddServiceClient and waits for ClientAdded (or the two seconds after it).
  bool waitingForClient_ = false;
  // Whether this document or a page around it waits for its client: then its scripts, painting and load event wait too.
  bool isHeldForClient() const;
  // ---- Host of a service worker; see service_worker_host.cc ----
  void sendForService(ipc::RendererToBrowser message, std::vector<std::shared_ptr<bindings::PortEnd>> ends) override;
  bool mayLoadForService(const std::string& url) override;
  void failInstallForService() override;
  // The install of the worker: its event once it has come, and whether it is over (its EventDone went out, or it has failed).
  std::optional<uint32_t> installEvent_;
  bool isInstallOver_ = false;
  void answerToWorker(const ipc::ServiceWorkerAnswer& m);
  void registrationToWorker(const ipc::RegistrationChanged& m);
  void startServiceScript();
  std::shared_ptr<ServiceWorkerStart> serviceStart_;  // until its imports are in and the script runs
  uint32_t serviceWorker_ = 0;                          // the worker of this host; 0 if none has started
  // Service workers, added to the page side (page_service_workers.cc): the client of this document, and where it is.
  friend class PageServiceWorkers;
  bindings::ServiceWorkerClient* serviceWorkerClient() override { return serviceClient_.get(); }
  bindings::CacheClient* cacheClient() override;
  bool hasCaches() override;
  std::optional<bool> secureContext() override { return isSecureChain(); }
  CacheRouter& cacheRouter() override { return host_.cacheRouter(); }
  // Sends AddServiceClient for this document, if it may have service workers, and makes its scripts wait for the answer.
  void startServiceClient();
  void failServiceFetch(uint32_t event);
  // Ends the wait, if there is one: the scripts and the painting go on. Also after the 2 seconds without an answer.
  void finishClientWait();
  // Goes on with what a wait held back: the scripts of this page, then its frames, at any depth. Nothing happens while a page
  // around this one still waits; that page goes on with this one when its wait ends.
  void resumeHeld();
  // Whether the address of this document and of each frame around it is a secure context.
  bool isSecureChain();
  // The page of the document with this number: this one, or one of its frames. Null if there is none.
  Page* pageOfDocument(ipc::DocumentId document);
  // Runs afterTask() of the document, if it is still there: looked up again, as the task before it may have removed it.
  void afterTaskOf(ipc::DocumentId document);
  bool isHidden_ = false;    // as the document shows it
  uint32_t lastRequest_ = 0;  // of the questions that the page asks

  // ---- Frames ----
  static Page* of(bindings::Context& c);  // null if its document is gone
  bool isOutermost() const { return options_.holder == nullptr; }
  // "null" if it is like no other.
  std::string origin() const;
  bool isOpaque() const { return origin() == "null"; }
  // The address that policies and cookies go by.
  const url::Url& selfUrl() const { return options_.inherited ? options_.inherited->url : *url_; }
  // What relative URLs go by, without a <base>.
  const std::optional<url::Url>& ownBase() const;
  std::shared_ptr<bindings::World> world();
  ChildFrame* childOf(const dom::Element* e) const;  // null if it is no frame, or has none
  std::vector<ChildFrame*> children() const;         // as they are now; scripts may change that
  void updateFrames();                               // without scripts, which would tell
  void addFrame(dom::Element& iframe);
  void removeFrame(const dom::Element& iframe);
  ipc::FetchId startFrame(ipc::StartFetch request);
  // What a service worker is told of a request of this document: see renderer::serviceFetchHeadOf().
  ipc::ServiceFetchHead serviceHeadOf(const ipc::StartFetch& request);
  // The same for fetchFor(), which calls it at once if it needs it.
  std::function<ipc::ServiceFetchHead(const ipc::StartFetch&)> headMaker() {
    return [this](const ipc::StartFetch& r) { return serviceHeadOf(r); };
  }
  bool takeImage(ipc::ImageDecoded& m);
  void fontsCame();
  void tellFonts();
  void setViewport(const ipc::Viewport& v);
  void watchIntersections();  // here and in all frames
  bool prepare();         // until it can be drawn; returns whether it can
  bool takeNeedsPaint();  // here or in a frame
  void draw(gfx::Canvas& canvas);
  void addNewImages(gfx::Frame& frame);
  bool hasFocus() const;  // rather than another document
  void focusChanged(bool isHere);
  void pointerGone();
  void passPointer(ChildFrame& to, ipc::PointerEvent m);
  std::pair<bool, gfx::Rect> textInputPlace();
  void frameChanged(dom::Element& iframe, const std::string& attribute) override;
  bindings::Frame* frameOf(const dom::Element& iframe) override;
  void navigateFrame(const std::string& url, bool replace, bindings::Context& initiator) override;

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
  bool allowsBase(const url::Url& base) override;
  void report(const std::vector<csp::Violation>& violations, dom::Element* element);
  bool allowsInline(csp::Inline what, const std::string& source, const csp::Credentials& credentials, dom::Element* element,
                    bool isQuiet) override;
  bool allowsEval(const std::string& source) override;
  bool allowsEvalSilently() override;
  bool hasServiceWorkerContainer() override;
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
  // Loads it, unless it is known already. Null if there are too many.
  LinkedSheet* linkedSheet(const std::string& url, const SheetTerms& terms);
  // `model` has what scripts have changed, if they have asked for it.
  void addSheet(const std::shared_ptr<const css::Stylesheet>& original, css::SheetModel* model, const std::string& media, int depth,
                std::vector<css::AuthorSheet>& out);
  void addImports(const css::Stylesheet& sheet, const css::SheetModel* model, int depth, std::vector<css::AuthorSheet>& out);
  InlineSheet& inlineSheet(dom::Element& style);
  void noticeAdopted();
  void watchSheet(dom::Element& e, const LinkedSheet* file, const css::Stylesheet* sheet);
  void settleSheets();
  bool hasBlockingSheets() const;
  std::shared_ptr<const css::Stylesheet> parseSheet(std::string_view text, const std::string& base);
  std::shared_ptr<const css::Stylesheet> parseSharedSheet(const std::string& text);
  void finishSheet(LinkedSheet& sheet);

  // ---- Layout ----
  bool mayLayOut();
  // For a script that asks, at once and with the fonts that are there.
  void layOut(bool isForced);
  void ensureLayout();
  // At the start of a frame. Returns its time.
  double animate();
  bool restyleAnimated();
  void sendAnimationEvents();
  void planNextFrame();
  void restoreControlScroll();
  css::Viewport cssViewport() const;
  void moveTo(float x, float y);  // scrolls
  // As a user does: what is around the element, or else the page.
  bool scrollBy(const dom::Element* from, float dx, float dy);
  bool moveContents(dom::Element& e, float x, float y);
  void restoreScroll();
  void tellScrolled(dom::Element* e);  // null: the page
  void reveal(const dom::Element& e, Edge x, Edge y);
  bool pressThumb();
  void dragThumb(float x, float y);
  std::optional<gfx::Rect> pageThumb() const { return layout_ ? layout_->pageThumb(scrollY_) : std::nullopt; }
  bool scrollToFragment(const std::string& fragment);

  // ---- Input ----
  void updateHover();
  void setInteraction(const css::Interaction& next);
  static const dom::Element* linkAround(const dom::Node* node);
  void follow(const dom::Element& link, bool inNewTab);
  // Returns false if it is a link like any other after all.
  bool download(const url::Url& target, const std::string& name, url::ReferrerPolicy policy);
  // A frame, or a tab of its own.
  struct Place {
    bindings::Frame* frame = nullptr;
    ipc::LinkTarget tab = ipc::LinkTarget::NewTab;
  };
  // By the name that a link has as its target. Nothing if a sandbox forbids it.
  std::optional<Place> placeFor(const std::string& name, bool isByUser);
  std::optional<Place> newTab(ipc::LinkTarget how);
  // Wherever a link, a form or a script leads.
  void open(const url::Url& target, const Place& place, bool replace,
            url::ReferrerPolicy policy = url::ReferrerPolicy::Default);
  void leave(ipc::FollowLink link, const Place& place);
  void moveToFragment(const url::Url& target, bool replace);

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

  // ---- What is selected ----
  const dom::Between* selectedNodes();  // null if there is nothing
  std::string selectedText();
  bool isSelectableAt(const dom::Element& e);
  void pressText(dom::Element& target, const ipc::PointerEvent& m);
  bool tellSelecting(dom::Node& from);
  void dragSelection(float x, float y);  // in the viewport
  bool onSelectionKey(const ipc::KeyPressed& m);
  void selectionChanged() override;
  std::vector<gfx::Rect> rectsBetween(const dom::Position& from, const dom::Position& to) override;
  dom::Position positionAt(float x, float y) override;
  dom::Position positionBeside(const dom::Position& from, bindings::TextUnit unit, bool isForwards) override;
  std::string textBetween(const dom::Position& from, const dom::Position& to) override;

  // ---- Editable content; see page_edit.cc ----
  dom::Element* editedHost();
  static dom::Position positionOf(const layout::Layout::Spot& spot);
  std::optional<layout::Layout::Spot> spotOf(const dom::Position& p);
  std::optional<gfx::Rect> caretPlace(const dom::Position& p);
  std::optional<std::pair<gfx::Rect, gfx::Color>> shownCaret();
  void startEditing(dom::Element& host);
  bool onEditableKey(dom::Element& host, const ipc::KeyPressed& m);
  void showCaret() override;
  bool editControl(dom::Element& control, const std::string& command, const std::string& text) override;
  bool copyFrom(dom::Element& control, bool isCut);
  bool mayUseClipboard() override;
  void setClipboard(const std::string& text) override { host_.setClipboard(text); }
  // ---- The Async Clipboard API; see page_scripts.cc ----
  bool isOfOtherOrigin() const;
  bool mayScriptClipboard() override;
  uint32_t askClipboard(std::function<void(bool, const std::string&)> then) override;

  // ---- Focus ----
  bool isFocusable(const dom::Element& e) const;
  dom::Element* delegateOf(const dom::Element& host) const;
  void focus(dom::Element* e, bool byKeyboard, bool byScript = false);
  // From one end back to the other, except in a frame: false if there is no more.
  bool focusNext(bool isBackwards, bool isEntering = false);
  void commitText();  // sends `change` if the text is another since the control got the focus

  // ---- Controls ----
  void edit(dom::Element& control, const char* inputType, const std::string& data, const std::function<bool(TextEdit&)>& change);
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
  bindings::DialogAnswer ask(bindings::DialogKind kind, const std::string& text, const std::string& initial) override;
  bool isVisible() override { return !isHidden_; }
  uint32_t fetch(bindings::FetchRequest request, bindings::FetchHandler handler) override;
  void cancelFetch(uint32_t id) override;
  uint32_t openSocket(bindings::SocketRequest request, bindings::SocketHandler handler) override;
  void sendToSocket(uint32_t id, bool isText, std::string message) override;
  void closeSocket(uint32_t id, uint16_t code, const std::string& reason) override;
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override;
  void console(const std::string& level, const std::string& text) override { host_.console(level, text); }

  // ---- Workers; see page_workers.cc ----
  bindings::Poster poster() override;
  uint32_t startWorker(bindings::WorkerSetup setup, bindings::WorkerHandler handler) override;
  void stopWorker(uint32_t id) override;
  bindings::PolicySet policies() override { return {policies_, selfUrl(), referrerPolicy_}; }
  std::shared_ptr<PageLink> workerLink();
  BroadcastHub& hub();  // to the workers of all documents that share this world
  void endWorkers();
  ipc::FetchId fetchForWorker(ipc::StartFetch request, WorkerServices::Fetch fetch) override;
  void cancelForWorker(ipc::FetchId id) override;
  ipc::SocketId openSocketForWorker(ipc::OpenSocket request, bindings::SocketHandler handler) override;
  void sendForWorker(ipc::SocketId id, bool isText, std::string message) override { sendToSocket(id, isText, std::move(message)); }
  void closeSocketForWorker(ipc::SocketId id, uint16_t code, const std::string& reason) override { closeSocket(id, code, reason); }
  void decodeForWorker(const std::string& file, std::function<void(std::shared_ptr<const gfx::Bitmap>)> then) override { decodeImage(file, std::move(then)); }
  void sayForWorker(const std::string& level, const std::string& text) override { console(level, text); }
  void broadcastFromWorker(const std::string& name, const std::string& message) override;
  ipc::DocumentId ownDocument() const override { return options_.document; }
  ipc::DocumentId addWorkerDocument(std::optional<ipc::DocumentId> creator, bool isOpaque) override;
  void removeWorkerDocument(ipc::DocumentId id) override;
  // The document that comes with such a fetch. Null if it had none.
  WorkerDocumentPtr takeWorkerDocument(ipc::FetchId fetch);
  // The fetch has ended or is not wanted.
  void dropWorkerDocument(ipc::FetchId fetch);
  // Whether the worker document is of an opaque origin, or was made by a worker of one. Such requests are not asked of
  // a service worker: there is none for an origin that nothing else has.
  bool isInOpaqueWorker(ipc::DocumentId document) const;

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
  bindings::Overlap overlap(const dom::Element& target, const dom::Node* root, const bindings::Margins& margin, const bindings::Margins& ofScrollers) override;
  dom::Element* elementAt(float x, float y) override;
  std::vector<dom::Element*> elementsAt(float x, float y) override;
  void scrollTo(float x, float y) override;
  void scrollIntoView(const dom::Element& e, bindings::ScrollTo x, bindings::ScrollTo y) override;
  void scrollTo(const dom::Element& e, float x, float y) override;
  std::pair<float, float> scrollPosition(const dom::Element& e) override;
  std::pair<float, float> scrollPosition() override { return {scrollX_, scrollY_}; }
  css::Viewport viewport() override;
  bool matchesMedia(const std::string& query) override;
  bindings::FontBook* fonts() override {
    if (ownersChanges_ != changes_) updateSheets();
    return &webFonts_;
  }
  css::Animator* animator() override { return &animator_; }
  std::shared_ptr<css::SheetModel> sheetOf(const dom::Element& e) override;
  std::vector<dom::Element*> sheetOwners(const dom::DocumentFragment* shadow) override;
  std::shared_ptr<css::SheetModel> importedSheet(css::SheetModel& from, const std::string& url) override;
  void sheetChanged() override;
  bool registerProperty(std::shared_ptr<const css::PropertyRule> rule) override;
  bindings::ImageState imageState(const dom::Element& img) override { return images_.stateOf(img); }
  void imageChanged(dom::Element& img) override;
  bindings::ImagePixels imagePixels(const dom::Element& img) override { return images_.pixelsOf(img); }
  void decodeImage(const std::string& file, std::function<void(std::shared_ptr<const gfx::Bitmap>)> then) override {
    images_.decodeFor({reinterpret_cast<const uint8_t*>(file.data()), file.size()}, std::move(then));
  }
  void canvasChanged() override;
  gfx::TextLine shapeText(const css::ComputedStyle& style, const std::string& text) override;
  std::optional<bindings::SvgGeometry> svgGeometry(const dom::Element& e) override;
  std::optional<bindings::SvgOutline> svgOutline(const dom::Element& shape, float width, float height) override;
  const gfx::Font* fontOf(const css::ComputedStyle& style) override;
  std::optional<std::vector<gfx::Filter>> filtersFrom(const std::string& text, const css::ComputedStyle& font) override;
  void metaChanged(dom::Element& meta, bool isNew) override;
  void setFocus(dom::Element* e) override;
  dom::Element* focused() override { return focus_ && focus_->isConnected() ? focus_ : nullptr; }
  bool showsFocus() override { return interaction_.showsFocus; }
  void reportInvalid(dom::Element& control) override;
  dom::Element* beforeClick(dom::Node& target) override;
  bool showPicker(dom::Element& input) override { return chooseFiles(input); }
  void afterClick(dom::Element& activated, bool isCancelled, bool isTrusted, float x, float y) override;
  void submit(dom::Element& form, dom::Element* submitter) override;
  void navigate(const std::string& url, bool replace) override;
  void reload() override;
  void go(int offset) override;
  uint32_t historyLength() override { return tab_->historyLength; }
  bindings::Frame* openWindow(const std::string& url, const std::string& name) override;
  void setUrl(const std::string& url, bool replace) override;
  std::string cookies() override;
  void setCookie(const std::string& cookie) override;
  void broadcast(const std::string& name, const std::string& message) override;
  bool connectShared(const bindings::SharedRequest& request, std::shared_ptr<bindings::PortEnd> end, std::function<void()> onFailed) override;
  bindings::StorageArea* storage(bool isSession) override;

  PageHost& host_;
  PageOptions options_;
  const std::shared_ptr<Tab> tab_;
  const std::shared_ptr<bindings::Frame> frame_;
  uint32_t sandbox_;  // also what its policy says
  ipc::Viewport viewport_;
  std::unique_ptr<dom::Document> ownDocument_ = std::make_unique<dom::Document>();
  dom::Document& document_ = *ownDocument_;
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
  std::unordered_map<uint32_t, std::function<void(bool, const std::string&)>> clipboardReads_;  // until answered
  std::unordered_map<ipc::SocketId, std::shared_ptr<bindings::SocketHandler>> sockets_;
  // The user is choosing files.
  struct Choice {
    uint32_t id = 0;
    dom::Element* input = nullptr;
    std::shared_ptr<js::Handle<bindings::NodeWrapper>> kept;  // it need not be in the document
    std::vector<std::shared_ptr<const dom::File>> files;
  };
  std::optional<Choice> choice_;
  // Returns false if the user has not done anything that this could be the answer to.
  bool chooseFiles(dom::Element& input);
  std::shared_ptr<PageLink> workerLink_;  // null: there were no workers yet
  std::unique_ptr<WorkerSet> workers_;
  std::optional<uint32_t> sharedWorker_;  // of a host: empty until it is known whether it started; 0 if it did not
  std::vector<std::shared_ptr<bindings::PortEnd>> pendingConnections_;  // until then
  std::map<ipc::DocumentId, ipc::DocumentId> workerDocuments_;      // with who has made them
  std::set<ipc::DocumentId> opaqueWorkerDocuments_;                // of a data: address and the like
  std::unordered_map<ipc::FetchId, ipc::DocumentId> madeByFetch_;  // until the response is there
  std::unordered_map<ipc::FetchId, std::shared_ptr<WorkerServices::Fetch>> workerFetches_;
  template <typename Message, typename Use>
  bool withSocket(const Message& m, Use use);
  std::unordered_map<const dom::Element*, WatchedImage> watchedImages_;
  std::vector<std::shared_ptr<js::Handle<bindings::NodeWrapper>>> changedImages_;  // since the last task
  size_t eventsDue_ = 0;  // of images and stylesheets
  std::vector<SheetEvent> sheetEvents_;
  std::vector<dom::Element*> scrolled_;  // that have yet to be told; null is the page
  std::vector<uint8_t> imageFile_;
  std::string title_;

  FontSet& fonts_;
  WebFonts webFonts_;
  ImageStore images_;
  css::StyleEngine styles_;
  // What scripts asked for since the last layout, for elements without animations.
  std::map<std::pair<const dom::Element*, std::optional<css::PseudoElement>>, std::shared_ptr<const css::ComputedStyle>> asked_;
  css::Animator animator_;
  Clock::time_point start_ = Clock::now(), frameStart_{};
  std::optional<Clock::time_point> animationTimer_;  // when the next frame of animations is due
  std::map<std::string, LinkedSheet> linkedSheets_;  // by URL
  std::unordered_map<ipc::FetchId, LinkedSheet*> sheetFetches_;
  std::unordered_map<const dom::Element*, InlineSheet> inlineSheets_;
  std::unordered_map<const dom::Element*, SheetOfLink> linkSheets_;
  // By shadow tree, that of the document being null; as of `ownersChanges_`.
  std::unordered_map<const dom::DocumentFragment*, std::vector<dom::Element*>> sheetOwners_;
  // What <style> elements with the same text share, as those in shadow trees often do.
  std::unordered_map<std::string, std::weak_ptr<const css::Stylesheet>> sheetsByText_;
  bindings::Adopted adopted_;

  std::unique_ptr<layout::Layout> layout_;
  bool needsLayout_ = true;
  uint64_t changes_ = 1, layoutChanges_ = 0, sheetsChanges_ = 0, ownersChanges_ = 0;  // counts, and up to where each has got
  bool isShown_ = false;    // it is time to show something
  bool isDraft_ = false;    // the layout, for lack of fonts
  bool isHeldUp_ = false;   // there would be a layout, were it not for fonts or stylesheets
  bool hoverIsOld_ = false;
  bool needsPaint_ = false;
  std::optional<Clock::time_point> layoutTimer_;  // the earliest one that is running
  std::optional<Clock::time_point> sheetDeadline_;  // when to stop waiting for them
  Clock::time_point nextLayout_{};
  std::map<const dom::Element*, std::unique_ptr<ChildFrame>> frames_;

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
  dom::Between selected_;  // as of these versions of the selection and the document
  std::pair<uint64_t, uint64_t> selectedAt_{};
  bool hasToldSelecting_ = false;  // with `selectstart`

  dom::Element* focus_ = nullptr;
  bool wasPointerLast_ = false;   // what the user used, rather than the keyboard
  bool isFocusChecked_ = false;  // for `autofocus`
  std::string textAtFocus_;
  std::optional<float> cursorX_;  // where moving up and down started
  std::optional<Clock::time_point> lastAction_;  // of the user
  bool dropsText_ = false;        // the key was handled by a script
  dom::Element* spacePressed_ = nullptr;
  std::set<dom::Element*> scrolledControls_;
  std::map<dom::Element*, std::pair<float, float>> scrolls_;  // where their contents are, unless at the start
  const dom::Element* scrollsWith_ = nullptr;                   // pressed last; the keys move what is around it
  layout::Layout::Thumb thumb_;                                 // being dragged
  std::pair<float, float> thumbFrom_;                           // where the pointer and the contents were
  dom::Element* showsCursorOf_ = nullptr;  // once it is laid out
  layout::Overlay overlay_;
  std::pair<bool, gfx::Rect> textInput_{};
  dom::Element* framePressed_ = nullptr;  // whose document gets the pointer until it is released
  dom::Element* frameHovered_ = nullptr;
  std::vector<Activation> activations_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::renderer
