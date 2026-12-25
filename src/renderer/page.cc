#include "renderer/page.h"

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "csp/sandbox.h"
#include "renderer/child_frame.h"
#include "renderer/data_url.h"

namespace twb::renderer {
namespace {

using namespace std::chrono_literals;

// How long the first paint waits for stylesheets.
constexpr auto kMaxSheetWait = 2s;
// While loading, layouts are at least this far apart, and take at most a
// quarter of the time.
constexpr auto kMinLayoutInterval = 50ms;
// How long a script that wants to know a size waits for fonts.
constexpr auto kMaxFontWait = 1s;
constexpr int kMaxImportDepth = 8;
constexpr size_t kMaxSheets = 1000;
constexpr size_t kMaxSheetBytes = 32u << 20;

constexpr std::string_view kTextPage =
    "<!DOCTYPE html><style>body{margin:8px}pre{white-space:pre-wrap;overflow-wrap:break-word;"
    "font:13px monospace;margin:0}</style><pre>";
constexpr std::string_view kUnsupportedPage =
    "<!DOCTYPE html><style>body{font:16px sans-serif;margin:3em}</style>"
    "<title>Cannot be shown</title><h1>This file cannot be shown</h1><p>TWB does not support its type yet: ";

bool isTextType(const std::string& type) {
  return type.starts_with("text/") || type == "application/json" || type == "application/javascript" ||
         type == "application/xml" || type.ends_with("+json") || type.ends_with("+xml");
}

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  }
  return s;
}

std::string percentDecoded(const std::string& s) {
  const auto digit = [](char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
  };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && digit(s[i + 1]) >= 0 && digit(s[i + 2]) >= 0) {
      out += static_cast<char>(digit(s[i + 1]) * 16 + digit(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

}  // namespace

std::string escapedHtml(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (c == '<') {
      out += "&lt;";
    } else if (c == '&') {
      out += "&amp;";
    } else if (c == '"') {
      out += "&quot;";
    } else {
      out += c;
    }
  }
  return out;
}

Page::Page(PageHost& host, const ipc::Viewport& viewport, PageOptions options)
    : host_(host),
      options_(std::move(options)),
      tab_(options_.tab ? options_.tab : std::make_shared<Tab>(host)),
      frame_(options_.frame ? options_.frame : std::make_shared<bindings::Frame>()),
      sandbox_(options_.sandbox),
      viewport_(viewport),
      fonts_(tab_->fonts),
      webFonts_(fonts_, [this](ipc::StartFetch m) { return load(std::move(m)); }, [this](const ipc::StartFetch& m) { return mayLoad(m); },
                [this](const std::string& url) {
                  const auto blob = context_ ? context_->blobAt(url) : std::nullopt;
                  return blob ? blob->second : nullptr;
                },
                [this] { ensureLayout(); }, [this] { changed(); }),
      images_(*tab_, [this](ipc::StartFetch m) { return load(std::move(m)); }, [this](const ipc::StartFetch& m) { return mayLoad(m); },
              [this](const std::string& url) {
                const auto blob = context_ ? context_->blobAt(url) : std::nullopt;
                return blob ? blob->second : nullptr;
              },
              [this](const dom::Element& e, gfx::Canvas& canvas, const gfx::Rect& place) {
                ChildFrame* const child = childOf(&e);
                if (!child || !child->page()) return;
                canvas.move(place.x, place.y);
                child->page()->draw(canvas);
                canvas.move(-place.x, -place.y);
              }),
      styles_(document_, [this](std::string_view u) {
        // For style attributes, whose URLs are relative to the document.
        const auto parsed = url::Url::parse(u, baseUrl_ ? &*baseUrl_ : nullptr);
        return parsed ? parsed->href() : std::string();
      }) {
  if (isOutermost()) {
    tab_->page = this;
    tab_->historyLength = options_.historyLength;
    frame_->owner = this;
  }
  styles_.setViewport(cssViewport());
  styles_.setStyleFilter([this](const dom::Element& e) { return allowsStyle(const_cast<dom::Element&>(e)); });
}

Page::~Page() {
  std::erase_if(tab_->plannedSubmits, [this](const Tab::Submit& one) { return one.page == this; });
  frames_.clear();
  if (isOutermost()) {
    tab_->dig();
    frame_->close();
  } else {
    host_.removeDocument(options_.document);
  }
  // What scripts hold refers to the document.
  watchedImages_.clear();
  changedImages_.clear();
  scriptFetches_.clear();
  parser_ = nullptr;
  layout_ = nullptr;
  if (context_) bindings::Context::retire(std::move(context_), std::move(ownDocument_));
}

// ---- Loading ----

bool Page::onResponseStart(const ipc::ResponseStart& m) {
  if (m.fetch != 0) {
    if (images_.onResponseStart(m) || webFonts_.onResponseStart(m)) return true;
    if (const auto it = scriptFetches_.find(m.fetch); it != scriptFetches_.end()) {
      const auto handler = it->second;
      bindings::ResponseHead head{.url = m.url,
                                  .status = m.status,
                                  .statusText = m.statusText,
                                  .mimeType = m.mimeType,
                                  .charset = m.charset,
                                  .isRedirected = m.isRedirected,
                                  .isOpaque = m.isOpaque,
                                  .isCors = m.isCors};
      for (const ipc::HttpHeader& h : m.headers) head.headers.push_back({h.name, h.value});
      handler->onStart(head);
      afterTask();
      return true;
    }
    if (const auto it = sheetFetches_.find(m.fetch); it != sheetFetches_.end()) {
      LinkedSheet& s = *it->second;
      s.url = m.url;
      s.charset = m.charset;
      s.isOpaque = m.isOpaque;
      // Another site's page or data must not be read by treating it as CSS.
      s.isCss = m.status < 400 && (m.mimeType == "text/css" ||
                                   (document_.quirksMode == dom::QuirksMode::Full && url_ &&
                                    url::Url::parse(m.url)->origin() == origin()));
      return true;
    }
    for (ChildFrame* c : children()) {
      if (c->onResponseStart(m)) return true;
    }
    return false;
  }
  if (kind_ != Kind::None) return true;
  url_ = url::Url::parse(m.url);
  baseUrl_ = ownBase();
  document_.url = m.url;
  document_.contentType = m.mimeType;
  if (baseUrl_) images_.setBaseUrl(*baseUrl_);
  status_ = m.status;
  if (m.mimeType == "text/html" || m.mimeType == "application/xhtml+xml") {
    kind_ = Kind::Html;
  } else if (m.mimeType.starts_with("image/") && m.mimeType != "image/svg+xml") {
    kind_ = Kind::Image;
  } else if (isTextType(m.mimeType)) {
    kind_ = Kind::Text;
  } else {
    kind_ = Kind::Unsupported;
  }
  // The rest is shown in a page of our own, which has nothing to be forbidden.
  if (kind_ == Kind::Html) takePolicies(m.headers);
  if (isOutermost() && url_) {
    tab_->origin = origin();
    tab_->site = url_->site();
  }
  startScripts();
  parser_ = std::make_unique<html::Parser>(document_, html::ParserOptions{.scripting = context_ && context_->runsScripts()});
  if (kind_ == Kind::Html || kind_ == Kind::Text) {
    decoder_ = std::make_unique<html::DocumentDecoder>(m.charset);
  }
  if (kind_ == Kind::Text) parser_->write(kTextPage);
  if (kind_ == Kind::Unsupported) parser_->write(std::string(kUnsupportedPage) + escapedHtml(m.mimeType));
  changed();
  return true;
}

bool Page::onResponseData(const ipc::ResponseData& m) {
  if (m.fetch != 0) {
    if (images_.onResponseData(m.fetch, m.bytes) || webFonts_.onResponseData(m.fetch, m.bytes)) return true;
    if (const auto it = scriptFetches_.find(m.fetch); it != scriptFetches_.end()) {
      const auto handler = it->second;
      handler->onData(m.bytes);
      afterTask();
      return true;
    }
    if (const auto it = sheetFetches_.find(m.fetch); it != sheetFetches_.end()) {
      std::string& bytes = it->second->bytes;
      if (bytes.size() + m.bytes.size() <= kMaxSheetBytes) bytes.append(m.bytes.begin(), m.bytes.end());
      return true;
    }
    for (ChildFrame* c : children()) {
      if (c->onResponseData(m)) return true;
    }
    return false;
  }
  if (inputEnded_) return true;
  if (kind_ == Kind::Image) imageFile_.insert(imageFile_.end(), m.bytes.begin(), m.bytes.end());
  if (decoder_) parse(decoder_->write(m.bytes));
  afterTask();
  return true;
}

bool Page::onResponseEnd(const ipc::ResponseEnd& m) {
  checkEnd(m);
  if (m.fetch != 0) {
    if (images_.onResponseEnd(m)) {
      changed();
      afterTask();
      return true;
    }
    if (webFonts_.onResponseEnd(m)) {
      tellFonts();
      afterTask();
      return true;
    }
    if (const auto handler = scriptFetches_.extract(m.fetch)) {
      handler.mapped()->onEnd(m.error);
      afterTask();
      return true;
    }
    if (const auto it = sheetFetches_.find(m.fetch); it != sheetFetches_.end()) {
      LinkedSheet& s = *it->second;
      sheetFetches_.erase(it);
      if (!m.error.empty()) s.isCss = false;
      finishSheet(s);
      changed();
      if (context_) context_->scripts().sheetsLoaded();
      afterTask();
      return true;
    }
    for (ChildFrame* c : children()) {
      if (c->onResponseEnd(m)) return true;
    }
    return false;
  }
  if (inputEnded_) return true;
  if (kind_ == Kind::None) {  // it ended before it began
    onResponseStart({0, "", 0, "text/html", "UTF-8"});
  }
  if (decoder_) parse(decoder_->finish());
  if (kind_ == Kind::Image) {
    images_.provide(url_ ? url_->href(false) : "", imageFile_);
    const std::string address = escapedHtml(document_.url);
    parser_->write("<!DOCTYPE html><title>" + address.substr(address.rfind('/') + 1) +
                   "</title><style>body{margin:0;background:#222}img{display:block;margin:auto;"
                   "max-width:100%}</style><img src=\"" + address + "\">");
    imageFile_ = {};
  }
  finishDocument();
  afterTask();
  return true;
}

void Page::parse(std::string_view text) {
  if (text.empty()) return;
  if (kind_ == Kind::Text) {
    parser_->write(escapedHtml(text));
  } else {
    parser_->write(text);
  }
  pump();
  changed();
}

void Page::finishDocument() {
  parser_->finish();
  inputEnded_ = true;
  pump();
  changed();
}

void Page::changed() {
  needsLayout_ = true;
  ++changes_;
  host_.scheduleFrame();
}

bool Page::isComplete() const {
  for (const auto& [e, child] : frames_) {
    if (child->isLoading() || (child->page() && !child->page()->isComplete())) return false;
  }
  return isDocumentDone() && (!context_ || isLoadFired_) && sheetFetches_.empty() && !images_.isWaiting() && !fonts_.isWaiting() &&
         !webFonts_.isWaiting() &&         !needsLayout_ && !needsPaint_ && layout_;
}

bool Page::takeImage(ipc::ImageDecoded& m) {
  if (images_.onDecoded(m)) {
    changed();
    afterTask();
    return true;
  }
  for (ChildFrame* c : children()) {
    if (c->page() && c->page()->takeImage(m)) return true;
  }
  return false;
}

void Page::onDecoderGone() {
  images_.onDecoderGone();
  changed();
  for (ChildFrame* c : children()) {
    if (c->page()) c->page()->onDecoderGone();
  }
  afterTask();
}

void Page::onFont(uint32_t request, const UniqueFd& file, const gfx::FontOptions& options) {
  fonts_.onFont(request, file, options);
  if (!fonts_.isWaiting()) fontsCame();
}

void Page::fontsCame() {
  webFonts_.systemChanged();
  changed();
  for (ChildFrame* c : children()) {
    if (c->page()) c->page()->fontsCame();
  }
}

// ---- Stylesheets ----

std::shared_ptr<const css::Stylesheet> Page::parseSheet(std::string_view text,
                                                        const std::string& base) {
  const auto baseUrl = url::Url::parse(base);
  return css::Stylesheet::parse(text, [&](std::string_view u) {
    const auto parsed = url::Url::parse(u, baseUrl ? &*baseUrl : nullptr);
    return parsed ? parsed->href() : std::string();
  });
}

void Page::finishSheet(LinkedSheet& s) {
  s.isLoading = false;
  if (const csp::Integrity integrity(s.integrity); s.isCss && !integrity.isEmpty() && (s.isOpaque || !integrity.matches(s.bytes))) {
    host_.console("error", "The stylesheet " + s.url + " is not what its 'integrity' says.");
    s.isCss = false;
  }
  if (s.isCss) {
    const std::span bytes(reinterpret_cast<const uint8_t*>(s.bytes.data()), s.bytes.size());
    s.sheet = parseSheet(html::decodeText(bytes, s.charset), s.url);
  }
  s.bytes = {};
}

void Page::addSheet(const std::string& address, const std::string& media, const SheetTerms& terms, int depth,
                    std::vector<css::AuthorSheet>& out) {
  std::string key = terms.mode == ipc::RequestMode::NoCors ? address : address + (terms.credentials == ipc::Credentials::Include ? " +" : " -");
  if (!terms.nonce.empty() || !terms.integrity.empty()) key += " " + terms.nonce + " " + terms.integrity;
  auto it = linkedSheets_.find(key);
  if (it == linkedSheets_.end()) {
    if (linkedSheets_.size() >= kMaxSheets) return;
    it = linkedSheets_.try_emplace(key).first;
    LinkedSheet& s = it->second;
    s.integrity = terms.integrity;
    const auto parsed = url::Url::parse(address);
    ipc::StartFetch request{.kind = ipc::FetchKind::Stylesheet,
                            .url = address,
                            .mode = terms.mode,
                            .credentials = terms.credentials,
                            .referrerPolicy = terms.referrerPolicy,
                            .nonce = terms.nonce};
    if (parsed && parsed->isHttp()) {
      s.isLoading = true;
      sheetFetches_[load(std::move(request))] = &s;
    } else if (const auto data = parsed && mayLoad(request) ? parseDataUrl(*parsed) : std::nullopt;
               data && data->mimeType == "text/css") {
      s.isCss = true;
      s.charset = data->charset;
      s.url = address;
      s.bytes.assign(data->bytes.begin(), data->bytes.end());
      finishSheet(s);
    }
  }
  const auto sheet = it->second.sheet;
  if (!sheet || !styles_.matchesMedia(media)) return;
  addImports(*sheet, depth, out);
  out.push_back({sheet, media});
}

void Page::addImports(const css::Stylesheet& sheet, int depth, std::vector<css::AuthorSheet>& out) {
  // The limit also ends cycles, and the size of the list what they multiply.
  if (depth >= kMaxImportDepth) return;
  for (const auto& import : sheet.imports()) {
    if (out.size() >= kMaxSheets) return;
    addSheet(import.url, import.media, {}, depth + 1, out);
  }
}

void Page::metaChanged(dom::Element& meta, bool isNew) {
  if (isNew && lower(meta.attributeOrEmpty("http-equiv")) == "content-security-policy" && meta.parentElement() &&
      meta.parentElement()->isHtml("head")) {
    addMetaPolicy(meta.attributeOrEmpty("content"));
  }
  if (lower(meta.attributeOrEmpty("name")) != "referrer") return;
  // Some old pages use other names.
  const std::string word = lower(meta.attributeOrEmpty("content"));
  const auto policy = word == "never"                      ? url::ReferrerPolicy::NoReferrer
                      : word == "always"                   ? url::ReferrerPolicy::UnsafeUrl
                      : word == "default"                  ? url::ReferrerPolicy::StrictOriginWhenCrossOrigin
                      : word == "origin-when-crossorigin" ? url::ReferrerPolicy::OriginWhenCrossOrigin
                                                           : url::referrerPolicyFrom(word).value_or(url::ReferrerPolicy::Default);
  if (policy != url::ReferrerPolicy::Default) referrerPolicy_ = policy;
}

// Finds the document's stylesheets, loading those that are new.
void Page::updateSheets() {
  if (sheetsChanges_ == changes_) return;
  sheetsChanges_ = changes_;
  std::vector<css::AuthorSheet> sheets;
  bool hasBase = false;
  for (dom::Node* n = document_.firstChild(); n; n = n->next(&document_)) {
    dom::Element* e = dom::asElement(n);
    if (!e) continue;
    const std::string* mediaAttribute = e->attribute("media");
    const std::string media = mediaAttribute ? *mediaAttribute : "";
    if (!context_ && policies_.hasHeader()) e->hideNonce();
    if (e->isHtml("base") && !hasBase) {
      const std::string* href = e->attribute("href");
      auto base = href ? url::Url::parse(*href, url_ ? &*url_ : nullptr) : std::nullopt;
      hasBase = href != nullptr;  // only the first one counts, even if it is refused
      if (base && base->isHttp() && allowsBase(*base)) {
        baseUrl_ = base;
        images_.setBaseUrl(*base);
      }
    } else if (!context_ && e->isHtml("meta") && metas_.insert(e).second) {
      metaChanged(*e, true);  // with scripts it is known already
    } else if (e->isHtml("style")) {
      const std::string text = e->textContent();
      InlineSheet& s = inlineSheets_[e];
      if (!s.isKnown || s.text != text) {
        const bool isAllowed = allowsInline(csp::Inline::Style, text, {.nonce = e->nonce()}, e, false);
        s = {.text = text, .sheet = isAllowed ? parseSheet(text, baseUrl_ ? baseUrl_->href() : "") : nullptr, .isKnown = true};
      }
      if (!s.sheet || !styles_.matchesMedia(media)) continue;
      addImports(*s.sheet, 0, sheets);
      sheets.push_back({s.sheet, media});
    } else if (context_ && e->isHtml("img")) {
      watchImage(*e);
    } else if (e->isHtml("link")) {
      const std::string* rel = e->attribute("rel");
      const std::string* href = e->attribute("href");
      if (!rel || !href || href->empty() || e->hasAttribute("disabled") ||
          !hasWord(*rel, "stylesheet") || hasWord(*rel, "alternate")) {
        continue;
      }
      const auto address = url::Url::parse(*href, baseUrl_ ? &*baseUrl_ : nullptr);
      if (!address) continue;
      SheetTerms terms{.referrerPolicy = url::referrerPolicyFrom(e->attributeOrEmpty("referrerpolicy")).value_or(url::ReferrerPolicy::Default)};
      if (const std::string* cors = e->attribute("crossorigin")) {
        terms.mode = ipc::RequestMode::Cors;
        terms.credentials = lower(*cors) == "use-credentials" ? ipc::Credentials::Include : ipc::Credentials::SameOrigin;
      }
      terms.nonce = e->nonce();
      terms.integrity = e->attributeOrEmpty("integrity");
      addSheet(address->href(false), media, terms, 0, sheets);
    }
  }
  if (!hasBase && ownBase()) {
    // It may have gone, or a script may have changed the address.
    baseUrl_ = ownBase();
    images_.setBaseUrl(*baseUrl_);
  }
  if (!context_) updateFrames();
  styles_.setAuthorSheets(std::move(sheets));
  webFonts_.setRules(styles_.fontFaces());
}

// Tells scripts what has become of the fonts, once the layout is as it should be.
void Page::tellFonts() {
  if (context_ && sheetFetches_.empty()) context_->fontsChanged();
}

// ---- Layout and painting ----

css::Viewport Page::cssViewport() const {
  const float s = viewport_.scale > 0 ? viewport_.scale : 1;
  return {static_cast<float>(viewport_.width) / s, static_cast<float>(viewport_.height) / s, s};
}

void Page::resize(const ipc::Viewport& viewport) {
  setViewport(viewport);
  if (context_) context_->viewportChanged();
  afterTask();
}

void Page::setViewport(const ipc::Viewport& viewport) {
  viewport_ = viewport;
  styles_.setViewport(cssViewport());
  webFonts_.setRules(styles_.fontFaces());
  nextLayout_ = {};
  changed();
  // Those in frames are told only if they have seen another size.
  if (context_ && !isOutermost() && layout_) {
    context_->post([this] { context_->viewportChanged(); });
  }
}

// Whether now is the time for a layout. If not, there will be a frame later.
bool Page::mayLayOut() {
  const auto now = Clock::now();
  const auto retry = [&](Clock::time_point when) {
    if (layoutTimer_ && *layoutTimer_ <= when) return;
    layoutTimer_ = when;
    const auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(when - now) + 1ms;
    host_.runAfter(delay, [this, when, alive = std::weak_ptr<int>(alive_)] {
      if (alive.expired()) return;
      if (layoutTimer_ == when) layoutTimer_.reset();
      host_.scheduleFrame();
    });
  };
  if (fonts_.isWaiting()) return false;  // onFont() asks for a frame
  if (now < nextLayout_) {
    retry(nextLayout_);
    return false;
  }
  updateSheets();
  if (isShown_) return true;
  // Show nothing before there is something to see, or without its style.
  if (!document_.body() && !documentDone_) return false;
  if (sheetFetches_.empty()) return isShown_ = true;
  if (!sheetDeadline_) sheetDeadline_ = now + kMaxSheetWait;
  if (now >= *sheetDeadline_) return isShown_ = true;
  retry(*sheetDeadline_);
  return false;
}

void Page::layOut(bool isForced) {
  if (overlay_.list && !overlay_.list->isConnected()) overlay_ = {};
  if (overlay_.control && !overlay_.control->isConnected()) overlay_ = {};
  const auto start = Clock::now();
  auto next = layout::Layout::create(document_, styles_, cssViewport(), webFonts_, images_, overlay_, scrollY_);
  const auto end = Clock::now();
  const bool isLoading = !documentDone_ || !sheetFetches_.empty() || images_.isWaiting();
  nextLayout_ = isLoading ? end + std::max<Clock::duration>(kMinLayoutInterval, 3 * (end - start))
                          : Clock::time_point();
  // Text set in the wrong font would only flash up; the right one is on its way.
  if (fonts_.isWaiting() && !isForced) return;
  isDraft_ = fonts_.isWaiting();
  needsLayout_ = isDraft_;
  if (!isDraft_) needsPaint_ = true;
  layoutChanges_ = changes_;
  layout_ = std::move(next);
  if (isDocumentDone()) wasLaidOutWhole_ = true;
  restoreControlScroll();
  moveTo(scrollX_, scrollY_);
  if (!hasScrolled_ && scrollGoal_) {
    moveTo(scrollGoal_->first, scrollGoal_->second);
    if (isDocumentDone() && !images_.isWaiting()) scrollGoal_.reset();
  } else if (!hasScrolled_ && url_ && url_->fragment()) {
    scrollToFragment(*url_->fragment());
  }
  if (isForced) {
    hoverIsOld_ = true;  // now would be the wrong moment to change the style
  } else {
    updateHover();
  }
}

void Page::ensureLayout() {
  if (options_.holder) options_.holder->measure();
  if (layout_ && layoutChanges_ == changes_) return;
  updateSheets();
  layOut(true);
  // Scripts measure text once, and do not come back when its fonts are here.
  const auto deadline = Clock::now() + kMaxFontWait;
  for (int i = 0; i < 3 && fonts_.isWaiting(); ++i) {
    while (fonts_.isWaiting()) {
      if (Clock::now() > deadline || !host_.waitForFont()) return;
    }
    layOut(true);
  }
}

std::optional<gfx::Frame> Page::paint() {
  if (!prepare() || !takeNeedsPaint()) return std::nullopt;
  if (auto next = textInputPlace(); true) {
    const gfx::Rect &a = next.second, &b = textInput_.second;
    if (next.first != textInput_.first || a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h) {
      textInput_ = next;
      host_.setTextInput(next.first, next.second);
    }
  }
  gfx::Frame frame = gfx::recordFrame(tab_->glyphs, [&](gfx::Canvas& canvas) { draw(canvas); });
  frame.removedImages = std::exchange(tab_->goneImages, {});
  addNewImages(frame);
  return frame;
}

bool Page::takeNeedsPaint() {
  bool isNeeded = std::exchange(needsPaint_, false);
  for (const auto& [e, child] : frames_) {
    if (child->page()) isNeeded |= child->page()->takeNeedsPaint();
  }
  return isNeeded;
}

void Page::draw(gfx::Canvas& canvas) {
  if (!layout_ || !isShown_) return;
  images_.setPainting(true);
  layout_->paint(canvas, scrollX_, scrollY_, images_, {hasFocus() ? focused() : nullptr, showsRing_}, isOutermost());
  images_.setPainting(false);
}

void Page::addNewImages(gfx::Frame& frame) {
  images_.addNewImages(frame);
  for (const auto& [e, child] : frames_) {
    if (child->page()) child->page()->addNewImages(frame);
  }
}

bool Page::prepare() {
  if (context_) context_->runFrameCallbacks();
  if (std::exchange(hoverIsOld_, false)) updateHover();
  // Hovering may lead to a second layout.
  for (int i = 0; i < 2 && (needsLayout_ || !isShown_) && kind_ != Kind::None && mayLayOut(); ++i) {
    if (needsLayout_) layOut(false);
    if (fonts_.isWaiting()) break;
  }
  if (wasLaidOutWhole_ && !std::exchange(isFocusChecked_, true) && !focused()) {
    for (dom::Node* n = document_.firstChild(); n; n = n->next(&document_)) {
      dom::Element* e = dom::asElement(n);
      if (!e || !e->hasAttribute("autofocus") || !isFocusable(*e)) continue;
      focus(e, false);
      if (needsLayout_ && !fonts_.isWaiting()) layOut(false);
      break;
    }
  }
  if (layout_ && isShown_ && !isDraft_) tellFonts();
  sweep();
  std::string title = document_.title();
  if (title != title_ && isOutermost()) host_.setTitle(title);
  title_ = std::move(title);
  for (ChildFrame* c : children()) {
    c->updateSize();
    if (c->page()) c->page()->prepare();
  }
  afterTask();
  return layout_ && isShown_ && !isDraft_;
}

// ---- Frames ----

Page* Page::of(bindings::Context& c) { return &c.client() == &bindings::nullClient() ? nullptr : static_cast<Page*>(&c.client()); }

std::string Page::origin() const {
  if (sandbox_ & csp::kNoOrigin) return "null";
  return options_.inherited ? options_.inherited->origin : url_ ? url_->origin() : "null";
}

const std::optional<url::Url>& Page::ownBase() const {
  return options_.inherited && options_.inherited->base && url_ && url_->scheme() == "about" ? options_.inherited->base : url_;
}

std::shared_ptr<bindings::World> Page::world() {
  if (!(sandbox_ & csp::kNoOrigin) && options_.inherited && options_.inherited->world) return options_.inherited->world;
  if (isOpaque()) return std::make_shared<bindings::World>();
  std::weak_ptr<bindings::World>& known = tab_->worlds[origin()];
  auto w = known.lock();
  if (!w) known = w = std::make_shared<bindings::World>();
  return w;
}

ChildFrame* Page::childOf(const dom::Element* e) const {
  const auto it = e ? frames_.find(e) : frames_.end();
  return it == frames_.end() ? nullptr : it->second.get();
}

std::vector<ChildFrame*> Page::children() const {
  std::vector<ChildFrame*> out;
  for (const auto& [e, child] : frames_) out.push_back(child.get());
  return out;
}

void Page::updateFrames() {
  std::vector<const dom::Element*> gone;
  for (const auto& [e, child] : frames_) {
    if (!e->isConnected()) gone.push_back(e);
  }
  for (const dom::Element* e : gone) removeFrame(*e);
  for (dom::Node* n = document_.firstChild(); n; n = n->next(&document_)) {
    dom::Element* e = dom::asElement(n);
    if (e && e->isHtml("iframe") && !childOf(e)) addFrame(*e);
  }
}

void Page::addFrame(dom::Element& iframe) {
  int depth = 0;
  for (const bindings::Frame* f = frame_.get(); f; f = f->parent()) ++depth;
  if (tab_->frames >= Tab::kMaxFrames || depth > Tab::kMaxFrameDepth || (options_.holder && frame_->isClosed())) return;
  auto& child = frames_[&iframe] = std::make_unique<ChildFrame>(*this, iframe);
  child->begin();
}

void Page::removeFrame(const dom::Element& iframe) {
  auto child = frames_.extract(&iframe);
  if (!child) return;
  if (framePressed_ == &iframe) framePressed_ = nullptr;
  if (frameHovered_ == &iframe) frameHovered_ = nullptr;
  child.mapped()->close();
  tab_->bury(std::shared_ptr<ChildFrame>(std::move(child.mapped())));
  // The page may have waited for it.
  runAfter(0ms, [] {});
}

void Page::frameChanged(dom::Element& iframe, const std::string& attribute) {
  ChildFrame* const child = childOf(&iframe);
  if (!attribute.empty()) {
    if (child) child->attributeChanged(attribute);
  } else if (!iframe.isConnected()) {
    removeFrame(iframe);
  } else if (!child) {
    addFrame(iframe);
  }
}

bindings::Frame* Page::frameOf(const dom::Element& iframe) {
  ChildFrame* const child = childOf(&iframe);
  return child ? &child->frame() : nullptr;
}

ipc::FetchId Page::startFrame(ipc::StartFetch request) {
  const std::string address = request.url;
  const ipc::FetchId id = host_.fetch(std::move(request));
  if (!policies_.isEmpty()) policyFetches_[id] = {csp::Load::Frame, address};
  return id;
}

void Page::navigateFrame(const std::string& address, bool replace, bindings::Context& initiator) {
  const auto target = url::Url::parse(address);
  if (Page* from = of(initiator); from && target) from->open(*target, {frame_.get()}, replace);
}

// ---- Scrolling ----

void Page::moveTo(float x, float y) {
  if (!layout_) return;
  const css::Viewport v = cssViewport();
  // Whole device pixels, so that text looks the same everywhere.
  const auto snap = [&](float p) { return std::round(p * v.scale) / v.scale; };
  x = snap(std::clamp(x, 0.f, std::max(0.f, layout_->width() - v.width)));
  y = snap(std::clamp(y, 0.f, std::max(0.f, layout_->height() - v.height)));
  if (x == scrollX_ && y == scrollY_) return;
  scrollX_ = x;
  scrollY_ = y;
  needsPaint_ = true;
  host_.scheduleFrame();
  if (context_ && !std::exchange(scrollEventIsDue_, true)) {
    context_->post([this] {
      scrollEventIsDue_ = false;
      send("scroll", document_, true);
    });
  }
}

bool Page::scrollToFragment(const std::string& fragment) {
  if (!layout_) return false;
  const std::string decoded = percentDecoded(fragment);
  const dom::Element* target = document_.elementById(fragment);
  if (!target) target = document_.elementById(decoded);
  for (const dom::Node* n = document_.firstChild(); n && !target; n = n->next(&document_)) {
    const dom::Element* e = dom::asElement(n);
    const std::string* name = e && e->isHtml("a") ? e->attribute("name") : nullptr;
    if (name && *name == decoded) target = e;
  }
  if (target) {
    const auto bounds = layout_->boundsOf(*target);
    if (bounds) moveTo(scrollX_, bounds->y);
    return bounds.has_value();
  }
  if (!decoded.empty() && lower(decoded) != "top") return false;
  moveTo(scrollX_, 0);
  return true;
}

void Page::scrollLater(float x, float y) {
  if (x > 0 || y > 0) scrollGoal_ = {x, y};
}

void Page::returnTo(const std::string& url, float x, float y, const std::string& state) {
  const auto parsed = url::Url::parse(url);
  if (parsed && url_ && context_) {
    const url::Url before = *std::exchange(url_, parsed);
    context_->setUrl(*parsed);
    changed();
    context_->popState(state, before);
  } else if (parsed) {
    url_ = parsed;
  }
  hasScrolled_ = true;
  if (context_) ensureLayout();  // a script may just have made the page that is to be scrolled
  moveTo(x, y);
  updateHover();
  afterTask();
}

void Page::surfaceLost() {
  if (isOutermost()) {
    tab_->glyphs = {};
    tab_->goneImages.clear();
  }
  images_.surfaceLost();
  for (ChildFrame* c : children()) {
    if (c->page()) c->page()->surfaceLost();
  }
  needsPaint_ = true;
}

}  // namespace twb::renderer
