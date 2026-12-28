#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bindings/frames.h"
#include "bindings/wrapper.h"
#include "csp/policy.h"
#include "css/font_face.h"
#include "css/matrix.h"
#include "css/animator.h"
#include "css/rule_tree.h"
#include "css/style_engine.h"
#include "dom/dom.h"
#include "dom/range.h"
#include "gfx/font.h"
#include "gfx/geometry.h"
#include "gfx/raster.h"
#include "html/parser.h"
#include "url/url.h"

namespace twb::bindings {

class AnimationObject;
class CustomReactions;
class CustomRegistry;
class Scripts;
class DataTransfer;
class Editor;
class MessagePort;
class CacheClient;
class ServiceWorkerClient;
class ServiceWorkers;
class ServiceWorkerGlobal;
class Caches;
struct EditMemory;
struct PortEnd;
struct Watchers;

struct HttpHeader {
  std::string name, value;
};

// A request, as scripts make it.
struct FetchRequest {
  enum class Kind : uint8_t { Script, Module, Worker, Fetch } kind = Kind::Fetch;
  std::string method = "GET";
  std::string url;
  std::vector<HttpHeader> headers;
  Content body;
  bool hasBody = false;
  bool wantsProgress = false;  // of sending it
  bool wantsOpaque = false;    // see ipc::StartFetch
  enum class Mode : uint8_t { NoCors, Cors, SameOrigin } mode = Mode::Cors;
  enum class Credentials : uint8_t { Omit, SameOrigin, Include } credentials = Credentials::SameOrigin;
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;  // that of the page
  enum class Redirect : uint8_t { Follow, Error, Manual } redirect = Redirect::Follow;
  enum class Cache : uint8_t { Default, NoStore, Reload, NoCache, ForceCache } cache = Cache::Default;
  csp::Credentials policy = {};
  bool isKeptAlive = false;  // even if the document is gone
  bool isForOwner = false;   // it counts as one of whoever has started this worker, with their policies
};
struct ResponseHead {
  std::string url;
  int status = 0;
  std::string statusText, mimeType, charset;
  std::vector<HttpHeader> headers;
  bool isRedirected = false;
  // Of another origin, which must not learn anything about it.
  bool isOpaque = false;
  bool isCors = false;  // of another origin, which has allowed this
  bool isDefault = false;     // made by a service worker, with new Response()
  std::string location = {};  // where a redirect leads that was not followed; scripts must not see it
  std::shared_ptr<const void> document = nullptr;  // for WorkerSetup
};
struct FetchHandler {
  std::function<void(uint64_t bytes)> onSent = {};  // of the body, if it wants that
  std::function<void(const ResponseHead&)> onStart;
  std::function<void(std::span<const uint8_t>)> onData;
  std::function<void(const std::string& error)> onEnd;  // empty if complete
};

struct SocketRequest {
  std::string url;  // with ws or wss
  std::vector<std::string> protocols;
};
struct SocketHandler {
  std::function<void(const std::string& protocol)> onOpen;
  std::function<void(bool isText, bool isLast, std::span<const uint8_t> piece)> onMessage;
  std::function<void(uint64_t bytes)> onSent;  // so many are on their way
  std::function<void(uint16_t code, const std::string& reason, bool isClean)> onClosed;
};

// All of a response, for those who can wait for it.
struct FetchResult {
  ResponseHead head;
  std::string body, error;  // the latter empty if nothing is wrong
};

// The policies that something runs with, and the URL that 'self' is about.
struct PolicySet {
  csp::Policies policies = {};
  url::Url self;
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
};

// An error that no script has taken care of.
struct ScriptError {
  std::string message, file;
  int line = 0, column = 0;
};

// All that a worker begins with. It goes to another thread.
struct WorkerSetup {
  std::string source;  // UTF-8
  url::Url url;
  std::string origin, name;
  bool isModule = false;
  FetchRequest::Credentials credentials = FetchRequest::Credentials::SameOrigin;
  PolicySet policies, ofOwner;
  std::shared_ptr<PortEnd> end;  // for what is posted to the worker itself, if a page has started it
  bool isShared = false;         // a shared worker: its global scope is SharedWorkerGlobalScope, and pages connect to it
  bool creatorHasCaches = false; // whether the one that starts a dedicated or nested worker has caches; set by the renderer
  std::shared_ptr<BlobUrls> blobs;
  std::shared_ptr<const void> document = nullptr;  // what the client knows it by, if it was loaded
};
// Called on the thread of the one who has started it.
struct WorkerHandler {
  std::function<void()> onFailed;  // something that it needs could not be loaded
  std::function<void(const ScriptError&)> onError;
  std::function<void()> onEnd;  // unless it was stopped
};
// How something can be run on the thread of a page or worker, from any other. Once
// that is gone, nothing happens.
using Poster = std::function<void(std::function<void()>)>;

// Where an element is, in CSS pixels from the top left of the viewport.
enum class ScrollTo : uint8_t { Start, Center, End, Nearest };

struct Metrics {
  bool hasBox = false;
  bool isBlock = false;  // rather than a part of lines
  gfx::Rect border;
  gfx::Rect area;  // the same without transforms
  float clientLeft = 0, clientTop = 0, clientWidth = 0, clientHeight = 0;
  float scrollWidth = 0, scrollHeight = 0;
  css::Edges<float> margin, padding;  // as used
  // The size of what offsets such as `left` are from. For those out of the flow, also how far they are
  // from its top left.
  gfx::Rect inset;
  std::shared_ptr<const css::GridContainer> grid;  // with the tracks as they are
  bool holdsFixed = false;                         // what is in it and has a fixed position
};
// On the four sides, as in CSS.
using Margins = std::array<css::Length, 4>;
// How much of an element can be seen, from the top left of the viewport.
struct Overlap {
  bool isIntersecting = false;     // perhaps without any area
  gfx::Rect target, seen;          // all of it, and the part
  std::optional<gfx::Rect> root;   // what it is seen in, unless that is a secret
};
// By what a position in text is moved.
enum class TextUnit : uint8_t { Character, Word, Line, Sentence, Paragraph, LineBoundary, SentenceBoundary, ParagraphBoundary, DocumentBoundary };
struct ImageState {
  bool isComplete = true, hasFailed = false;
  uint32_t width = 0, height = 0;
};

// Where an element of SVG is.
struct SvgGeometry {
  gfx::Rect box;             // around its shapes, in its own coordinates
  gfx::Affine transform;     // from there to the outermost <svg>
  gfx::Affine onScreen;      // from there to the viewport
  bool isShown = false;      // else there is no box
};

// The shape of one, and its line.
struct SvgOutline {
  gfx::Path path;
  gfx::FillRule rule = gfx::FillRule::NonZero;
  gfx::StrokeStyle line;
};

// What an <img> shows, for scripts that draw it.
struct ImagePixels {
  std::shared_ptr<const gfx::Bitmap> bitmap;  // null if there is none (yet)
  bool isClean = true;  // whether scripts may read it
};
struct CanvasBuffer;

// One storage area, as this page sees it. Strings are any UTF-16.
class StorageArea {
 public:
  virtual ~StorageArea() = default;
  virtual const std::map<std::u16string, std::u16string>& items() = 0;
  // Returns false if there is no space left.
  virtual bool set(const std::u16string& key, const std::u16string& value) = 0;
  virtual void remove(const std::u16string& key) = 0;
  virtual void clear() = 0;
};

// The fonts that a page has brought, by rules of its stylesheets or by scripts.
class FontBook {
 public:
  enum class State : uint8_t { Unloaded, Loading, Loaded, Failed };
  virtual ~FontBook() = default;
  // Those in use; the ones of stylesheets come first.
  virtual std::vector<uint32_t> faces() = 0;
  virtual const css::FontFaceRule* rule(uint32_t id) = 0;  // null if it is gone
  virtual State state(uint32_t id) = 0;
  virtual bool isFromSheet(uint32_t id) = 0;
  // Nothing uses it at first. Without a file, its sources are loaded later. Returns 0
  // if there are too many.
  virtual uint32_t create(css::FontFaceRule rule, std::optional<std::string> file) = 0;
  virtual void change(uint32_t id, css::FontFaceRule rule) = 0;
  virtual void load(uint32_t id) = 0;
  virtual void use(uint32_t id, bool isUsed) = 0;
  // Those that this text would be shown with.
  virtual std::vector<uint32_t> matching(const css::ComputedStyle& font, const std::string& text) = 0;
  // Brings the layout up to date. False if that needs fonts which are under way.
  virtual bool isSettled() = 0;
};

// What alert(), confirm() and prompt() ask the user.
enum class DialogKind : uint8_t { Alert, Confirm, Prompt };
struct DialogAnswer {
  bool isAccepted = false;  // OK, or Cancel is not what it is for
  std::string text;         // for a prompt, what was typed
};

// What new SharedWorker() was given.
struct SharedRequest {
  std::string url, name;
  bool isModule = false;
  FetchRequest::Credentials credentials = FetchRequest::Credentials::SameOrigin;
  // Of a blob: address, as the page had it when it connected: its bytes and type. Nothing if it was revoked.
  // Set by the host for a data: address, from the address itself.
  std::optional<std::string> source;
  std::string mimeType;
  // The policies of the page that connected, for a worker of a blob: or data: address: the text, and whether it only reports.
  std::vector<std::pair<std::string, bool>> policies;
  // The referrer policy of the page that connected, for the same addresses. Default for the others.
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
};

// What the page around the scripts has to provide.
class Client {
 public:
  virtual ~Client() = default;

  // new SharedWorker(): `end` is the one that the script holds. `onFailed` runs if the worker cannot be
  // loaded or run. False if there is no way to connect.
  virtual bool connectShared(const SharedRequest& /*request*/, std::shared_ptr<PortEnd> /*end*/, std::function<void()> /*onFailed*/) { return false; }

  // The handler is called later, until it has got onEnd or the fetch is cancelled.
  virtual uint32_t fetch(FetchRequest request, FetchHandler handler) = 0;
  virtual void cancelFetch(uint32_t id) = 0;
  // A WebSocket, likewise, until onClosed. The numbers are those of no other socket.
  virtual uint32_t openSocket(SocketRequest /*request*/, SocketHandler /*handler*/) { return 0; }
  virtual void sendToSocket(uint32_t /*id*/, bool /*isText*/, std::string /*message*/) {}
  virtual void closeSocket(uint32_t /*id*/, uint16_t /*code*/, const std::string& /*reason*/) {}
  // Waits for the answer. Only for workers, as it would stop a page. The result has an
  // error if that is not possible.
  virtual FetchResult fetchNow(FetchRequest /*request*/) { return {.error = "this has to wait"}; }
  virtual void runAfter(std::chrono::milliseconds delay, std::function<void()> task) = 0;
  // Empty: there are no other threads.
  virtual Poster poster() { return {}; }

  // Runs it on a thread of its own, until it is stopped or closes itself. Returns 0 if there cannot
  // be any (more).
  virtual uint32_t startWorker(WorkerSetup /*setup*/, WorkerHandler /*handler*/) { return 0; }
  virtual void stopWorker(uint32_t /*id*/) {}
  // For the worker itself. It ends after what is running now.
  virtual void closeWorker(bool /*hasFailed*/) {}
  virtual PolicySet policies() { return {}; }
  // No listener has taken care of it.
  virtual void scriptFailed(const ScriptError& /*error*/) {}
  virtual void console(const std::string& level, const std::string& text) = 0;
  // Asks the user, and waits for the answer. Without a way to ask, nothing is accepted, and the console says what was asked.
  virtual DialogAnswer ask(DialogKind kind, const std::string& text, const std::string& /*initial*/) {
    console("info", std::string(kind == DialogKind::Alert ? "alert" : kind == DialogKind::Confirm ? "confirm" : "prompt") + ": " + text);
    return {};
  }
  // Whether the user can see the document.
  virtual bool isVisible() { return true; }

  // The tree or something about it is different.
  virtual void documentChanged() = 0;
  virtual void scheduleFrame() = 0;
  virtual bool hasPendingSheets() = 0;
  // Parsing goes on after a script.
  virtual void resumeParser() = 0;
  // Around a script that the parser has come to. What it writes comes right
  // after it.
  virtual void parserScriptStarts() = 0;
  virtual void parserScriptEnds() = 0;
  virtual void writeDocument(const std::string& html) = 0;
  virtual void openDocument() = 0;
  virtual void closeDocument() = 0;

  // These bring the layout up to date first.
  virtual Metrics metrics(const dom::Element& e) = 0;
  virtual std::optional<css::ComputedStyle> style(const dom::Element& e, std::optional<css::PseudoElement> pseudo) = 0;
  virtual std::optional<SvgGeometry> svgGeometry(const dom::Element& /*e*/) { return std::nullopt; }
  // With percentages of this size, and whether or not it is in the document.
  virtual std::optional<SvgOutline> svgOutline(const dom::Element& /*shape*/, float /*width*/, float /*height*/) { return std::nullopt; }
  // Within an element around it, a document, or (null) what the user sees.
  virtual Overlap overlap(const dom::Element& /*target*/, const dom::Node* /*root*/, const Margins& /*margin*/, const Margins& /*ofScrollers*/) { return {}; }
  virtual dom::Element* elementAt(float x, float y) = 0;
  virtual std::vector<dom::Element*> elementsAt(float /*x*/, float /*y*/) { return {}; }  // from the front
  // Where the text and the elements between two positions are.
  virtual std::vector<gfx::Rect> rectsBetween(const dom::Position& /*from*/, const dom::Position& /*to*/) { return {}; }
  virtual dom::Position positionAt(float /*x*/, float /*y*/) { return {}; }  // no node if there is nothing
  virtual dom::Position positionBeside(const dom::Position& from, TextUnit /*unit*/, bool /*isForwards*/) { return from; }
  // As it would be copied.
  virtual std::string textBetween(const dom::Position& from, const dom::Position& to);
  virtual void selectionChanged() {}
  virtual void scrollTo(float x, float y) = 0;
  virtual void scrollIntoView(const dom::Element& /*e*/, ScrollTo /*x*/, ScrollTo /*y*/) {}
  virtual std::pair<float, float> scrollPosition() = 0;
  // The contents of an element.
  virtual void scrollTo(const dom::Element& /*e*/, float /*x*/, float /*y*/) {}
  virtual std::pair<float, float> scrollPosition(const dom::Element& /*e*/) { return {}; }

  virtual css::Viewport viewport() = 0;
  virtual bool matchesMedia(const std::string& query) = 0;
  virtual FontBook* fonts() { return nullptr; }
  virtual css::Animator* animator() { return nullptr; }

  // The stylesheet of a <style> or <link>. Null if there is none, or none yet. It is
  // another object after the contents of the element have changed.
  virtual std::shared_ptr<css::SheetModel> sheetOf(const dom::Element& /*e*/) { return nullptr; }
  // The elements that have one, in order.
  virtual std::vector<dom::Element*> sheetOwners(const dom::DocumentFragment* /*shadow*/) { return {}; }  // null: in the document
  // What the sheet has imported from there.
  virtual std::shared_ptr<css::SheetModel> importedSheet(css::SheetModel& /*from*/, const std::string& /*url*/) { return nullptr; }
  // A script has changed one of them.
  virtual void sheetChanged() {}
  // False if there is one with that name.
  virtual bool registerProperty(std::shared_ptr<const css::PropertyRule> /*rule*/) { return true; }
  virtual ImageState imageState(const dom::Element& img) = 0;
  virtual ImagePixels imagePixels(const dom::Element& /*img*/) { return {}; }
  // The answer comes later: null if this is no image.
  virtual void decodeImage(const std::string& /*file*/, std::function<void(std::shared_ptr<const gfx::Bitmap>)> /*then*/) {}
  // A <canvas> has other pixels now.
  virtual void canvasChanged() {}
  // A line of text for a canvas. Waits for the fonts of the system.
  virtual gfx::TextLine shapeText(const css::ComputedStyle& /*style*/, const std::string& /*text*/) { return {}; }
  // What ctx.filter means; nothing if it is not valid.
  virtual std::optional<std::vector<gfx::Filter>> filtersFrom(const std::string& /*text*/, const css::ComputedStyle& /*font*/) { return std::nullopt; }
  virtual const gfx::Font* fontOf(const css::ComputedStyle& /*style*/) { return nullptr; }  // the first one
  // An <img>, perhaps not in the document, has another source now.
  virtual void imageChanged(dom::Element& img) = 0;
  // An <iframe> has come into the document or gone from it, or one of its
  // attributes is different.
  virtual void frameChanged(dom::Element& /*iframe*/, const std::string& /*attribute*/) {}
  // The frame of such an element. Null if it is not in the document.
  virtual Frame* frameOf(const dom::Element& /*iframe*/) { return nullptr; }
  // A <meta> has come into the document, or has another attribute.
  virtual void metaChanged(dom::Element& meta, bool isNew) = 0;

  // The policy of the page. These report what they do not allow, unless they are
  // to be quiet about it. `element` is the one with the code, if there is one.
  virtual bool allowsInline(csp::Inline what, const std::string& source, const csp::Credentials& credentials, dom::Element* element,
                            bool isQuiet = false) = 0;
  virtual bool allowsEval(const std::string& source) = 0;
  // Whether a document may run code from text, with no report: taken when its context is retired, as its policy is then gone.
  virtual bool allowsEvalSilently() { return allowsEval(std::string()); }
  // The way to the caches; see cache_client.h. Null where `caches` has none: it is there, but all calls fail, if
  // hasCaches() says so. That is for opaque origins.
  virtual CacheClient* cacheClient() { return nullptr; }
  virtual bool hasCaches() { return cacheClient() != nullptr; }
  // Whether the document is a secure context, where its own address does not say so (about:, blob:). Null: by the address.
  virtual std::optional<bool> secureContext() { return std::nullopt; }
  // Whether navigator.serviceWorker exists, even where there is no client for it (it throws then).
  virtual bool hasServiceWorkerContainer() { return serviceWorkerClient() != nullptr; }
  virtual bool allowsStyle(dom::Element& e) = 0;  // its attribute
  virtual bool allowsBase(const url::Url& base) = 0;
  virtual bool allowsConnection(const std::string& url) = 0;
  virtual bool hidesNonces() = 0;
  // Trusted Types; see csp::Policies.
  virtual bool requiresTrustedTypes() = 0;
  virtual bool allowsUntrusted(const std::string& sink, const std::string& source) = 0;
  virtual bool allowsTrustedTypePolicy(const std::string& name, bool isKnown) = 0;

  // For execCommand(): changes the text of a control as the user would.
  virtual bool editControl(dom::Element& /*control*/, const std::string& /*command*/, const std::string& /*text*/) { return false; }
  virtual void showCaret() {}  // scrolls to it
  // Whether the user has just done something that this could be the answer to.
  virtual bool mayUseClipboard() { return false; }
  // Whether scripts may use the Async Clipboard API now: the same, and the page is of the origin of its page.
  virtual bool mayScriptClipboard() { return false; }
  // Asks the user whether the page may read the clipboard. Returns 0 if it may not, and nothing is asked. Otherwise
  // `then` is called with the answer, unless the page goes away first.
  virtual uint32_t askClipboard(std::function<void(bool isAllowed, const std::string& text)> /*then*/) { return 0; }
  // Lets the user choose files. Returns false if they have not done anything that this could be for.
  virtual bool showPicker(dom::Element& /*input*/) { return false; }
  virtual void setClipboard(const std::string& /*text*/) {}

  virtual void setFocus(dom::Element* e) = 0;  // null: none
  virtual dom::Element* focused() = 0;
  virtual bool showsFocus() { return false; }  // as :focus-visible does
  // Shows the user what is wrong with a control.
  virtual void reportInvalid(dom::Element& control) = 0;
  // Around the dispatch of a click. The first returns the element whose
  // activation it is, perhaps after changing it already.
  virtual dom::Element* beforeClick(dom::Node& target) = 0;
  virtual void afterClick(dom::Element& activated, bool isCancelled, bool isTrusted, float x, float y) = 0;
  virtual void submit(dom::Element& form, dom::Element* submitter) = 0;  // without asking anyone

  virtual void navigate(const std::string& url, bool replace) = 0;
  virtual void reload() = 0;
  virtual void go(int offset) = 0;
  virtual uint32_t historyLength() = 0;
  // In the frame with this name, or a tab of its own. Returns that frame. The URL
  // may be empty, for one that is to be left as it is.
  virtual Frame* openWindow(const std::string& url, const std::string& name) = 0;
  // The page changes its own address, without loading anything.
  virtual void setUrl(const std::string& url, bool replace) = 0;

  virtual std::string cookies() = 0;
  virtual void setCookie(const std::string& cookie) = 0;
  // To the other tabs with pages of this origin; see World::broadcast().
  virtual void broadcast(const std::string& /*name*/, const std::string& /*message*/) {}
  // Null if the page may not have any.
  virtual StorageArea* storage(bool isSession) = 0;
  // What the page tells the browser about its service workers. Null: the document has none, and their interfaces are not there.
  virtual ServiceWorkerClient* serviceWorkerClient() { return nullptr; }
};

// One that has nothing and does nothing, for documents that are gone.
Client& nullClient();

// Whole milliseconds since 1970.
double wallTime();

using Adopted = std::vector<std::pair<const dom::DocumentFragment*, std::vector<std::shared_ptr<css::SheetModel>>>>;

// The scripts of one page and the objects they see.
class Context final : private dom::Observer {
 public:
  struct Settings {
    std::shared_ptr<World> world = nullptr;  // null: a new one
    std::shared_ptr<Frame> frame = nullptr;  // likewise
    std::string origin = {};                 // empty: that of the URL; "null" is only like itself
    std::optional<url::Url> base = {};       // for relative URLs, if not the URL
    uint32_t sandbox = 0;                    // see csp::Sandbox
    bool isWorker = false;                   // then the document is only there because something has to be
    bool isShared = false;                   // a shared worker: its global scope is SharedWorkerGlobalScope
    bool isServiceWorker = false;            // a service worker: its global scope is ServiceWorkerGlobalScope
  };
  Context(Client& client, dom::Document& document, const url::Url& url) : Context(client, document, url, Settings()) {}
  Context(Client& client, dom::Document& document, const url::Url& url, Settings settings);
  ~Context() override;
  // When the client goes. Scripts of other documents may still use this one.
  static void retire(std::unique_ptr<Context> c, std::unique_ptr<dom::Document> document);

  // That of the function which is running.
  static Context& of(js::VM& vm) { return *static_cast<Context*>(vm.realm()->host); }
  // That of the document that the node is in.
  static Context& of(const dom::Node& node) { return *static_cast<Context*>(node.document().observer); }

  // The object that stands for it in scripts.
  js::Value animationObject(const std::shared_ptr<css::Animation>& animation);
  js::VM& vm() { return vm_; }
  World& world() const { return world_; }
  Frame& frame() const { return *frame_; }
  // Another frame's window, or this one.
  js::Value windowOf(Frame& other);
  uint32_t sandbox() const { return sandbox_; }
  // Whether its own scripts run. Those of others may still use its objects.
  bool runsScripts() const { return runsScripts_; }
  Client& client() { return *client_; }
  dom::Document& document() { return document_; }
  Scripts& scripts() { return *scripts_; }
  WindowTarget& window() { return *window_; }
  js::Object* global() { return realm_->global; }
  js::Realm* realm() const { return realm_; }

  const url::Url& url() const { return url_; }
  bool isWorker() const { return isWorker_; }
  // Whether its document is fully active, so that tasks for it may run: its frame shows it, and so does every
  // frame around that. A worker has no frame that shows it, and is active as long as it runs.
  bool isFullyActive() const;
  // The copy of the service workers that the browser has told this document of. Only where serviceWorkerClient() is not null.
  ServiceWorkers& serviceWorkers();
  // The Cache API of this context: made the first time it is used. See caches.h.
  Caches& caches();
  // The worker's side of a service worker, for a context that is one.
  ServiceWorkerGlobal& serviceWorkerGlobal();
  bool isShared() const { return isShared_; }
  bool isServiceWorker() const { return isServiceWorker_; }
  // Takes the client of the page that has made this context, for as long as the context lives.
  void keepServiceClient(std::shared_ptr<ServiceWorkerClient> client) { ownedServiceClient_ = std::move(client); }
  // Only in a worker.
  struct WorkerSide {
    std::string name;
    bool isModule = false, isClosing = false;
    MessagePort* port = nullptr;  // to the one who has started it
    // Of a shared worker: its script has run, and the pages that have connected before that wait.
    bool isRunning = false;
    std::vector<std::shared_ptr<PortEnd>> connections;
  };
  WorkerSide worker;
  bool isReporting = false;  // an error, to the listeners for that
  std::string origin() const { return origin_.empty() ? url_.origin() : origin_; }
  // Those that are like no other are only like themselves.
  bool isSameOrigin(const Context& other) const { return &other.world() == &world_; }
  url::Url baseUrl() const;
  // Relative to the document; nullopt if invalid.
  std::optional<url::Url> resolve(std::string_view url) const;

  // ---- Objects ----

  template <typename T, typename... Args>
  T* make(Id id, Args&&... args) {
    return vm_.heap().make<T>(vm_.rootShape(prototype(id)), id, std::forward<Args>(args)...);
  }
  js::Object* prototype(Id id) { return prototypes_[static_cast<size_t>(id)]; }
  NodeWrapper* wrap(dom::Node& node);
  // The part of the wrapper with this name, made the first time.
  template <typename F>
  auto part(dom::Node& node, const char* name, F makePart) -> decltype(makePart()) {
    NodeWrapper* w = wrap(node);
    for (const auto& [n, o] : w->parts) {
      if (n == std::string_view(name)) return static_cast<decltype(makePart())>(o);
    }
    auto* o = makePart();
    w->parts.emplace_back(name, o);
    return o;
  }
  // The same for things that exist once, such as `navigator`.
  template <typename F>
  auto single(const char* name, F makeObject) -> decltype(makeObject()) {
    const auto it = singles_.find(name);
    if (it != singles_.end()) return static_cast<decltype(makeObject())>(it->second);
    auto* o = makeObject();
    singles_[name] = o;
    return o;
  }
  js::Object* findSingle(const char* name) const {
    const auto it = singles_.find(name);
    return it == singles_.end() ? nullptr : it->second;
  }

  js::Thrown throwDom(const char* name, const std::string& message);
  js::Object* domException(const char* name, const std::string& message);

  // Documents that scripts have made; they last while anything refers to them.
  dom::Document& createDocument();
  // What document.open(), write() and close() do to those. Scripts do not run there.
  void openDocument(dom::Document&);
  void writeDocument(dom::Document&, const std::string& html);
  void closeDocument(dom::Document&);

  // ---- Running ----

  // Calls the function and reports what it throws. Then come the jobs, if
  // nothing else is running.
  js::Value callback(js::Value function, js::Value thisValue, std::span<const js::Value> args);
  js::Value callback(js::Value function, js::Value thisValue, std::initializer_list<js::Value> args) {
    return callback(function, thisValue, std::span(args.begin(), args.size()));
  }
  // Around everything that runs scripts, so that jobs run after the outermost.
  class Entry {
   public:
    // Where scripts must not run right away, what they wait for is left to the next entry.
    enum class Then : uint8_t { Checkpoint, Nothing };
    explicit Entry(Context& c, Then then = Then::Checkpoint) : world_(c.world_), before_(world_.vm_.realm()), then_(then) {
      ++world_.depth_;
      world_.vm_.enterRealm(c.realm_);
    }
    ~Entry() {
      if (--world_.depth_ == 0 && then_ == Then::Checkpoint) world_.checkpoint();
      world_.vm_.enterRealm(before_);
    }

   private:
    World& world_;
    js::Realm* const before_;
    const Then then_;
  };
  bool isRunning() const { return world_.depth_ > 0; }
  void reportException();  // the one that the VM has, if any
  void report(js::Value error, bool isRejection = false);
  // An error of a muted script: told as "Script error." with no place and no error object, as the HTML standard says.
  void reportMuted();
  // Tells the listeners of the window or worker. Returns whether one of them has taken care of it.
  bool tell(const ScriptError& e, js::Value error);
  ScriptError describe(js::Value error);
  // Whether an attribute with this name is code, such as "onclick".
  bool isHandlerName(const std::string& name) const { return handlerNames_.contains(name); }
  const std::unordered_set<std::string>& handlerNames() const { return handlerNames_; }
  // Which script is running, and where in it.
  std::tuple<std::string, int, int> position() const;
  // Expires with this.
  std::weak_ptr<int> alive() const { return alive_; }
  // For a <canvas> that others draw, which have only this number.
  uint32_t linkCanvas(NodeWrapper* canvas);
  void showCanvas(uint32_t link, std::shared_ptr<const gfx::Bitmap> pixels, double width, double height, bool isClean);
  // The pixels of a <canvas>, once a script has used it.
  std::shared_ptr<CanvasBuffer> canvasBuffer(const dom::Element& canvas);
  // Runs it soon, as a task of its own.
  void post(std::function<void()> task);
  // Unless this is gone by then.
  void postAfter(std::chrono::milliseconds delay, std::function<void()> task);

  // As those of the client. What the handler holds is gone with this at the latest.
  uint32_t fetch(FetchRequest request, FetchHandler handler);
  void cancelFetch(uint32_t id);
  uint32_t openSocket(SocketRequest request, SocketHandler handler);
  uint32_t startWorker(WorkerSetup setup, WorkerHandler handler);
  void stopWorker(uint32_t id);
  // What the client may call back about a shared worker of this page. The page keeps `f` until it ends;
  // what is returned reaches `f` only while the page is there.
  std::function<void()> keepShared(std::function<void()> f);

  // Called after every function of the platform that a script has used.
  void afterOperation() {
    if (needsWork_) work();
  }

  // ---- Events ----

  // Returns false if something called preventDefault().
  bool dispatch(Event& event, EventTarget& target);
  bool dispatch(Event& event, dom::Node& target);
  // Makes and sends an event without further data.
  bool fire(EventTarget& target, const char* type, bool bubbles = false, bool cancelable = false);
  bool fire(dom::Node& target, const char* type, bool bubbles = false, bool cancelable = false);
  Event* event(Id id, const char* type, bool bubbles, bool cancelable,
               std::initializer_list<std::pair<const char*, js::Value>> fields = {});
  js::Value currentEvent;

  // ---- For timers ----
  struct Timer {
    js::Value callback;
    std::vector<js::Value> args;
    std::chrono::milliseconds delay{0};
    int nesting = 0;
    bool isRepeated = false;
  };
  int32_t setTimer(Timer timer);
  void clearTimer(int32_t id) { timers_.erase(id); }
  uint32_t requestFrame(js::Value callback);
  void cancelFrame(uint32_t id);
  bool wantsFrame() const;
  void runFrameCallbacks(double time);
  // After a layout. The first may change the page.
  void watchSizes();
  void watchIntersections();
  Watchers& watchers() { return *watchers_; }

  double now() const;  // milliseconds since the page began

  // ---- For the page ----

  void setUrl(const url::Url& url) {
    url_ = url;
    document_.url = url.href();
  }
  // Runs what a javascript: URL has, in this frame or another of the same origin.
  // Whether it may run is up to the policy of this document, which has the URL.
  void runUrl(const std::string& url, Frame& target);
  void runUrl(const std::string& url) { runUrl(url, *frame_); }
  // Another tab has changed the storage. A missing key: all of it is gone.
  void storageChanged(const std::optional<std::u16string>& key, const std::optional<std::u16string>& oldValue,
                      const std::optional<std::u16string>& newValue, const std::string& url);
  // Something else is selected in a text control.
  void controlSelected(dom::Element& control);
  // The user does something with what is editable. Pages hear of it before and after, and
  // can object. Returns false if nothing editable is selected. `over` is changed instead of the
  // selection.
  bool edit(const std::string& command, const std::string& value, const std::string& inputType, DataTransfer* transfer = nullptr,
            const std::optional<std::pair<dom::Position, dom::Position>>& over = std::nullopt);
  // Tells the page, which may do it itself; then copies what is selected. Not for controls.
  bool copy(bool isCut);
  // For the text of a control, which copies it itself if that is allowed. Returns what the page wants instead.
  std::optional<std::string> askToCopy(bool isCut, bool& isAllowed);
  // Returns whether the text may go into the control.
  bool paste(const std::string& text, bool isIntoControl);
  // Sends "copy", "cut" or "paste". What it returns has what the page wants to be copied.
  DataTransfer* sendClipboard(const char* type, const std::string& text, bool& isAllowed);
  // The rest is for commands.cc.
  EditMemory& editMemory();
  bool sendInput(const char* type, dom::Element& target, const std::string& inputType, const std::string& data, DataTransfer* transfer,
                 const dom::Position& from, const dom::Position& to);
  bool goInHistory(bool isBack);
  bool change(Editor& editor, const std::string& command, const std::string& value);
  // The user has moved through the history to a state of this document.
  void popState(const std::string& state, const url::Url& oldUrl);
  void viewportChanged();
  // Fonts of the page have come or failed, or new ones are wanted.
  void fontsChanged();
  // Frees nodes that nobody can reach. Only when nothing else refers to nodes.
  void sweep(std::span<dom::Node* const> kept, const std::function<void(dom::Node&)>& onFree);

  // ---- For the other parts ----

  Observers& observers() { return *world_.observers_; }
  void domChanged() { client_->documentChanged(); }
  // Those that scripts have given to the document (null) and to shadow roots.
  Adopted adoptedSheets();
  void setAdopted(dom::Node& root, js::Value sheets);
  void watchAdopted(dom::DocumentFragment& shadow) { adopting_.insert(&shadow); }
  CustomReactions& customReactions() { return *customReactions_; }
  CustomRegistry* customElements() const;  // null if no script has asked for it
  void wantWork() { needsWork_ = true; }
  // What the parser has led to, if no function of a script has.
  void settle() {
    if (needsWork_ && !isRunning()) const Entry entry(*this);
  }
  // While the parser waits for the script of a custom element, nothing can be written.
  bool isMakingElement() const { return isMakingElement_; }
  struct Mark {
    std::string name;
    double start = 0, duration = 0;
    bool isMeasure = false;
  };
  std::vector<Mark> marks;
  // The objects for animations that there are.
  std::shared_ptr<std::set<AnimationObject*>> animations = std::make_shared<std::set<AnimationObject*>>();
  // Those that there are; scripts may not hold all of them.
  std::shared_ptr<size_t> keptAlive = std::make_shared<size_t>(0);  // how many bytes will be sent even without the page
  std::shared_ptr<std::set<MessagePort*>> ports = std::make_shared<std::set<MessagePort*>>();
  std::string historyState;  // what clone.cc has made of it; empty for null
  std::vector<const dom::Element*> submitting;  // forms of which the handlers for this are running
  void setState(std::string state) {
    historyState = std::move(state);
    singles_.erase("historyState");
  }
  std::string readyState = "loading", referrer;
  double timeOrigin = 0;
  // Type and content of what a blob: URL of this document is for.
  std::optional<std::pair<std::string, std::shared_ptr<const std::string>>> blobAt(const std::string& url);
  // For the console.
  std::map<std::string, uint32_t> counts;
  std::map<std::string, double> stopwatches;
  size_t groupDepth = 0;

  // JSON.parse and JSON.stringify, whatever scripts have done to them.
  js::Value parseJson(const std::string& text);
  std::string toJson(js::Value v);
  // The time of a Date; nothing for other values.
  std::optional<double> timeOf(js::Value v);
  js::Value dateFrom(double time);

  void trace(js::Tracer& t);

 private:
  void traceAnimations(js::Tracer& t);

  friend class NodeWrapper;
  friend class World;
  class Roots;

  // What js::Host asks for.
  js::String* codeOf(js::Value v);
  bool allowsCode(const js::Host::TextCode& code);

  // dom::Observer
  void childrenChanged(const Children& change) override;
  void canvasResized(dom::Element& canvas);
  void attributeChanged(dom::Element& element, const dom::Attribute& attribute, const std::string* oldValue) override;
  void characterDataChanged(dom::Node& node, const std::string& oldValue) override;
  void slotChanged(dom::Element& slot) override;
  void adopted(dom::Element& e, dom::Document& from) override;
  dom::Element* createCustomElement(const Atom& name) override;
  void customElementInserted(dom::Element& e) override;
  bool mayHaveShadow(const dom::Element& e) override;
  // They are freed. Any context may know them.
  void forget(dom::Node& n);
  void forgetAll(const dom::Document& d);

  void install();
  void reportRejections();
  void selectionChanged();
  void cancelFetches();
  void release();  // all that refers to the engine
  void work();
  void invoke(Event& event, EventTarget& target, bool isCapturing);
  js::Value compileHandler(EventTarget& target, Listener& l);
  void timerFired(int32_t id);

  Client* client_;
  dom::Document& document_;
  url::Url url_;
  const std::string origin_;
  const std::optional<url::Url> base_;
  const uint32_t sandbox_;
  const bool runsScripts_, isWorker_, isShared_, isServiceWorker_;
  const std::shared_ptr<Frame> frame_;
  bool isRetired_ = false;
  bool evalWhenRetired_ = false;  // what allowsEvalSilently() said when it was retired
  bool isCollected_ = false;  // nothing can reach it any more
  std::unique_ptr<dom::Document> ownDocument_;  // once retired
  std::vector<std::unique_ptr<dom::Document>> documents_;  // before the world, whose wrappers point to them
  std::shared_ptr<World> keptWorld_;                       // until retired
  World& world_;
  js::VM& vm_;
  std::vector<js::Object*> prototypes_;
  std::unordered_map<std::string_view, js::Object*> singles_;
  js::Realm* realm_ = nullptr;
  WindowTarget* window_ = nullptr;
  std::unique_ptr<js::Handle<Roots>> roots_;
  std::unique_ptr<Scripts> scripts_;
  struct Written {
    explicit Written(dom::Document& d) : document(&d), parser(d) {}
    dom::Document* document;
    html::Parser parser;
  };
  std::unique_ptr<EditMemory> editMemory_;  // once something was edited
  std::unique_ptr<Written> written_;  // the last one that was written to, while open
  std::unordered_set<std::string> handlerNames_;  // such as "onclick"
  bool isCompilingHandler_ = false;
  bool needsWork_ = false;
  std::unique_ptr<CustomReactions> customReactions_;
  bool isMakingElement_ = false;
  std::unique_ptr<Watchers> watchers_;
  std::unordered_set<dom::DocumentFragment*> adopting_;  // shadow roots with sheets of their own
  std::vector<js::PromiseObject*> rejections_;   // that nobody has handled yet
  std::vector<js::PromiseObject*> reported_;
  bool isReportingScheduled_ = false;
  bool isSelectionEventDue_ = false;
  std::vector<NodeWrapper*> selectedControls_;  // that have still to be told

  std::map<int32_t, Timer> timers_;
  int32_t lastTimer_ = 0;
  int timerNesting_ = 0;
  std::map<uint32_t, js::Value> frames_;
  uint32_t lastFrame_ = 0;
  std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point lastFrameTime_{};
  bool isFrameTimerRunning_ = false;
  // What the client still has to do. It only knows the numbers, since what the
  // functions hold cannot outlive the heap.
  std::unordered_map<uint64_t, std::function<void()>> tasks_;
  uint64_t lastTask_ = 0;
  struct Fetch {
    FetchHandler handler;
    uint32_t id = 0;  // that of the client
    bool isKeptAlive = false;
  };
  std::unordered_map<uint32_t, std::shared_ptr<Fetch>> fetches_;
  uint32_t lastFetch_ = 0;
  std::vector<std::shared_ptr<SocketHandler>> sockets_;
  std::vector<std::pair<uint32_t, std::shared_ptr<WorkerHandler>>> workers_;
  std::vector<std::shared_ptr<std::function<void()>>> sharedFailures_;  // see keepShared()
  std::vector<NodeWrapper*> linkedCanvases_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
  // Of the page that made this context, once that page is gone: the copy of the service workers refers to it. Declared before
  // them, so that it outlives them.
  std::shared_ptr<ServiceWorkerClient> ownedServiceClient_;
  std::shared_ptr<ServiceWorkers> serviceWorkers_;  // made the first time it is used, after the VM is set up
  std::shared_ptr<Caches> caches_;
  std::shared_ptr<ServiceWorkerGlobal> serviceWorkerGlobal_;
};

}  // namespace twb::bindings
