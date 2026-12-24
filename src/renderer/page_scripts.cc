// What a page does for its scripts.

#include <sys/random.h>

#include <cmath>

#include "base/log.h"
#include "bindings/form_util.h"
#include "bindings/glue.h"
#include "renderer/data_url.h"
#include "renderer/page.h"

namespace twb::renderer {
namespace {

using bindings::FetchRequest;

ipc::FetchKind kindOf(FetchRequest::Kind k) {
  switch (k) {
    case FetchRequest::Kind::Script: return ipc::FetchKind::Script;
    case FetchRequest::Kind::Module: return ipc::FetchKind::Module;
    case FetchRequest::Kind::Fetch: break;
  }
  return ipc::FetchKind::Fetch;
}

ipc::CacheMode modeOf(FetchRequest::Cache c) {
  switch (c) {
    case FetchRequest::Cache::NoStore: return ipc::CacheMode::NoStore;
    case FetchRequest::Cache::Reload: return ipc::CacheMode::Bypass;
    case FetchRequest::Cache::NoCache: return ipc::CacheMode::Validate;
    case FetchRequest::Cache::ForceCache: return ipc::CacheMode::PreferCache;
    case FetchRequest::Cache::Default: break;
  }
  return ipc::CacheMode::Normal;
}

ipc::RedirectMode modeOf(FetchRequest::Redirect r) {
  return r == FetchRequest::Redirect::Error    ? ipc::RedirectMode::Error
         : r == FetchRequest::Redirect::Manual ? ipc::RedirectMode::Manual
                                               : ipc::RedirectMode::Follow;
}

ipc::RequestMode modeOf(FetchRequest::Mode m) {
  return m == FetchRequest::Mode::NoCors       ? ipc::RequestMode::NoCors
         : m == FetchRequest::Mode::SameOrigin ? ipc::RequestMode::SameOrigin
                                               : ipc::RequestMode::Cors;
}

ipc::Credentials credentialsOf(FetchRequest::Credentials c) {
  return c == FetchRequest::Credentials::Omit      ? ipc::Credentials::Omit
         : c == FetchRequest::Credentials::Include ? ipc::Credentials::Include
                                                   : ipc::Credentials::SameOrigin;
}

ipc::SharedBlob blobOf(const std::string& s) {
  return ipc::SharedBlob::create({reinterpret_cast<const uint8_t*>(s.data()), s.size()});
}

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
  bindings::Client& client = *this;
  context_ = std::make_unique<bindings::Context>(client, document_, *url_);
  context_->referrer = options_.referrer;
  context_->setState(options_.historyState);
}

void Page::pump() {
  if (!context_) {
    documentDone_ = inputEnded_;
    return;
  }
  if (std::exchange(isPumping_, true)) return;
  bool goesOn = true;
  while (goesOn && parser_->isPaused()) {
    dom::Element* script = parser_->takeScript();
    goesOn = script && context_->scripts().parsed(*script);
    if (goesOn) parser_->resume();
  }
  isPumping_ = false;
  if (!goesOn || !inputEnded_ || documentDone_) return;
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
  parser_ = nullptr;
  document_.replaceChildren(nullptr);
  document_.quirksMode = dom::QuirksMode::None;
  parser_ = std::make_unique<html::Parser>(document_, html::ParserOptions{.scripting = true});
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
  return !sheetFetches_.empty();
}

void Page::afterTask() {
  if (!context_) return;
  for (const auto& wrapper : std::exchange(changedImages_, {})) watchImage(*dom::asElement(wrapper->get()->node));
  settleImages();
  fireLoad();
}

void Page::fireLoad() {
  if (isLoadFired_ || !documentDone_ || !wasLaidOutWhole_ || !sheetFetches_.empty() || images_.isWaiting() ||
      imageEventsDue_ > 0 || context_->isRunning() || context_->scripts().isWaiting()) {
    return;
  }
  isLoadFired_ = true;
  const bindings::Context::Entry entry(*context_);
  context_->readyState = "complete";
  context_->fire(document_, "readystatechange");
  context_->fire(context_->window(), "load");
  context_->dispatch(*context_->event(bindings::Id::PageTransitionEvent, "pageshow", false, false,
                                      {{"persisted", js::Value(false)}}),
                     context_->window());
  scheduleFrame();  // whoever waits for the page to be complete looks again
}

void Page::sweep() {
  // Right after a layout, which then refers only to what is in the document.
  if (!context_ || !layout_ || layoutChanges_ != changes_ || document_.nodeCount() < sweepAt_) return;
  std::vector<dom::Node*> kept;
  if (!documentDone_) kept = parser_->nodes();
  for (const dom::Element* e : {interaction_.hover, interaction_.active}) {
    if (e) kept.push_back(const_cast<dom::Element*>(e));
  }
  for (dom::Element* e : {pointerTarget_, pressTarget_, dragged_, focus_, spacePressed_, showsCursorOf_}) {
    if (e) kept.push_back(e);
  }
  context_->sweep(kept, [this](dom::Node& n) {
    dom::Element* e = dom::asElement(&n);
    if (!e) return;
    inlineSheets_.erase(e);
    watchedImages_.erase(e);
    scrolledControls_.erase(e);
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

uint32_t Page::fetch(FetchRequest request, bindings::FetchHandler handler) {
  const auto url = url::Url::parse(request.url);
  const auto own = std::make_shared<bindings::FetchHandler>(std::move(handler));
  if (url && url->isHttp() && request.body.size() <= ipc::kMaxRequestBody) {
    ipc::StartFetch m{.kind = kindOf(request.kind),
                      .url = url->href(false),
                      .mode = modeOf(request.mode),
                      .credentials = credentialsOf(request.credentials),
                      .referrerPolicy = request.referrerPolicy,
                      .method = request.method,
                      .redirect = modeOf(request.redirect),
                      .cacheMode = modeOf(request.cache),
                      .nonce = request.policy.nonce,
                      .integrity = request.policy.integrity,
                      .isParserInserted = request.policy.isParserInserted};
    for (bindings::HttpHeader& h : request.headers) m.headers.push_back({std::move(h.name), std::move(h.value)});
    if (request.hasBody) m.body.push_back(blobOf(request.body));
    const ipc::FetchId id = load(std::move(m));
    scriptFetches_.emplace(id, own);
    return id;
  }
  const uint32_t id = ++lastLocalFetch_;
  scriptFetches_.emplace(id, own);
  const bool isAllowed = mayLoad({.kind = kindOf(request.kind),
                                  .url = request.url,
                                  .nonce = request.policy.nonce,
                                  .integrity = request.policy.integrity,
                                  .isParserInserted = request.policy.isParserInserted});
  auto data = url && isAllowed ? parseDataUrl(*url) : std::nullopt;
  runAfter(std::chrono::milliseconds(0), [this, id, own, data = std::move(data), address = request.url] {
    if (!scriptFetches_.contains(id)) return;
    if (data) {
      own->onStart({.url = address,
                    .status = 200,
                    .statusText = "OK",
                    .mimeType = data->mimeType,
                    .charset = data->charset,
                    .headers = {{"Content-Type", data->mimeType}}});
      if (scriptFetches_.contains(id) && !data->bytes.empty()) own->onData(data->bytes);
    }
    if (scriptFetches_.erase(id)) own->onEnd(data ? "" : "this address cannot be loaded");
  });
  return id;
}

void Page::cancelFetch(uint32_t id) {
  policyFetches_.erase(id);
  if (scriptFetches_.erase(id) && id < 0x80000000) host_.cancelFetch(id);
}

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
  if (source.empty()) return void(watchedImages_.erase(&img));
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
    ++imageEventsDue_;
    context_->post([this, wrapper = std::exchange(w.wrapper, nullptr), hasFailed = state.hasFailed] {
      --imageEventsDue_;
      context_->fire(*wrapper->get(), hasFailed ? "error" : "load");
    });
  }
}

// ---- What is where ----

bindings::Metrics Page::metrics(const dom::Element& e) {
  ensureLayout();
  const layout::Layout::Found* f = layout_ ? layout_->find(e) : nullptr;
  if (!f) return {};
  bindings::Metrics m;
  m.hasBox = true;
  m.border = f->isFixed ? f->rect : f->rect.translated(-scrollX_, -scrollY_);
  const layout::Box& b = *f->box;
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
    m.scrollWidth = std::max(m.clientWidth, b.overflow.right() - b.x - b.borderWidth.left);
    m.scrollHeight = std::max(m.clientHeight, b.overflow.bottom() - b.y - b.borderWidth.top);
  }
  return m;
}

std::optional<css::ComputedStyle> Page::style(const dom::Element& e, std::optional<css::PseudoElement> pseudo) {
  updateSheets();
  std::vector<const dom::Element*> chain;
  for (const dom::Element* p = &e; p; p = p->parentElement()) chain.push_back(p);
  css::ComputedStyle s;
  for (size_t i = chain.size(); i-- > 0;) s = styles_.styleFor(*chain[i], i + 1 == chain.size() ? nullptr : &s);
  return pseudo ? styles_.styleForPseudo(e, *pseudo, s) : std::optional(s);
}

dom::Element* Page::elementAt(float x, float y) {
  ensureLayout();
  if (!layout_) return nullptr;
  auto* node = const_cast<dom::Node*>(layout_->nodeAt(x + scrollX_, y + scrollY_, scrollX_, scrollY_).node);
  dom::Element* e = dom::asElement(node);
  return e || !node ? e : node->parentElement();
}

void Page::scrollTo(float x, float y) {
  ensureLayout();
  hasScrolled_ = true;
  moveTo(x, y);
}

void Page::scrollIntoView(const dom::Element& e) {
  ensureLayout();
  const auto bounds = layout_ ? layout_->boundsOf(e) : std::nullopt;
  if (!bounds) return;
  hasScrolled_ = true;
  const bool isBeside = bounds->x < scrollX_ || bounds->right() > scrollX_ + cssViewport().width;
  moveTo(isBeside ? bounds->x : scrollX_, bounds->y);
}

// ---- Going elsewhere ----

ipc::LinkTarget Page::targetOf(const std::string& name) {
  std::string n;
  for (const char c : name) n += c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
  return n.empty() || n == "_self" || n == "_parent" || n == "_top" ? ipc::LinkTarget::Current : ipc::LinkTarget::NewTab;
}

void Page::open(const url::Url& target, ipc::LinkTarget where, bool replace, url::ReferrerPolicy policy) {
  if (target.scheme() == "javascript") {
    if (!context_ || where != ipc::LinkTarget::Current) return;
    return context_->post([this, href = target.href()] { context_->runUrl(href); });
  }
  if (where == ipc::LinkTarget::Current && url_ && target.fragment() && target.href(false) == url_->href(false)) {
    return moveToFragment(target, replace);
  }
  // Only the browser's own pages link to each other.
  const bool isInternal = target.scheme() == "twb" && url_ && url_->scheme() == "twb";
  if (!target.isHttp() && !isInternal) return;
  host_.followLink({.url = target.href(), .target = where, .replace = replace, .referrerPolicy = effective(policy)});
}

void Page::moveToFragment(const url::Url& target, bool replace) {
  hasScrolled_ = true;
  if (target.href() != url_->href()) {
    const url::Url before = *std::exchange(url_, target);
    if (!replace) ++options_.historyLength;  // until the browser says how many there are
    host_.wentToPart({.url = target.href(), .replace = replace});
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
  if (const auto target = url::Url::parse(address)) open(*target, ipc::LinkTarget::Current, replace || !isLoadFired_);
}

void Page::openWindow(const std::string& address) {
  if (const auto target = url::Url::parse(address)) open(*target, ipc::LinkTarget::NewTab, false);
}

void Page::setUrl(const std::string& address, bool replace) {
  const auto target = url::Url::parse(address);
  if (!target) return;
  url_ = target;
  context_->setUrl(*target);
  changed();  // what is relative to it leads elsewhere now
  if (!replace) ++options_.historyLength;
  host_.wentToPart({.url = target->href(), .replace = replace, .state = ipc::Bytes::of(context_->historyState)});
}

void Page::submit(dom::Element& form, dom::Element* submitter) {
  const dom::Submission s = dom::submissionOf(
      form, submitter,
      dom::entriesOf(form, submitter, static_cast<int>(imageX_), static_cast<int>(imageY_)), newBoundary());
  if (s.isDialog) {
    for (dom::Element* p = form.parentElement(); p; p = p->parentElement()) {
      if (p->isHtml("dialog")) return p->removeAttribute("open");
    }
    return;
  }
  auto target = s.url.empty() ? url_ : url::Url::parse(s.url, baseUrl_ ? &*baseUrl_ : nullptr);
  if (!target) return;
  if (!allowsTarget("form-action", *target)) return;
  if (target->scheme() == "javascript") return open(*target, targetOf(s.target), false);
  if (!target->isHttp()) return;
  ipc::FollowLink link{.target = targetOf(s.target), .referrerPolicy = effective(url::ReferrerPolicy::Default)};
  if (s.isPost) {
    if (s.body.size() > ipc::kMaxRequestBody) return host_.console("error", "The form is too large to be sent.");
    link.url = target->href();
    link.post.push_back(blobOf(s.body));
    link.contentType = s.contentType;
  } else {
    // The entries take the place of what the address had there.
    const std::string whole = target->href(false);
    link.url = whole.substr(0, whole.find('?')) + "?" + s.query + (target->fragment() ? "#" + *target->fragment() : "");
  }
  host_.followLink(std::move(link));
}

// ---- What is kept ----

std::string Page::cookies() { return host_.cookies(url_->href(false)); }
void Page::setCookie(const std::string& cookie) { host_.setCookie(url_->href(false), cookie); }
bindings::StorageArea* Page::storage(bool isSession) { return host_.storage(isSession); }

void Page::onStorageChanged(const std::optional<std::u16string>& key, const std::optional<std::u16string>& oldValue,
                            const std::optional<std::u16string>& newValue, const std::string& url) {
  if (context_) context_->storageChanged(key, oldValue, newValue, url);
  afterTask();
}

}  // namespace twb::renderer
