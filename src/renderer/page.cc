#include "renderer/page.h"
#include "renderer/script_fetch.h"

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/service_worker.h"
#include "bindings/objects.h"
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

bool isXmlType(const std::string& type) { return type == "text/xml" || type == "application/xml" || type.ends_with("+xml"); }

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  }
  return s;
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
              [this](const dom::Element& e) { return context_ ? context_->canvasBuffer(e) : nullptr; },
              [this](const dom::Element& e, gfx::Canvas& canvas, const gfx::Rect& place) {
                ChildFrame* const child = childOf(&e);
                if (!child || !child->page()) return;
                canvas.move(place.x, place.y);
                child->page()->draw(canvas);
                canvas.move(-place.x, -place.y);
              },
              fonts_),
      styles_(document_, [this](std::string_view u) {
        // For style attributes, whose URLs are relative to the document.
        const auto parsed = url::Url::parse(u, baseUrl_ ? &*baseUrl_ : nullptr);
        return parsed ? parsed->href() : std::string();
      }),
      animator_([this](const dom::Element& e, std::optional<css::PseudoElement> pseudo) {
        if (const auto it = asked_.find({&e, pseudo}); it != asked_.end()) return it->second;
        return layout_ ? layout_->styleOf(e, pseudo) : nullptr;
      }) {
  if (isOutermost()) {
    tab_->page = this;
    tab_->historyLength = options_.historyLength;
    frame_->owner = this;
  }
  isHidden_ = tab_->isHidden;
  // Its context does this if it has scripts.
  document_.selection().onChange = [this] { selectionChanged(); };
  styles_.setAnimator(&animator_);
  styles_.setViewport(cssViewport());
  styles_.setStyleFilter([this](const dom::Element& e) { return allowsStyle(const_cast<dom::Element&>(e)); });
}

Page::~Page() {
  if (serviceClient_) {
    // A frame's document is no longer controlled when the frame removes it: the router forgets it then, after this. The page
    // of the tab is never removed, so its state is set here.
    if (isOutermost()) host_.setControlled(options_.document, PageHost::Controlled::No);
    host_.toBrowser(ipc::RemoveServiceClient{.document = options_.document});
    // A context that is retired may still use the client, through the copy of the service workers that it has, so the
    // context takes it over; it lives as long as the context does.
    if (context_) context_->keepServiceClient(std::move(serviceClient_));
  }
  // The reads that the page asked for go with it, while its script context is still there.
  clipboardReads_.clear();
  std::erase_if(tab_->plannedSubmits, [this](const Tab::Submit& one) { return one.page == this; });
  frames_.clear();
  endWorkers();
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
  sockets_.clear();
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
      bindings::ResponseHead head = headFrom(m);
      head.document = takeWorkerDocument(m.fetch);
      handler->onStart(head);
      afterTask();
      return true;
    }
    if (const auto it = workerFetches_.find(m.fetch); it != workerFetches_.end()) {
      const auto handler = it->second;
      if (handler->onStart) handler->onStart(m, takeWorkerDocument(m.fetch));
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
  const bool isXml = isXmlType(m.mimeType);
  if (m.mimeType == "text/html" || isXml) {
    kind_ = Kind::Html;
  } else if (m.mimeType.starts_with("image/")) {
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
  document_.isXmlDocument = isXml;
  document_.isHtml = !isXml;
  startServiceClient();  // before any script or other request of the document
  startScripts();
  parser_ = std::make_unique<html::Parser>(document_, html::ParserOptions{.scripting = context_ && context_->runsScripts(), .isXml = isXml, .hasShadows = true});
  if (kind_ == Kind::Html || kind_ == Kind::Text) {
    decoder_ = std::make_unique<html::DocumentDecoder>(m.charset, isXml);
  }
  if (kind_ == Kind::Text) parser_->write(kTextPage);
  if (kind_ == Kind::Unsupported) parser_->write(std::string(kUnsupportedPage) + escapedHtml(m.mimeType));
  changed();
  return true;
}

bool Page::onFetchProgress(const ipc::FetchProgress& m) {
  if (const auto it = scriptFetches_.find(m.fetch); it != scriptFetches_.end()) {
    const auto handler = it->second;
    if (handler->onSent) handler->onSent(m.sent);
    afterTask();
    return true;
  }
  if (const auto it = workerFetches_.find(m.fetch); it != workerFetches_.end()) {
    const auto handler = it->second;
    if (handler->onSent) handler->onSent(m.sent);
    return true;
  }
  const auto frames = children();
  return std::any_of(frames.begin(), frames.end(), [&](ChildFrame* c) { return c->page() && c->page()->onFetchProgress(m); });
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
    if (const auto it = workerFetches_.find(m.fetch); it != workerFetches_.end()) {
      const auto handler = it->second;
      if (handler->onData) handler->onData(m.bytes);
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
  dropWorkerDocument(m.fetch);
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
    if (const auto handler = workerFetches_.extract(m.fetch)) {
      handler.mapped()->onEnd(m);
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

void Page::finishXml(const html::XmlParser& parser) {
  dom::Element* const root = document_.documentElement();
  if (const auto& error = parser.error()) {
    dom::Element& e = document_.createElement("parsererror");
    e.append(document_.createText("This page has an error in line " + std::to_string(error->line) + ", column " + std::to_string(error->column) + ": " +
                                  error->message + ". What comes before it is below."));
    if (dom::Element* const body = document_.body()) {
      body->insertBefore(e, body->firstChild());
    } else if (root && root->isHtml("html")) {
      root->append(e);
    } else {
      dom::Element& html = document_.createElement("html");
      dom::Element& in = document_.createElement("body");
      html.append(in);
      in.append(e);
      if (root) in.append(*root);
      document_.append(html);
    }
    return;
  }
  // Data that is not meant to be looked at is shown as it was sent.
  if (!isOutermost()) return;
  for (const dom::Node* n = &document_; n; n = n->next(&document_)) {
    const dom::Element* const e = dom::asElement(n);
    if (e && (e->ns() == dom::Namespace::Html || e->ns() == dom::Namespace::Svg)) return;
  }
  dom::Element& html = document_.createElement("html");
  dom::Element& body = document_.createElement("body");
  dom::Element& pre = document_.createElement("pre");
  html.append(body);
  body.append(pre);
  pre.append(document_.createText(parser.text()));
  document_.replaceChildren(&html);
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
  if (images_.isRunning(m.request)) {  // another frame, which changes nothing about the layout
    images_.onDecoded(m);
    planNextFrame();
    return true;
  }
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

namespace {

css::UrlResolver resolverFor(const std::string& base) {
  return [baseUrl = url::Url::parse(base)](std::string_view u) {
    const auto parsed = url::Url::parse(u, baseUrl ? &*baseUrl : nullptr);
    return parsed ? parsed->href() : std::string();
  };
}
bool isCssType(const dom::Element& style) {
  const std::string type = style.attributeOrEmpty("type");
  return type.empty() || lower(type) == "text/css";
}

}  // namespace

std::shared_ptr<const css::Stylesheet> Page::parseSheet(std::string_view text, const std::string& base) {
  return css::Stylesheet::parse(text, resolverFor(base));
}

void Page::finishSheet(LinkedSheet& s) {
  s.isLoading = false;
  if (const csp::Integrity integrity(s.integrity); s.isCss && !integrity.isEmpty() && (s.isOpaque || !integrity.matches(s.bytes))) {
    host_.console("error", "The stylesheet " + s.url + " is not what its 'integrity' says.");
    s.isCss = false;
  }
  if (s.isCss) {
    const std::span bytes(reinterpret_cast<const uint8_t*>(s.bytes.data()), s.bytes.size());
    // It may say itself what it is written in, or else is like the document.
    std::string fallback = document_.encoding;
    constexpr std::string_view kStart = "@charset \"";
    if (const size_t end = s.bytes.find("\";", kStart.size()); s.bytes.starts_with(kStart) && end < 1024) {
      const auto own = html::encodingFromLabel(s.bytes.substr(kStart.size(), end - kStart.size()));
      if (own) fallback = own->starts_with("UTF-16") ? "UTF-8" : *own;
    }
    s.sheet = parseSheet(html::decodeText(bytes, s.charset, fallback), s.url);
  }
  s.bytes = {};
}

Page::LinkedSheet* Page::linkedSheet(const std::string& address, const SheetTerms& terms) {
  std::string key = terms.mode == ipc::RequestMode::NoCors ? address : address + (terms.credentials == ipc::Credentials::Include ? " +" : " -");
  if (!terms.nonce.empty() || !terms.integrity.empty()) key += " " + terms.nonce + " " + terms.integrity;
  auto it = linkedSheets_.find(key);
  if (it == linkedSheets_.end()) {
    if (linkedSheets_.size() >= kMaxSheets) return nullptr;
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
  return &it->second;
}

void Page::addSheet(const std::shared_ptr<const css::Stylesheet>& original, css::SheetModel* model, const std::string& media, int depth,
                    std::vector<css::AuthorSheet>& out) {
  if (!original || (model && model->isDisabled)) return;
  const std::string& condition = model && model->media ? *model->media : media;
  if (!styles_.matchesMedia(condition)) return;
  const auto sheet = model ? model->sheet() : original;
  addImports(*sheet, model, depth, out);
  out.push_back({sheet, condition});
}

void Page::addImports(const css::Stylesheet& sheet, const css::SheetModel* model, int depth, std::vector<css::AuthorSheet>& out) {
  // The limit also ends cycles, and the size of the list what they multiply.
  if (depth >= kMaxImportDepth) return;
  for (const auto& import : sheet.imports()) {
    if (out.size() >= kMaxSheets) return;
    LinkedSheet* const file = linkedSheet(import.url, {});
    if (!file) continue;
    file->isWanted = true;
    css::SheetModel* imported = nullptr;
    if (model) {
      if (const auto it = model->imports.find(import.url); it != model->imports.end()) imported = it->second.get();
    }
    addSheet(file->sheet, imported, import.media, depth + 1, out);
  }
}

std::shared_ptr<const css::Stylesheet> Page::parseSharedSheet(const std::string& text) {
  const std::string base = baseUrl_ ? baseUrl_->href() : "";
  std::weak_ptr<const css::Stylesheet>& known = sheetsByText_[base + "\n" + text];
  auto sheet = known.lock();
  if (!sheet) known = sheet = parseSheet(text, base);
  if (sheetsByText_.size() > 1000) std::erase_if(sheetsByText_, [](const auto& s) { return s.second.expired(); });
  return sheet;
}

Page::InlineSheet& Page::inlineSheet(dom::Element& e) {
  InlineSheet& s = inlineSheets_[&e];
  const dom::Text* const only = e.firstChild() == e.lastChild() ? dom::asText(e.firstChild()) : nullptr;
  if (s.isKnown && only && only->data == s.text) return s;
  const std::string text = e.textContent();
  if (!s.isKnown || s.text != text) {
    const bool isAllowed = allowsInline(csp::Inline::Style, text, {.nonce = e.nonce()}, &e, false);
    s = {.text = text, .sheet = isAllowed ? parseSharedSheet(text) : nullptr, .isKnown = true};
    watchSheet(e, nullptr, s.sheet.get());
  }
  return s;
}

std::vector<dom::Element*> Page::sheetOwners(const dom::DocumentFragment* shadow) {
  if (ownersChanges_ != changes_) updateSheets();
  std::vector<dom::Element*> out;
  const auto it = sheetOwners_.find(shadow);
  if (it == sheetOwners_.end()) return out;
  for (dom::Element* e : std::vector<dom::Element*>(it->second)) {
    if (sheetOf(*e)) out.push_back(e);
  }
  return out;
}

std::shared_ptr<css::SheetModel> Page::sheetOf(const dom::Element& element) {
  auto& e = const_cast<dom::Element&>(element);
  if (!e.isConnected() || &e.document() != &document_) return nullptr;
  if (e.isStyle()) {
    if (!isCssType(e)) return nullptr;
    InlineSheet& s = inlineSheet(e);
    if (s.sheet && !s.model) s.model = std::make_shared<css::SheetModel>(s.sheet, resolverFor(baseUrl_ ? baseUrl_->href() : ""));
    return s.model;
  }
  if (!e.isHtml("link")) return nullptr;
  if (ownersChanges_ != changes_) updateSheets();
  const auto it = linkSheets_.find(&e);
  if (it == linkSheets_.end() || !it->second.file || !it->second.file->sheet) return nullptr;
  SheetOfLink& s = it->second;
  if (!s.model || s.original != s.file->sheet) {
    s.original = s.file->sheet;
    s.model = std::make_shared<css::SheetModel>(s.original, resolverFor(s.file->url));
    s.model->href = s.file->url;
    s.model->isReadable = !s.file->isOpaque;
  }
  return s.model;
}

std::shared_ptr<css::SheetModel> Page::importedSheet(css::SheetModel& from, const std::string& url) {
  const std::string address = from.resolve(url);
  if (const auto it = from.imports.find(address); it != from.imports.end()) return it->second;
  const auto file = linkedSheets_.find(address);
  if (file == linkedSheets_.end() || !file->second.sheet) return nullptr;
  auto model = std::make_shared<css::SheetModel>(file->second.sheet, resolverFor(file->second.url));
  model->href = file->second.url;
  model->isReadable = !file->second.isOpaque;
  return from.imports[address] = model;
}

void Page::sheetChanged() {
  const bool areOwnersKnown = ownersChanges_ == changes_;
  changed();
  if (areOwnersKnown) ownersChanges_ = changes_;
}

bool Page::registerProperty(std::shared_ptr<const css::PropertyRule> rule) {
  if (!styles_.registerProperty(std::move(rule))) return false;
  sheetChanged();
  return true;
}

// Scripts may change the list without calling anything here.
void Page::noticeAdopted() {
  if (!context_) return;
  auto now = context_->adoptedSheets();
  if (now == adopted_) return;
  adopted_ = std::move(now);
  sheetChanged();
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
  noticeAdopted();
  if (sheetsChanges_ == changes_) return;
  sheetsChanges_ = ownersChanges_ = changes_;
  sheetOwners_.clear();
  for (auto& [e, link] : linkSheets_) link.file = nullptr;
  css::StyleEngine::ShadowSheets shadows;
  std::unordered_map<const dom::DocumentFragment*, size_t> shadowIndex;
  std::vector<css::AuthorSheet> ofDocument;
  const auto sheetsOf = [&](const dom::DocumentFragment* shadow) -> std::vector<css::AuthorSheet>& {
    if (!shadow) return ofDocument;
    const auto [it, isNew] = shadowIndex.try_emplace(shadow, shadows.size());
    if (isNew) shadows.emplace_back(shadow, std::vector<css::AuthorSheet>());
    return shadows[it->second].second;
  };
  bool hasBase = false;
  for (dom::Node* n = document_.firstChild(); n; n = n->nextWithShadows(&document_)) {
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
    } else if (e->isStyle()) {
      if (!isCssType(*e)) continue;
      const dom::DocumentFragment* const shadow = e->shadowTree();
      sheetOwners_[shadow].push_back(e);
      const InlineSheet& s = inlineSheet(*e);
      addSheet(s.sheet, s.model.get(), media, 0, sheetsOf(shadow));
    } else if (context_ && e->isHtml("img")) {
      watchImage(*e);
    } else if (e->isHtml("link")) {
      const std::string* rel = e->attribute("rel");
      const std::string* href = e->attribute("href");
      if (!rel || !href || href->empty() || e->hasAttribute("disabled") ||
          !(hasWord(*rel, "stylesheet") || hasWord(*rel, "preload")) || hasWord(*rel, "alternate")) {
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
      SheetOfLink& s = linkSheets_[e];
      const bool isPreload = !hasWord(*rel, "stylesheet");
      // Anything else that is to be loaded early is loaded when it is needed.
      if (isPreload && lower(e->attributeOrEmpty("as")) != "style") {
        static const LinkedSheet kNone;
        if (s.told != &kNone) watchSheet(*e, nullptr, nullptr);
        s.told = &kNone;
        continue;
      }
      s.file = linkedSheet(address->href(false), terms);
      if (s.file && s.told != s.file) watchSheet(*e, s.file, s.file->sheet.get());
      s.told = s.file;
      if (isPreload) {
        s.file = nullptr;  // nothing of it applies yet
        continue;
      }
      const dom::DocumentFragment* const shadow = e->shadowTree();
      sheetOwners_[shadow].push_back(e);
      if (s.file) s.file->isWanted = true;
      if (s.model && (!s.file || s.original != s.file->sheet)) s.model = nullptr;
      if (s.file) addSheet(s.file->sheet, s.model.get(), media, 0, sheetsOf(shadow));
    }
  }
  if (!hasBase && ownBase()) {
    // It may have gone, or a script may have changed the address.
    baseUrl_ = ownBase();
    images_.setBaseUrl(*baseUrl_);
  }
  for (const auto& [shadow, models] : adopted_) {
    for (const auto& model : models) {
      if (!model->isDisabled) sheetsOf(shadow).push_back({model->sheet(), model->media.value_or("")});
    }
  }
  if (!context_) updateFrames();
  styles_.setAuthorSheets(std::move(ofDocument));
  styles_.setShadowSheets(std::move(shadows));
  webFonts_.setRules(styles_.fontFaces());
}

// Tells scripts what has become of the fonts, once the layout is as it should be.
void Page::tellFonts() {
  if (context_ && sheetFetches_.empty()) context_->fontsChanged();
}

// ---- Layout and painting ----

css::Viewport Page::cssViewport() const {
  const float s = viewport_.scale > 0 ? viewport_.scale : 1;
  return {static_cast<float>(viewport_.width) / s, static_cast<float>(viewport_.height) / s, s, context_ && context_->runsScripts()};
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
  // Those that scripts asked for before must not keep the page from being shown.
  if (isShown_ && needsLayout_ && now < nextLayout_) {
    retry(nextLayout_);
    return false;
  }
  updateSheets();
  if (isShown_) return true;
  // Show nothing before there is something to see, or without its style.
  if (!document_.body() && !documentDone_) return false;
  if (!hasBlockingSheets()) return isShown_ = true;
  isHeldUp_ = true;
  if (!sheetDeadline_) sheetDeadline_ = now + kMaxSheetWait;
  if (now >= *sheetDeadline_) return isShown_ = true;
  retry(*sheetDeadline_);
  return false;
}

void Page::layOut(bool isForced) {
  if (overlay_.list && !overlay_.list->isConnected()) overlay_ = {};
  if (overlay_.control && !overlay_.control->isConnected()) overlay_ = {};
  const auto start = Clock::now();
  animator_.beginLayout();
  auto next = layout::Layout::create(document_, styles_, cssViewport(), webFonts_, images_, overlay_, scrollY_);
  animator_.endLayout();
  asked_.clear();
  const auto end = Clock::now();
  const bool isLoading = !documentDone_ || !sheetFetches_.empty() || images_.isWaiting();
  nextLayout_ = isLoading ? end + std::max<Clock::duration>(kMinLayoutInterval, 3 * (end - start))
                          : Clock::time_point();
  // Text set in the wrong font would only flash up; the right one is on its way.
  if (fonts_.isWaiting() && !isForced) {
    isHeldUp_ = true;
    return;
  }
  isDraft_ = fonts_.isWaiting();
  if (!isDraft_) isHeldUp_ = false;
  needsLayout_ = isDraft_;
  if (!isDraft_) needsPaint_ = true;
  layoutChanges_ = changes_;
  layout_ = std::move(next);
  if (isDocumentDone()) wasLaidOutWhole_ = true;
  restoreControlScroll();
  restoreScroll();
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

// ---- Animations ----

double Page::animate() {
  frameStart_ = Clock::now();
  const double now = context_ ? context_->now() : std::chrono::duration<double, std::milli>(frameStart_ - start_).count();
  {
    // Promises are told about it before there are any events.
    std::optional<bindings::Context::Entry> entry;
    if (context_ && !animator_.isEmpty()) entry.emplace(*context_);
    if (animator_.tick(now) && !restyleAnimated()) {
      needsLayout_ = true;  // in this very frame
      ++changes_;
    }
  }
  sendAnimationEvents();
  return now;
}

// Most of what is animated leaves everything where it is.
bool Page::restyleAnimated() {
  if (!layout_ || needsLayout_ || layoutChanges_ != changes_) return false;
  std::vector<layout::Layout::Restyle> changes;
  for (const css::Animator::Touched& t : animator_.touched()) changes.push_back({t.element, t.pseudo, t.props});
  const bool isDone = layout_->restyle(changes, [&](const layout::Layout::Restyle& r, const css::ComputedStyle* around) {
    if (!r.pseudo) return std::optional(styles_.styleFor(*r.element, around));
    return around ? styles_.styleForPseudo(*r.element, *r.pseudo, *around) : std::nullopt;
  }, styles_, webFonts_, images_);
  if (!isDone) return false;
  needsPaint_ = true;
  moveTo(scrollX_, scrollY_);
  hoverIsOld_ = true;
  return true;
}

void Page::sendAnimationEvents() {
  auto events = animator_.takeEvents();
  if (!context_ || events.empty()) return;
  const bindings::Context::Entry entry(*context_);
  for (const css::Animator::Event& e : events) {
    const bool isTransition = e.type.starts_with("transition");
    const js::Value name = context_->vm().string(e.name);
    const js::Value pseudo = context_->vm().string(std::string_view(e.pseudo ? css::nameOf(*e.pseudo) : ""));
    auto* event = context_->event(isTransition ? bindings::Id::TransitionEvent : bindings::Id::AnimationEvent, e.type.c_str(), true, false,
                                  {{isTransition ? "propertyName" : "animationName", name}, {"elapsedTime", js::Value::number(e.elapsed)}, {"pseudoElement", pseudo},
                                   {"animation", e.animation ? context_->animationObject(e.animation) : js::Value::null()}});
    context_->dispatch(*event, *const_cast<dom::Element*>(e.target));
  }
}

void Page::planNextFrame() {
  if (animator_.hasEvents()) host_.scheduleFrame();  // from this frame's layout
  const auto quiet = animator_.quietFor();
  const auto image = images_.nextFrameDue();
  if (!quiet && !image) return;
  constexpr std::chrono::milliseconds kFrame = 16ms;
  constexpr double kLongest = 1e8;
  auto due = Clock::time_point::max();
  if (quiet) due = frameStart_ + std::max(kFrame, std::chrono::milliseconds(static_cast<int64_t>(std::ceil(std::min(*quiet, kLongest)))));
  if (image) due = std::min(due, *image);
  if (animationTimer_ && *animationTimer_ <= due && *animationTimer_ > frameStart_) return;
  animationTimer_ = due;
  const auto delay = std::max(0ms, std::chrono::duration_cast<std::chrono::milliseconds>(due - Clock::now()));
  host_.runAfter(delay, [this, due, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired() || animationTimer_ != due) return;
    animationTimer_.reset();
    host_.scheduleFrame();
  });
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
  if (isHeldForClient() || !prepare() || !takeNeedsPaint()) return std::nullopt;  // see startServiceClient()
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
  const auto caret = shownCaret();
  layout_->paint(canvas, scrollX_, scrollY_, images_,
                 {.element = hasFocus() ? focused() : nullptr,
                  .selected = selectedNodes(),
                  .caret = caret ? std::optional(caret->first) : std::nullopt,
                  .caretColor = caret ? caret->second : gfx::Color()},
                 isOutermost());
  images_.setPainting(false);
}

void Page::watchIntersections() {
  if (context_ && layout_ && isShown_ && !isDraft_) context_->watchIntersections();
  for (const auto& [e, child] : frames_) {
    if (child->page()) child->page()->watchIntersections();
  }
}

void Page::addNewImages(gfx::Frame& frame) {
  images_.addNewImages(frame);
  for (const auto& [e, child] : frames_) {
    if (child->page()) child->page()->addNewImages(frame);
  }
}

bool Page::prepare() {
  if (images_.advance(Clock::now())) needsPaint_ = true;
  const double time = animate();
  // Scripts count on it that each frame has been laid out and looked at by the next one.
  const bool wasHeldUp = isHeldUp_;
  if (context_ && !wasHeldUp) context_->runFrameCallbacks(time);
  if (std::exchange(hoverIsOld_, false)) updateHover();
  // Hovering may lead to a second layout.
  for (int i = 0; i < 2 && (needsLayout_ || !isShown_) && kind_ != Kind::None && mayLayOut(); ++i) {
    if (needsLayout_) layOut(false);
    if (fonts_.isWaiting()) break;
  }
  if (wasLaidOutWhole_ && !std::exchange(isFocusChecked_, true) && !focused()) {
    for (dom::Node* n = document_.firstChild(); n; n = n->nextWithShadows(&document_)) {
      dom::Element* e = dom::asElement(n);
      if (!e || !e->hasAttribute("autofocus") || !isFocusable(*e)) continue;
      focus(e, false);
      if (needsLayout_ && !fonts_.isWaiting()) layOut(false);
      break;
    }
  }
  if (context_ && layout_ && isShown_ && !isDraft_ && !needsLayout_) {
    context_->watchSizes();
    if (needsLayout_ && !fonts_.isWaiting() && mayLayOut()) layOut(false);
  }
  planNextFrame();
  if (context_ && wasHeldUp && !isHeldUp_ && context_->wantsFrame()) host_.scheduleFrame();
  if (layout_ && isShown_ && !isDraft_) tellFonts();
  sweep();
  std::string title = document_.title();
  if (title != title_ && isOutermost()) host_.setTitle(title);
  title_ = std::move(title);
  for (ChildFrame* c : children()) {
    c->updateSize();
    if (c->page()) c->page()->prepare();
  }
  // Once everything has its place, as scripts may look at what is in other frames, and scrolling here matters there.
  if (isOutermost()) watchIntersections();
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
  for (dom::Node* n = document_.firstChild(); n; n = n->nextWithShadows(&document_)) {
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
  child.mapped()->removed();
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
  const ipc::FetchId id = host_.fetchFor(options_.document, headMaker(), std::move(request));
  if (!policies_.isEmpty()) policyFetches_[id] = {csp::Load::Frame, address};
  return id;
}

void Page::navigateFrame(const std::string& address, bool replace, bindings::Context& initiator) {
  const auto target = url::Url::parse(address);
  if (Page* from = of(initiator); from && target) from->open(*target, {frame_.get()}, replace);
}

// ---- Scrolling ----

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

// ---- Leaving, dialogs and visibility ----

namespace {

// At most `most` bytes, cut where no character is cut.
std::string shortenedText(const std::string& s, size_t most) {
  size_t end = std::min(s.size(), most);
  while (end > 0 && end < s.size() && (static_cast<uint8_t>(s[end]) & 0xC0) == 0x80) --end;
  return s.substr(0, end);
}

}  // namespace

std::vector<const dom::Element*> Page::frameElements() const {
  std::vector<const dom::Element*> out;
  for (const auto& [e, child] : frames_) out.push_back(e);
  // The frames are in the order of the document, as they are told about the leaving; the map has no such order.
  std::sort(out.begin(), out.end(), [](const dom::Element* a, const dom::Element* b) { return a->precedes(*b); });
  return out;
}

bool Page::mayShowDialogs() const {
  const Page* top = tab_->page ? tab_->page : this;
  return !(sandbox_ & csp::kNoModals) && origin() == top->origin();
}

bindings::DialogAnswer Page::ask(bindings::DialogKind kind, const std::string& text, const std::string& initial) {
  if (tab_->leaving > 0 || !mayShowDialogs()) {
    host_.console("info", tab_->leaving > 0 ? "A dialog is not shown while the page is left: " + text
                                            : "A dialog is not shown in this frame: " + text);
    return {};
  }
  const uint32_t request = ++lastRequest_;
  const ipc::QuestionKind question = kind == bindings::DialogKind::Alert     ? ipc::QuestionKind::Alert
                                     : kind == bindings::DialogKind::Confirm ? ipc::QuestionKind::Confirm
                                                                             : ipc::QuestionKind::Prompt;
  const ipc::UserAnswered answer =
      host_.askUser({request, question, shortenedText(text, ipc::kMaxQuestion), shortenedText(initial, ipc::kMaxQuestion)});
  if (answer.request != request) return {};
  return {answer.isAccepted, answer.text};
}

Page::Objection Page::beforeUnload() {
  Objection out;
  if (context_) {
    const bindings::Context::Entry entry(*context_);
    bindings::Event* made = context_->event(bindings::Id::BeforeUnloadEvent, "beforeunload", false, true);
    // What the listeners do may run a script that makes garbage.
    js::Handle<bindings::Event> kept(context_->vm(), made);
    const bool isAllowed = context_->dispatch(*kept.get(), context_->window());
    const std::string answer = bindings::text(*context_, bindings::field(*context_, *kept.get(), "returnValue"));
    out.objects = !isAllowed || !answer.empty();
    // Even a frame of another origin is asked, though without the text of the page.
    out.canAsk = out.objects && !(sandbox_ & csp::kNoModals);
  }
  for (const dom::Element* e : frameElements()) {
    ChildFrame* const child = childOf(e);  // a listener may have removed it
    if (!child || !child->page()) continue;
    const Objection inner = child->page()->beforeUnload();
    out.objects |= inner.objects;
    out.canAsk |= inner.canAsk;
  }
  return out;
}

bool Page::askToLeave() {
  if (isUnloaded_) return true;
  ++tab_->leaving;
  const Objection objection = beforeUnload();
  --tab_->leaving;
  // Without a question for a page the user has not touched, it is left.
  if (!objection.objects || !objection.canAsk || !tab_->isUsed) return true;
  const uint32_t request = ++lastRequest_;
  const ipc::UserAnswered answer = host_.askUser({request, ipc::QuestionKind::Leave, "", ""});
  return answer.request == request && answer.isAccepted;
}

void Page::unload() {
  if (std::exchange(isUnloaded_, true)) return;
  ++tab_->leaving;
  if (context_) {
    const bindings::Context::Entry entry(*context_);
    context_->dispatch(*context_->event(bindings::Id::PageTransitionEvent, "pagehide", false, false,
                                        {{"persisted", js::Value(false)}}),
                       context_->window());
    isHidden_ = true;
    context_->fire(document_, "visibilitychange", true);
    context_->fire(context_->window(), "unload");
  }
  isHidden_ = true;
  for (const dom::Element* e : frameElements()) {
    if (ChildFrame* const child = childOf(e); child && child->page()) child->page()->unload();
  }
  --tab_->leaving;
}

void Page::setVisible(bool isVisible) {
  tab_->isHidden = !isVisible;
  if (tab_->page) tab_->page->refreshVisibility();
}

void Page::refreshVisibility() {
  const bool isHidden = tab_->isHidden;
  if (std::exchange(isHidden_, isHidden) != isHidden && context_) {
    const bindings::Context::Entry entry(*context_);
    context_->fire(document_, "visibilitychange", true);
  }
  for (const dom::Element* e : frameElements()) {
    if (ChildFrame* const child = childOf(e); child && child->page()) child->page()->refreshVisibility();
  }
}

}  // namespace twb::renderer
