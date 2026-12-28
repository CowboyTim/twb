// What a page does for its scripts.

#include <sys/random.h>

#include <cmath>

#include "base/log.h"
#include "base/strings.h"
#include "bindings/form_util.h"
#include "bindings/glue.h"
#include "csp/sandbox.h"
#include "css/presentation.h"
#include "css/font_face.h"
#include "layout/paint_values.h"
#include "layout/svg.h"
#include "renderer/child_frame.h"
#include "renderer/page.h"
#include "renderer/script_fetch.h"

namespace twb::renderer {
namespace {

// Must not occur in what is sent, so nobody may be able to guess it.
std::string newBoundary() {
  uint8_t bytes[16];
  TWB_CHECK(::getrandom(bytes, sizeof bytes, 0) == sizeof bytes);
  std::string out = "----TwbFormBoundary";
  for (const uint8_t b : bytes) {
    out += "0123456789abcdef"[b >> 4];
    out += "0123456789abcdef"[b & 15];
  }
  return out;
}

}  // namespace

// ---- Running ----

void Page::startScripts() {
  if (!options_.javascript || !url_) return;
  uint32_t limits = sandbox_;
  if (isOutermost()) {
    if (kind_ != Kind::Html || !(url_->isHttp() || isWorkerHost_)) return;
  } else if (kind_ != Kind::Html) {
    limits |= csp::kNoScripts;  // a page of our own, which others may still look at
  }
  if ((limits & csp::kNoScripts) && isOpaque()) return;  // nobody could reach it
  bindings::Client& client = *this;
  const std::string own = origin();
  context_ = std::make_unique<bindings::Context>(client, document_, *url_,
                                                 bindings::Context::Settings{.world = world(),
                                                                             .frame = frame_,
                                                                             .origin = own == url_->origin() ? "" : own,
                                                                             .base = &ownBase() == &url_ ? std::nullopt : ownBase(),
                                                                             .sandbox = limits});
  context_->referrer = options_.referrer;
  retiredCaches_.clear();  // the context that they were made for is gone now
  context_->setState(options_.historyState);
  styles_.setViewport(cssViewport());  // which says whether scripts run
}

void Page::pump() {
  if (!context_) {
    if (inputEnded_ && !documentDone_ && parser_->xml()) finishXml(*parser_->xml());
    documentDone_ = inputEnded_;
    return;
  }
  if (isHeldForClient()) return;  // the scripts wait for ClientAdded here or around; see startServiceClient()
  if (std::exchange(isPumping_, true)) return;
  bool goesOn = true;
  while (goesOn && parser_->isPaused()) {
    dom::Element* script = parser_->takeScript();
    goesOn = script && context_->scripts().parsed(*script);
    if (goesOn) parser_->resume();
  }
  isPumping_ = false;
  if (!goesOn || !inputEnded_ || documentDone_) return;
  if (parser_->xml()) finishXml(*parser_->xml());
  documentDone_ = true;
  isOpened_ = false;
  context_->scripts().parsingEnded();
}

void Page::resumeParser() {
  parser_->resume();
  pump();
  changed();
}

void Page::writeDocument(const std::string& html) {
  bindings::Scripts& scripts = context_->scripts();
  if (!documentDone_ && scripts.isParserScriptRunning()) {
    parser_->insert(html);
    while (parser_->isPaused()) {
      dom::Element* script = parser_->takeScript();
      if (!script || !scripts.parsed(*script)) break;
      parser_->resumeInserted();
    }
    return changed();
  }
  if (documentDone_) openDocument();
  if (!isOpened_) return;  // a script that is not in its place, while the rest still comes
  parser_->write(html);
  pump();
  changed();
}

void Page::openDocument() {
  if (!documentDone_) return;
  if (options_.holder) options_.holder->documentOpened();
  parser_ = nullptr;
  document_.replaceChildren(nullptr);
  document_.quirksMode = dom::QuirksMode::None;
  parser_ = std::make_unique<html::Parser>(document_, html::ParserOptions{.scripting = context_->runsScripts(), .hasShadows = true});
  context_->scripts().restart();
  // Those of the old document would hear of the new one.
  context_->window().removeAllListeners();
  context_->wrap(document_)->removeAllListeners();
  context_->readyState = "loading";
  documentDone_ = inputEnded_ = isLoadFired_ = wasLaidOutWhole_ = false;
  isOpened_ = true;
  changed();
}

void Page::closeDocument() {
  if (isOpened_ && !inputEnded_) finishDocument();
}

bool Page::hasPendingSheets() {
  updateSheets();
  return hasBlockingSheets();
}

void Page::afterTask() {
  if (context_) {
    context_->settle();
    for (const auto& wrapper : std::exchange(changedImages_, {})) {
      dom::Element& img = *dom::asElement(wrapper->get()->node);
      if (!img.isInTemplate()) watchImage(img);
    }
    settleImages();
    settleSheets();
    noticeAdopted();
  }
  fireLoad();
}

void Page::fireLoad() {
  if (isHeldForClient() || isLoadFired_ || !documentDone_ || !wasLaidOutWhole_ || !sheetFetches_.empty() || images_.isWaiting() ||
      webFonts_.isWaiting() || eventsDue_ > 0 || !sheetEvents_.empty() ||
      (context_ && (context_->isRunning() || context_->scripts().isWaiting()))) {
    return;
  }
  for (const auto& [e, child] : frames_) {
    if (child->isLoading()) return;
  }
  isLoadFired_ = true;
  if (context_) fireLoadEvents();
  if (options_.holder) options_.holder->pageLoaded(*this);
  scheduleFrame();  // whoever waits for the page to be complete looks again
}

void Page::fireLoadEvents() {
  const bindings::Context::Entry entry(*context_);
  context_->readyState = "complete";
  context_->fire(document_, "readystatechange");
  context_->fire(context_->window(), "load");
  context_->dispatch(*context_->event(bindings::Id::PageTransitionEvent, "pageshow", false, false,
                                      {{"persisted", js::Value(false)}}),
                     context_->window());
}

void Page::sweep() {
  // Right after a layout, which then refers only to what is in the document.
  if (!context_ || !layout_ || layoutChanges_ != changes_ || document_.nodeCount() < sweepAt_ || animator_.hasEvents()) return;
  std::vector<dom::Node*> kept;
  if (!documentDone_) kept = parser_->nodes();
  for (const dom::Element* e : {interaction_.hover, interaction_.active, scrollsWith_}) {
    if (e) kept.push_back(const_cast<dom::Element*>(e));
  }
  for (dom::Element* e : scrolled_) {
    if (e) kept.push_back(e);
  }
  for (dom::Element* e : {pointerTarget_, pressTarget_, dragged_, focus_, spacePressed_, showsCursorOf_}) {
    if (e) kept.push_back(e);
  }
  context_->sweep(kept, [this](dom::Node& n) {
    dom::Element* e = dom::asElement(&n);
    if (!e) return;
    inlineSheets_.erase(e);
    linkSheets_.erase(e);
    ownersChanges_ = 0;
    animator_.forget(e);
    watchedImages_.erase(e);
    scrolledControls_.erase(e);
    scrolls_.erase(e);
    if (choice_ && choice_->input == e) choice_.reset();
  });
  sweepAt_ = std::max<size_t>(2000, document_.nodeCount() * 2);
}

void Page::runAfter(std::chrono::milliseconds delay, std::function<void()> task) {
  host_.runAfter(delay, [this, task = std::move(task), alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired()) return;
    task();
    afterTask();
  });
}

// ---- Loading ----

uint32_t Page::fetch(bindings::FetchRequest request, bindings::FetchHandler handler) {
  const auto url = url::Url::parse(request.url);
  const auto own = std::make_shared<bindings::FetchHandler>(std::move(handler));
  if (auto m = url && url->isHttp() ? messageFor(request, *url) : std::nullopt) {
    const ipc::FetchId id = load(std::move(*m));
    scriptFetches_.emplace(id, own);
    return id;
  }
  const uint32_t id = ++tab_->lastLocalFetch;
  scriptFetches_.emplace(id, own);
  const bool isAllowed = mayLoad({.kind = kindOf(request.kind),
                                  .url = request.url,
                                  .nonce = request.policy.nonce,
                                  .integrity = request.policy.integrity,
                                  .isParserInserted = request.policy.isParserInserted});
  runAfter(std::chrono::milliseconds(0), [this, id, own, response = isAllowed ? localResponse(request, *context_) : std::nullopt] {
    if (!scriptFetches_.contains(id)) return;
    if (response) {
      own->onStart(response->head);
      if (scriptFetches_.contains(id) && !response->bytes.empty()) own->onData(response->bytes);
    }
    if (scriptFetches_.erase(id)) own->onEnd(response ? "" : "this address cannot be loaded");
  });
  return id;
}

void Page::cancelFetch(uint32_t id) {
  policyFetches_.erase(id);
  if (scriptFetches_.erase(id) && id < 0x80000000) host_.cancelFetch(id);
  dropWorkerDocument(id);
}

// ---- WebSockets ----

uint32_t Page::openSocket(bindings::SocketRequest request, bindings::SocketHandler handler) {
  if (request.url.starts_with("ws:") && policies_.upgradesRequests()) request.url.insert(2, 1, 's');
  // The policies know them as what they begin with.
  const bool isAllowed = allowsConnection("http" + request.url.substr(2));
  const uint32_t id = isAllowed ? host_.openSocket({.url = std::move(request.url), .document = options_.document, .protocols = std::move(request.protocols)})
                                : ++tab_->lastLocalFetch;
  sockets_.emplace(id, std::make_shared<bindings::SocketHandler>(std::move(handler)));
  if (!isAllowed) runAfter(std::chrono::milliseconds(0), [this, id] { onSocket(ipc::SocketClosed{id, 1006, "", false, "the policy of the page forbids it"}); });
  return id;
}

void Page::sendToSocket(uint32_t id, bool isText, std::string message) { host_.sendToSocket(id, isText, std::move(message)); }

void Page::closeSocket(uint32_t id, uint16_t code, const std::string& reason) { host_.closeSocket(id, code, reason); }

template <typename Message, typename Use>
bool Page::withSocket(const Message& m, Use use) {
  if (const auto it = sockets_.find(m.socket); it != sockets_.end()) {
    const auto handler = it->second;
    if constexpr (std::is_same_v<Message, ipc::SocketClosed>) sockets_.erase(it);
    use(*handler);
    afterTask();
    return true;
  }
  const auto frames = children();
  return std::any_of(frames.begin(), frames.end(), [&](ChildFrame* c) { return c->page() && c->page()->onSocket(m); });
}

bool Page::onSocket(const ipc::SocketOpened& m) {
  return withSocket(m, [&](bindings::SocketHandler& h) { h.onOpen(m.protocol); });
}
bool Page::onSocket(const ipc::SocketData& m) {
  return withSocket(m, [&](bindings::SocketHandler& h) { h.onMessage(m.isText, m.isLast, m.bytes); });
}
bool Page::onSocket(const ipc::SocketSent& m) {
  return withSocket(m, [&](bindings::SocketHandler& h) { h.onSent(m.bytes); });
}
bool Page::onSocket(const ipc::SocketClosed& m) {
  return withSocket(m, [&](bindings::SocketHandler& h) {
    if (!m.problem.empty()) host_.console("error", "a WebSocket has failed: " + m.problem);
    h.onClosed(m.code, m.reason, m.isClean);
  });
}

// ---- Clipboard ----

// A frame of another origin than its page may not use the clipboard at all.
// Every frame up to the outermost page counts, since a frame inside another of another origin is no better off.
bool Page::isOfOtherOrigin() const {
  if (isOutermost()) return false;
  // An opaque origin is like no other, so it is never the origin of the page.
  if (isOpaque()) return true;
  const Page& parent = options_.holder->parent();
  return parent.origin() != origin() || parent.isOfOtherOrigin();
}

bool Page::mayScriptClipboard() { return !isOfOtherOrigin() && mayUseClipboard(); }

uint32_t Page::askClipboard(std::function<void(bool, const std::string&)> then) {
  // Each one holds a promise of the page, so the number is limited; the browser answers each one soon.
  constexpr size_t kMaxClipboardReads = 16;
  if (!mayScriptClipboard() || clipboardReads_.size() >= kMaxClipboardReads) return 0;
  // Unique in the tab, since the answer is for the page that asked, whichever of its frames that is.
  const uint32_t request = ++tab_->lastClipboardRead;
  clipboardReads_.emplace(request, std::move(then));
  host_.askClipboard({request});
  return request;
}

bool Page::onClipboardAnswer(const ipc::ClipboardAnswer& m) {
  if (const auto it = clipboardReads_.find(m.request); it != clipboardReads_.end()) {
    auto then = std::move(it->second);
    clipboardReads_.erase(it);
    // The promise that it settles may have reactions: they run when the entry ends.
    if (context_) {
      const bindings::Context::Entry entry(*context_);
      then(m.isAllowed, m.text);
    } else {
      then(m.isAllowed, m.text);
    }
    return true;
  }
  const auto frames = children();
  return std::any_of(frames.begin(), frames.end(), [&](ChildFrame* c) { return c->page() && c->page()->onClipboardAnswer(m); });
}

// ---- Files ----

bool Page::chooseFiles(dom::Element& input) {
  if (tab_->leaving > 0) return false;
  if (!mayUseClipboard()) {
    host_.console("warning", "Files can only be chosen in answer to something that the user does.");
    return false;
  }
  if (choice_) return true;  // the user is at it
  std::vector<std::string> accept;
  const std::string& all = input.attributeOrEmpty("accept");
  for (size_t at = 0; at < all.size() && accept.size() < 100;) {
    const size_t end = std::min(all.find(',', at), all.size());
    std::string one(trimHttpSpace(std::string_view(all).substr(at, end - at)));
    if (!one.empty() && one.size() <= 200) accept.push_back(std::move(one));
    at = end + 1;
  }
  choice_ = Choice{.id = ++tab_->lastChoice, .input = &input, .kept = nullptr, .files = {}};
  if (context_) choice_->kept = std::make_shared<js::Handle<bindings::NodeWrapper>>(context_->vm(), context_->wrap(input));
  host_.askForFiles({.request = choice_->id, .isMultiple = input.hasAttribute("multiple"), .accept = std::move(accept)});
  return true;
}

bool Page::onFile(ipc::GiveFile m) {
  if (choice_ && choice_->id == m.request) {
    if (auto file = Content::File::of(std::move(m.file))) {
      choice_->files.push_back(std::make_shared<const dom::File>(dom::File{Content(std::move(file)), std::move(m.name), std::move(m.type), static_cast<double>(m.modified)}));
    }
    return true;
  }
  const auto frames = children();
  return std::any_of(frames.begin(), frames.end(), [&](ChildFrame* c) { return c->page() && c->page()->onFile(std::move(m)); });
}

bool Page::onFilesGiven(const ipc::FilesGiven& m) {
  if (choice_ && choice_->id == m.request) {
    Choice done = std::move(*choice_);
    choice_.reset();
    dom::Element& input = *done.input;
    if (!dom::isInput(input, dom::InputType::File)) return true;  // any more
    if (m.isCancelled || done.files.empty()) {
      send("cancel", input, true);
    } else {
      if (!input.hasAttribute("multiple")) done.files.resize(1);
      dom::setFiles(input, std::move(done.files));
      controlChanged(input, true, true);
    }
    afterTask();
    return true;
  }
  const auto frames = children();
  return std::any_of(frames.begin(), frames.end(), [&](ChildFrame* c) { return c->page() && c->page()->onFilesGiven(m); });
}

// ---- Images ----

void Page::imageChanged(dom::Element& img) {
  watchedImages_.erase(&img);
  // Loading starts later, as other attributes that matter may follow this one.
  changedImages_.push_back(std::make_shared<js::Handle<bindings::NodeWrapper>>(context_->vm(), context_->wrap(img)));
}

// Starts loading it, also if it is not in the document.
void Page::watchImage(dom::Element& img) {
  if (!context_) return;
  std::string source = img.attributeOrEmpty("src");
  if (source.empty()) source = img.attributeOrEmpty("srcset");
  const auto it = watchedImages_.find(&img);
  if (it != watchedImages_.end() && it->second.source == source) return;
  if (source.empty() && !img.hasAttribute("src")) return void(watchedImages_.erase(&img));
  WatchedImage& w = watchedImages_[&img];
  w.source = std::move(source);
  w.wrapper = std::make_shared<js::Handle<bindings::NodeWrapper>>(context_->vm(), context_->wrap(img));
  images_.stateOf(img);
  // It may be there already, but its event never comes at once.
  runAfter(std::chrono::milliseconds(0), [] {});
}

void Page::settleImages() {
  if (context_->isRunning()) return;
  for (auto& [e, w] : watchedImages_) {
    if (!w.wrapper) continue;
    const bindings::ImageState state = images_.stateOf(*e);
    if (!state.isComplete) continue;
    ++eventsDue_;
    context_->post([this, wrapper = std::exchange(w.wrapper, nullptr), hasFailed = state.hasFailed] {
      --eventsDue_;
      context_->fire(*wrapper->get(), hasFailed ? "error" : "load");
    });
  }
}

// The same for a <style> or <link>.
void Page::watchSheet(dom::Element& e, const LinkedSheet* file, const css::Stylesheet* sheet) {
  if (!context_) return;
  sheetEvents_.push_back({std::make_shared<js::Handle<bindings::NodeWrapper>>(context_->vm(), context_->wrap(e)), file, {}});
  if (sheet) {
    for (const auto& import : sheet->imports()) sheetEvents_.back().imports.push_back(linkedSheet(import.url, {}));
  }
  runAfter(std::chrono::milliseconds(0), [] {});
}

void Page::settleSheets() {
  if (context_->isRunning() || sheetEvents_.empty()) return;
  for (SheetEvent& e : std::exchange(sheetEvents_, {})) {
    const bool isLoading = (e.file && e.file->isLoading) ||
                           std::any_of(e.imports.begin(), e.imports.end(), [](const LinkedSheet* s) { return s && s->isLoading; });
    if (isLoading) {
      sheetEvents_.push_back(std::move(e));
      continue;
    }
    const auto isBad = [](const LinkedSheet* s) { return s && !s->sheet; };
    const bool hasFailed = isBad(e.file) || std::any_of(e.imports.begin(), e.imports.end(), isBad);
    ++eventsDue_;
    context_->post([this, wrapper = std::move(e.wrapper), hasFailed] {
      --eventsDue_;
      context_->fire(*wrapper->get(), hasFailed ? "error" : "load");
    });
  }
}

bool Page::hasBlockingSheets() const {
  return std::any_of(sheetFetches_.begin(), sheetFetches_.end(), [](const auto& f) { return f.second->isWanted; });
}

// ---- What is where ----

css::Viewport Page::viewport() {
  if (options_.holder) options_.holder->measure();
  return cssViewport();
}

bool Page::matchesMedia(const std::string& query) {
  if (options_.holder) options_.holder->measure();
  return styles_.matchesMedia(query);
}

void Page::setFocus(dom::Element* e) {
  focus(e, false, true);
  if (e && options_.holder) options_.holder->focusFrame();
}

bindings::Metrics Page::metrics(const dom::Element& e) {
  ensureLayout();
  const layout::Layout::Found* f = layout_ ? layout_->find(e) : nullptr;
  if (!f) return {};
  bindings::Metrics m;
  m.hasBox = true;
  m.isBlock = f->box->kind != layout::Box::Kind::Inline;
  m.border = f->isFixed ? f->rect : f->rect.translated(-scrollX_, -scrollY_);
  m.area = f->isFixed ? f->area : f->area.translated(-scrollX_, -scrollY_);
  const layout::Box& b = *f->box;
  m.grid = b.usedGrid;
  m.holdsFixed = b.holdsFixed;
  m.margin = b.margin;
  m.padding = b.padding;
  m.inset = b.insetArea;
  if (&e == document_.documentElement()) {
    m.clientWidth = cssViewport().width;
    m.clientHeight = cssViewport().height;
    m.scrollWidth = layout_->width();
    m.scrollHeight = layout_->height();
  } else if (b.kind == layout::Box::Kind::Block || b.kind == layout::Box::Kind::Replaced) {
    m.clientLeft = b.borderWidth.left;
    m.clientTop = b.borderWidth.top;
    m.clientWidth = std::max(0.f, b.width - b.borderWidth.left - b.borderWidth.right);
    m.clientHeight = std::max(0.f, b.height - b.borderWidth.top - b.borderWidth.bottom);
    m.scrollWidth = b.reach.w;
    m.scrollHeight = b.reach.h;
  }
  return m;
}

std::optional<css::ComputedStyle> Page::style(const dom::Element& e, std::optional<css::PseudoElement> pseudo) {
  if (options_.holder) options_.holder->measure();
  updateSheets();
  std::vector<const dom::Element*> chain;
  for (const dom::Element* p = &e; p; p = p->flatParent()) chain.push_back(p);
  // What no slot shows has no style.
  if (document_.hasShadows() && e.isConnected() && chain.back()->parent() != &e.document()) return std::nullopt;
  // Asking for a style is what makes transitions start, so those need a layout.
  bool isUpToDate = layout_ && layoutChanges_ == changes_;
  bool isAnimated = !animator_.isEmpty();
  for (;;) {
    css::ComputedStyle s;
    bool isHidden = !e.isConnected();
    for (size_t i = chain.size(); i-- > 0;) {
      s = styles_.styleFor(*chain[i], i + 1 == chain.size() ? nullptr : &s);
      isAnimated |= css::Animator::concerns(s);
      isHidden |= s.display == css::Display::None;
    }
    auto out = pseudo ? styles_.styleForPseudo(e, *pseudo, s) : std::optional(s);
    isAnimated |= out && css::Animator::concerns(*out);
    if (!isAnimated && !isUpToDate && !isHidden && out) {
      // Without a layout, but a transition that begins later starts from here.
      constexpr size_t kMaxAsked = 1000;
      if (asked_.size() < kMaxAsked) asked_[{&e, pseudo}] = std::make_shared<const css::ComputedStyle>(*out);
    }
    if (!isAnimated || std::exchange(isUpToDate, true)) return out;
    ensureLayout();
  }
}

bindings::Overlap Page::overlap(const dom::Element& target, const dom::Node* root, const bindings::Margins& margin, const bindings::Margins& ofScrollers) {
  ensureLayout();
  if (!layout_) return {};
  const bool isFromParent = options_.holder && (!root || &root->document() != &document_);
  const dom::Element* const own = isFromParent ? nullptr : dom::asElement(root);
  const gfx::Rect all{0, 0, cssViewport().width, cssViewport().height};
  // What is within a picture is not a box.
  std::optional<gfx::Rect> shape;
  if (target.ns() == dom::Namespace::Svg && !layout_->find(target)) {
    const auto g = svgGeometry(target);
    if (!g || !g->isShown) return {.root = gfx::Rect{}};
    shape = layout::svg::mapped(g->box, g->onScreen);
  }
  const auto found = layout_->overlapOf(target, shape, own, all, scrollX_, scrollY_, isFromParent ? bindings::Margins{} : margin, ofScrollers);
  bindings::Overlap out{found.isIntersecting, found.target, found.seen, found.root};
  if (!isFromParent) return out;
  // The frame may be cut off itself. Another site does not get to know what around it is like.
  Page& parent = options_.holder->parent();
  const bool isAlike = parent.origin() == origin() && origin() != "null";
  const bindings::Overlap around = parent.overlap(options_.holder->element(), root, isAlike ? margin : bindings::Margins{}, isAlike ? ofScrollers : bindings::Margins{});
  out.root = isAlike ? around.root : std::nullopt;
  if (!out.isIntersecting) return out;
  const gfx::Rect place = options_.holder->area();
  const float s = parent.cssViewport().scale;
  const gfx::Rect part = around.seen.translated(-place.x / s, -place.y / s);
  const float left = std::max(part.x, out.seen.x), top = std::max(part.y, out.seen.y);
  const float right = std::min(part.right(), out.seen.right()), bottom = std::min(part.bottom(), out.seen.bottom());
  out.isIntersecting = around.isIntersecting && right >= left && bottom >= top;
  if (out.isIntersecting) out.seen = {left, top, right - left, bottom - top};
  return out;
}

dom::Element* Page::elementAt(float x, float y) {
  ensureLayout();
  if (!layout_) return nullptr;
  auto* node = const_cast<dom::Node*>(layout_->nodeAt(x + scrollX_, y + scrollY_, scrollX_, scrollY_).node);
  dom::Element* e = dom::asElement(node);
  if (e || !node) return e;
  return node->parentElement() ? node->parentElement() : node->flatParent();
}

std::vector<dom::Element*> Page::elementsAt(float x, float y) {
  ensureLayout();
  std::vector<dom::Element*> out;
  if (!layout_) return out;
  for (const dom::Node* n : layout_->nodesAt(x + scrollX_, y + scrollY_, scrollX_, scrollY_)) {
    auto* const node = const_cast<dom::Node*>(n);
    dom::Element* const e = dom::asElement(node) ? dom::asElement(node) : node->parentElement() ? node->parentElement() : node->flatParent();
    if (e && std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
  }
  return out;
}

void Page::scrollTo(float x, float y) {
  ensureLayout();
  hasScrolled_ = true;
  moveTo(x, y);
}

// ---- Going elsewhere ----

std::optional<Page::Place> Page::newTab(ipc::LinkTarget how) {
  // One that has to stay limited is not possible yet.
  if (!(sandbox_ & (csp::kNoPopups | csp::kNoEscape))) return Place{nullptr, how};
  host_.console("error", "The sandbox of this frame forbids to open a tab.");
  return std::nullopt;
}

std::optional<Page::Place> Page::placeFor(const std::string& name, bool isByUser) {
  const std::string n = toAsciiLower(name);
  bindings::Frame* f = nullptr;
  if (n.empty() || n == "_self") {
    f = frame_.get();
  } else if (n == "_parent") {
    f = frame_->parent() ? frame_->parent() : frame_.get();
  } else if (n == "_top") {
    f = &frame_->top();
  } else if (n != "_blank") {
    const std::function<bindings::Frame*(bindings::Frame&)> find = [&](bindings::Frame& in) -> bindings::Frame* {
      if (in.name == name) return &in;
      for (bindings::Frame* child : in.children()) {
        if (bindings::Frame* found = find(*child)) return found;
      }
      return nullptr;
    };
    f = find(*frame_);
    if (!f) f = find(frame_->top());
  }
  if (!f) return newTab(ipc::LinkTarget::NewTab);
  const bool isForbidden = f->isWithin(*frame_) ? false
                           : f->parent()        ? (sandbox_ & csp::kSandboxed) != 0
                                                : (sandbox_ & (isByUser ? csp::kNoTopNavigationByUser : csp::kNoTopNavigation)) != 0;
  if (!isForbidden) return Place{f};
  host_.console("error", "The sandbox of this frame forbids to load something else around it.");
  return std::nullopt;
}

void Page::open(const url::Url& target, const Place& place, bool replace, url::ReferrerPolicy policy) {
  if (!isOutermost() && frame_->isClosed()) return;
  // Nothing that a page starts while it is left may go out.
  if (tab_->leaving > 0) return;
  if (place.frame) std::erase_if(tab_->plannedSubmits, [&](const Tab::Submit& one) { return one.frame == place.frame; });
  if (target.scheme() == "javascript") {
    if (!context_ || !place.frame) return;
    return context_->post([this, frame = place.frame->shared_from_this(), href = target.href()] { context_->runUrl(href, *frame); });
  }
  Page* const other = place.frame == frame_.get() ? this : place.frame && !place.frame->parent() ? tab_->page : nullptr;
  if (other && other->url_ && target.fragment() && target.href(false) == other->url_->href(false)) {
    return other->moveToFragment(target, replace);
  }
  // Only the browser's own pages link to each other.
  const bool isInternal = target.scheme() == "twb" && url_ && url_->scheme() == "twb" && isOutermost();
  const bool isInFrame = place.frame && place.frame->parent();
  if (!target.isHttp() && !isInternal && !isInFrame) return;
  leave({.url = target.href(), .target = place.tab, .replace = replace, .referrerPolicy = policy}, place);
}

void Page::leave(ipc::FollowLink link, const Place& place) {
  // Links, forms and planned submits all go this way.
  if (tab_->leaving > 0) return;
  if (place.frame && place.frame->parent()) {
    return static_cast<ChildFrame*>(place.frame->owner)->navigate(std::move(link), *this);
  }
  link.target = place.frame ? ipc::LinkTarget::Current : place.tab;
  link.referrerPolicy = effective(link.referrerPolicy);
  link.mayDownload = !(sandbox_ & csp::kNoDownloads);
  // The browser would name the address of the whole page, which others do not know.
  if (origin() != tab_->origin) link.referrerPolicy = url::ReferrerPolicy::NoReferrer;
  host_.followLink(std::move(link));
}

void Page::moveToFragment(const url::Url& target, bool replace) {
  hasScrolled_ = true;
  if (target.href() != url_->href()) {
    const url::Url before = *std::exchange(url_, target);
    if (isOutermost()) {  // the history knows nothing about frames yet
      if (!replace) ++tab_->historyLength;  // until the browser says how many there are
      host_.wentToPart({.url = target.href(), .replace = replace});
    }
    if (context_) {
      context_->setUrl(target);
      context_->setState("");
      context_->post([this, before] { context_->popState(context_->historyState, before); });
    }
  }
  if (context_) ensureLayout();
  scrollToFragment(*target.fragment());
}

void Page::navigate(const std::string& address, bool replace) {
  // While the page is still loading nobody would want to come back to it.
  if (const auto target = url::Url::parse(address)) open(*target, {frame_.get()}, replace || !isLoadFired_);
}

// There is no history of what frames have shown yet, and going back must not
// take the whole page away.
void Page::go(int offset) {
  if (tab_->leaving > 0) return;
  if (offset == 0) return reload();
  if (isOutermost()) return host_.goInHistory(offset);
  host_.console("warning", "TWB does not keep the history of frames yet.");
}

void Page::reload() {
  if (tab_->leaving > 0) return;
  if (options_.holder) return options_.holder->reload();
  host_.goInHistory(0);
}

bindings::Frame* Page::openWindow(const std::string& address, const std::string& name) {
  const auto place = placeFor(name.empty() ? "_blank" : name, false);
  if (!place) return nullptr;
  if (const auto target = url::Url::parse(address)) open(*target, *place, false);
  return place->frame;
}

void Page::setUrl(const std::string& address, bool replace) {
  const auto target = url::Url::parse(address);
  if (!target) return;
  url_ = target;
  context_->setUrl(*target);
  changed();  // what is relative to it leads elsewhere now
  if (!isOutermost()) return;
  if (!replace) ++tab_->historyLength;
  host_.wentToPart({.url = target->href(), .replace = replace, .state = ipc::Bytes::of(context_->historyState)});
}

void Page::submit(dom::Element& form, dom::Element* submitter) {
  if (sandbox_ & csp::kNoForms) return host_.console("error", "The sandbox of this frame forbids to send forms.");
  if (tab_->leaving > 0) return;
  const dom::Submission s = dom::submissionOf(
      form, submitter,
      dom::entriesOf(form, submitter, static_cast<int>(imageX_), static_cast<int>(imageY_)), newBoundary());
  if (s.isDialog) {
    for (dom::Element* p = form.parentElement(); p; p = p->parentElement()) {
      if (p->isHtml("dialog")) return p->removeAttribute("open");
    }
    return;
  }
  const auto place = placeFor(s.target, true);
  if (!place) return;
  auto target = s.url.empty() ? url_ : url::Url::parse(s.url, baseUrl_ ? &*baseUrl_ : nullptr);
  if (!target) return;
  if (!allowsTarget("form-action", *target)) return;
  if (target->scheme() == "javascript") return open(*target, *place, false);
  if (!target->isHttp()) return;
  ipc::FollowLink link;
  if (s.isPost) {
    auto body = ipc::RequestBody::of(s.body);
    if (!body) return host_.console("error", "The form is too large to be sent, or a file in it cannot be read.");
    link.url = target->href();
    link.post.push_back(std::move(*body));
    link.contentType = s.contentType;
  } else {
    // The entries take the place of what the address had there.
    const std::string whole = target->href(false);
    link.url = whole.substr(0, whole.find('?')) + "?" + s.query + (target->fragment() ? "#" + *target->fragment() : "");
  }
  if (!context_) return leave(std::move(link), *place);
  // A button replaces what its handler has sent by submit(), and any other
  // navigation of the same frame does so, too.
  auto& all = tab_->plannedSubmits;
  if (submitter) std::erase_if(all, [&](const Tab::Submit& one) { return one.form == &form; });
  const uint64_t number = ++tab_->lastSubmit;
  all.push_back({number, this, &form, place->frame});
  context_->post([this, number, link = std::make_shared<ipc::FollowLink>(std::move(link)), place = *place,
                  frame = place->frame ? place->frame->shared_from_this() : nullptr] {
    const bool isWanted = std::erase_if(tab_->plannedSubmits, [&](const Tab::Submit& one) { return one.number == number; }) > 0;
    // A document that has been unloaded sends nothing that it had only planned.
    if (isWanted && !isUnloaded_ && (!frame || !frame->isClosed())) leave(std::move(*link), place);
  });
}

// ---- What is kept ----

std::string Page::cookies() { return isOpaque() ? "" : host_.cookies(selfUrl().href(false), options_.document); }
void Page::setCookie(const std::string& cookie) {
  if (!isOpaque()) host_.setCookie(selfUrl().href(false), cookie, options_.document);
}
// There is only that of the page. What is opaque is not even like itself.
bindings::StorageArea* Page::storage(bool isSession) { return isOpaque() || origin() != tab_->origin ? nullptr : host_.storage(isSession); }

// As with the storage, only documents of the tab's own origin have a part in it.
void Page::broadcast(const std::string& name, const std::string& message) {
  hub().tell(name, message);
  if (!isOpaque() && origin() == tab_->origin) host_.broadcast(name, message);
}
void Page::onBroadcast(const std::string& name, const std::string& message) {
  // Those of one origin share a World, so the first one that is found reaches all.
  const std::function<bool(Page&)> tell = [&](Page& p) {
    if (p.context_ && !p.isOpaque() && p.origin() == tab_->origin) {
      p.context_->world().broadcast(name, message, p.origin());
      p.hub().tell(name, message);
      return true;
    }
    for (ChildFrame* c : p.children()) {
      if (c->page() && tell(*c->page())) return true;
    }
    return false;
  };
  tell(*this);
  afterTask();
}

void Page::onStorageChanged(const std::optional<std::u16string>& key, const std::optional<std::u16string>& oldValue,
                            const std::optional<std::u16string>& newValue, const std::string& url) {
  if (context_ && !isOpaque() && origin() == tab_->origin) context_->storageChanged(key, oldValue, newValue, url);
  for (ChildFrame* c : children()) {
    if (c->page()) c->page()->onStorageChanged(key, oldValue, newValue, url);
  }
  afterTask();
}

// ---- Canvas ----

void Page::canvasChanged() {
  if (std::exchange(needsPaint_, true)) return;
  host_.scheduleFrame();
}

std::optional<bindings::SvgGeometry> Page::svgGeometry(const dom::Element& e) {
  using gfx::Affine;
  ensureLayout();
  if (!layout_) return std::nullopt;
  // What draws nothing has no place of its own, but what is around it has one.
  Affine within;
  const layout::Layout::InPicture* f = nullptr;
  const dom::Element* at = &e;
  while (at && at->ns() == dom::Namespace::Svg && !(f = layout_->findInPicture(*at))) {
    if (const auto t = css::readSvgTransform(at->attributeOrEmpty("transform"))) {
      Affine own;
      for (const css::SvgFunction& one : *t) own = own * one.matrix();
      within = own * within;
    }
    at = at->parentElement();
  }
  if (!f) return std::nullopt;
  bindings::SvgGeometry g;
  g.isShown = at == &e;
  if (g.isShown) g.box = f->box;
  g.transform = f->toPicture * within;
  Affine out = Affine::translation(static_cast<double>(f->x), static_cast<double>(f->y));
  if (const gfx::Transform* const t = f->transform) out = Affine{t->a, t->b, t->c, t->d, t->e, t->f} * out;
  if (!f->isFixed) out = Affine::translation(-static_cast<double>(scrollX_), -static_cast<double>(scrollY_)) * out;
  g.onScreen = out * g.transform;
  return g;
}

std::optional<bindings::SvgOutline> Page::svgOutline(const dom::Element& shape, float width, float height) {
  const auto s = style(shape, std::nullopt);
  if (!s) return std::nullopt;
  layout::SvgOutline o = layout::outlineOf(shape, *s, width, height, cssViewport());
  return bindings::SvgOutline{std::move(o.path), o.rule, std::move(o.line)};
}

gfx::TextLine Page::shapeText(const css::ComputedStyle& style, const std::string& text) {
  // What is drawn stays as it is, so the fonts have to be there now.
  while (true) {
    gfx::TextLine line = layout::shapeLine(webFonts_, style, text);
    if (!fonts_.isWaiting() || !host_.waitForFont()) return line;
  }
}
std::optional<std::vector<gfx::Filter>> Page::filtersFrom(const std::string& text, const css::ComputedStyle& font) {
  const auto style = css::parseOnto(css::Prop::Filter, text, font);
  if (!style) return std::nullopt;
  return layout::filtersOf(*style, css::Prop::Filter, 1);
}
const gfx::Font* Page::fontOf(const css::ComputedStyle& style) {
  while (true) {
    const gfx::Font* const font = webFonts_.fontFor(style, layout::FontProvider::kAnyCharacter);
    if (font || !fonts_.isWaiting() || !host_.waitForFont()) return font;
  }
}

}  // namespace twb::renderer
