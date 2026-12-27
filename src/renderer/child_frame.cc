#include "renderer/child_frame.h"

#include <cmath>

#include "base/log.h"
#include "bindings/objects.h"
#include "csp/sandbox.h"
#include "renderer/data_url.h"

namespace twb::renderer {
namespace {

// Of an <iframe> that nobody has laid out yet.
constexpr uint32_t kWidth = 300, kHeight = 150;

constexpr std::string_view kNoteStart =
    "<!DOCTYPE html><style>body{font:13px sans-serif;margin:8px;color:#555}</style><p>";

}  // namespace

ChildFrame::ChildFrame(Page& parent, dom::Element& element)
    : parent_(parent), element_(element), tab_(parent.tab_), frame_(std::make_shared<bindings::Frame>(parent.frame_.get(), &element)) {
  ++tab_->frames;
  frame_->owner = this;
  frame_->name = element.attributeOrEmpty("name");
}

ChildFrame::~ChildFrame() {
  alive_.reset();
  close();
  page_ = nullptr;
  --tab_->frames;
}

void ChildFrame::close() {
  stop();
  isBusy_ = false;
  if (page_ && !frame_->isClosed()) page_->pointerGone();
  frame_->close();
}

void ChildFrame::leaveDocument() {
  if (page_) page_->unload();
}

void ChildFrame::removed() {
  if (page_) page_->unload();  // while the frame still shows it; its handlers may remove it again
  close();
}

void ChildFrame::stop() {
  if (!next_) return;
  // Ends the fetch, too. The document may be there already, as far as the
  // network process is concerned.
  tab_->host.removeDocument(next_->document);
  if (next_->fetch) tab_->host.cancelFetch(next_->fetch);
  next_.reset();
}

uint32_t ChildFrame::sandbox() const {
  const std::string* allowed = element_.attribute("sandbox");
  return parent_.sandbox_ | (allowed ? csp::parseSandbox(*allowed) : 0);
}

PageOptions ChildFrame::optionsFrom(const Page& creator, bool isOpaque) const {
  PageOptions o{.javascript = parent_.options_.javascript, .holder = const_cast<ChildFrame*>(this), .sandbox = sandbox()};
  o.inherited = Inherited{.url = creator.selfUrl(),
                          .base = creator.baseUrl_,
                          .origin = isOpaque ? "null" : creator.origin(),
                          .world = isOpaque || !creator.context_ ? nullptr : creator.context_->world().shared_from_this(),
                          .policies = creator.policies_,
                          .referrerPolicy = creator.referrerPolicy_};
  if (!creator.isOpaque()) o.referrer = creator.selfUrl().href(false);
  return o;
}

// ---- Loading ----

void ChildFrame::begin() {
  isBusy_ = true;
  if (const std::string* html = element_.attribute("srcdoc")) {
    return showLater("about:srcdoc", "text/html", *html, optionsFrom(parent_, false), parent_);
  }
  const std::string source = element_.attributeOrEmpty("src");
  const auto url = source.empty() ? std::nullopt : url::Url::parse(source, parent_.baseUrl_ ? &*parent_.baseUrl_ : nullptr);
  if (url && url->href(false) != "about:blank") {
    return navigate({.url = url->href(),
                     .referrerPolicy = url::referrerPolicyFrom(element_.attributeOrEmpty("referrerpolicy")).value_or(url::ReferrerPolicy::Default)},
                    parent_);
  }
  if (page_ && page_->isLoadFired_) return showLater("about:blank", "text/html", "", optionsFrom(parent_, false), parent_);
  // The document that is there anyway, even before this if a script asks for it.
  tab_->host.runAfter(std::chrono::milliseconds(0), [this, alive = std::weak_ptr<int>(alive_)] {
    if (!alive.expired() && !next_) needDocument();
  });
}

void ChildFrame::attributeChanged(const std::string& name) {
  if (name == "name") frame_->name = element_.attributeOrEmpty("name");
  if (name != "srcdoc" && (name != "src" || element_.hasAttribute("srcdoc"))) return;
  stop();
  begin();
}

void ChildFrame::needDocument() {
  if (page_ || frame_->isClosed()) return;
  PageOptions options = optionsFrom(parent_, false);
  options.document = ++tab_->lastDocument;
  tab_->host.addDocument({options.document, parent_.options_.document, parent_.options_.document, (options.sandbox & csp::kNoOrigin) != 0});
  fill(replacePage(std::move(options)), "about:blank", "text/html", "");
}

bool ChildFrame::isRecursion(const url::Url& url) const {
  int same = 0;
  for (const Page* p = &parent_; p; p = p->options_.holder ? &p->options_.holder->parent_ : nullptr) {
    if (p->url_ && p->url_->href(false) == url.href(false)) ++same;
  }
  return same > 1;
}

void ChildFrame::navigate(ipc::FollowLink link, Page& from, bool isReload) {
  const auto url = url::Url::parse(link.url);
  if (!url || frame_->isClosed()) return;
  if (!isReload && page_ && page_->url_ && link.post.empty() && url->fragment() && url->href(false) == page_->url_->href(false)) {
    return page_->moveToFragment(*url, true);
  }
  if (url->scheme() == "javascript") {
    if (!from.context_) return settle();
    needDocument();
    from.context_->post([c = from.context_.get(), frame = frame_, href = url->href()] { c->runUrl(href, *frame); });
    if (isBusy_ && !next_ && page_->isLoadFired_) settle();
    return;
  }
  // The document that is replaced is asked first, and kept if the user says so. The one that is still empty
  // is not asked about.
  if (page_ && page_->url_ && page_->url_->href(false) != "about:blank") {
    Page* const asked = page_.get();
    if (!asked->askToLeave()) return;
    // Its handlers may have removed the frame, or changed what it shows.
    if (frame_->isClosed() || page_.get() != asked) return;
  }
  stop();
  isBusy_ = true;
  if (url->href(false) == "about:blank") return showLater(url->href(), "text/html", "", optionsFrom(from, false), from);

  // Whether a frame may show it is up to the policy of the document around it.
  ipc::StartFetch request{.kind = ipc::FetchKind::Document,
                          .url = url->href(),
                          .document = from.options_.document,
                          .referrerPolicy = from.effective(link.referrerPolicy),
                          .cacheMode = isReload ? ipc::CacheMode::Validate : ipc::CacheMode::Normal,
                          .parent = parent_.options_.document};
  if (!parent_.mayLoad(request)) return showNote("The policy of the page forbids what would be here.");
  if (url->scheme() == "data") {
    const auto data = parseDataUrl(*url);
    if (!data) return showNote("What would be here is damaged.");
    return showLater(url->href(), data->mimeType + (data->charset.empty() ? "" : ";" + data->charset), {data->bytes.begin(), data->bytes.end()},
                     optionsFrom(from, true), from);
  }
  if (url->scheme() == "blob") {
    const auto blob = from.context_ ? from.context_->blobAt(url->href(false)) : std::nullopt;
    if (!blob) return showNote("What would be here does not exist any more.");
    return showLater(url->href(), blob->first, *blob->second, optionsFrom(from, false), from);
  }
  if (!url->isHttp()) return showNote("What would be here has an address that TWB does not know.");
  if (parent_.policies_.upgradesRequests() && request.url.starts_with("http:")) request.url.insert(4, 1, 's');
  if (url->site() != tab_->site && url::Url::parse(request.url)->site() != tab_->site) {
    // Those need a process of their own; see milestone M9.
    return showNote("TWB cannot show parts of other sites yet. This one is from " + url->host() + ".", url->href());
  }
  if (isRecursion(*url)) return showNote("This page would contain itself without end.");

  next_ = Next{.document = ++tab_->lastDocument,
               .options = {.javascript = parent_.options_.javascript, .holder = this, .sandbox = sandbox()}};
  next_->options.referrer = from.isOpaque() ? "" : url::referrerFor(from.selfUrl(), *url, request.referrerPolicy);
  request.frame = next_->document;
  request.mayDownload = !((next_->options.sandbox | from.sandbox_) & csp::kNoDownloads);
  request.isOpaque = (next_->options.sandbox & csp::kNoOrigin) != 0;
  if (!link.post.empty()) {
    request.method = "POST";
    request.headers = {{"Content-Type", link.contentType}};
    request.body = std::move(link.post);
  }
  next_->fetch = parent_.startFrame(std::move(request));
}

void ChildFrame::reload() {
  if (!page_ || !page_->url_) return begin();
  if (!page_->url_->isHttp()) {
    stop();
    isBusy_ = true;
    PageOptions options{.javascript = page_->options_.javascript, .referrer = page_->options_.referrer, .holder = this, .sandbox = sandbox()};
    options.inherited = page_->options_.inherited;
    return showLater(shown_.url, shown_.type, shown_.body, std::move(options), parent_);
  }
  navigate({.url = page_->url_->href()}, *page_, true);
}

void ChildFrame::navigateFrame(const std::string& address, bool replace, bindings::Context& initiator) {
  const auto url = url::Url::parse(address);
  if (Page* from = Page::of(initiator); from && url) from->open(*url, {frame_.get()}, replace);
}

void ChildFrame::showLater(const std::string& url, std::string type, std::string body, PageOptions options, const Page& creator) {
  options.document = ++tab_->lastDocument;
  // Now, while its creator is there.
  tab_->host.addDocument({options.document, creator.options_.document, parent_.options_.document,
                          options.inherited->origin == "null" || (options.sandbox & csp::kNoOrigin)});
  next_ = Next{.document = options.document, .options = std::move(options)};
  tab_->host.runAfter(std::chrono::milliseconds(0), [this, url, type = std::move(type), body = std::move(body), document = next_->document,
                                                     alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired() || !next_ || next_->document != document) return;
    leaveDocument();
    if (alive.expired() || !next_ || next_->document != document || frame_->isClosed()) return;
    PageOptions o = std::move(next_->options);
    next_.reset();
    fill(replacePage(std::move(o)), url, type, body);
  });
}

// What there is instead of a document that cannot be shown. It is of no origin,
// so that nothing about the reason can be found out.
void ChildFrame::showNote(const std::string& text, const std::string& link) {
  std::string html = std::string(kNoteStart) + escapedHtml(text);
  if (!link.empty()) html += " <a target=_blank rel=noreferrer href=\"" + escapedHtml(link) + "\">Open it in a tab</a>";
  PageOptions options = optionsFrom(parent_, true);
  options.javascript = false;
  options.inherited->policies = {};
  options.sandbox = csp::kNoScripts | csp::kNoOrigin;
  options.referrer.clear();
  showLater("about:blank", "text/html", std::move(html), std::move(options), parent_);
}

Page& ChildFrame::replacePage(PageOptions options) {
  fetch_ = 0;
  if (page_) {
    page_->pointerGone();
    tab_->bury(std::shared_ptr<Page>(std::move(page_)));
  }
  frame_->setContext(nullptr);
  options.tab = tab_;
  options.frame = frame_;
  page_ = std::make_unique<Page>(tab_->host, ipc::Viewport{kWidth, kHeight, parent_.viewport_.scale}, std::move(options));
  updateSize();
  return *page_;
}

void ChildFrame::fill(Page& page, const std::string& url, const std::string& type, std::string_view body) {
  shown_ = {url, type, std::string(body)};
  const size_t semicolon = type.find(';');
  page.onResponseStart({0, url, 200, type.substr(0, semicolon), semicolon == std::string::npos ? "UTF-8" : type.substr(semicolon + 1)});
  if (!body.empty()) page.onResponseData({0, {body.begin(), body.end()}});
  if (body.empty()) page.wasLaidOutWhole_ = true;  // there is nothing to see
  page.onResponseEnd({0, ""});
  page.runAfter(std::chrono::milliseconds(0), [] {});  // so that it notices that it is complete
  parent_.changed();
}

bool ChildFrame::onResponseStart(const ipc::ResponseStart& m) {
  if (!next_ || next_->fetch != m.fetch) return page_ && page_->onResponseStart(m);
  if (m.status == 204 || m.status == 205) {  // stays where it is
    stop();
    settle();
    return true;
  }
  leaveDocument();
  // Its handlers may have removed the frame, or stopped this navigation.
  if (frame_->isClosed() || !next_ || next_->fetch != m.fetch) return true;
  PageOptions options = std::move(next_->options);
  options.document = next_->document;
  next_.reset();
  Page& page = replacePage(std::move(options));
  fetch_ = m.fetch;
  ipc::ResponseStart start = m;
  start.fetch = 0;
  page.onResponseStart(start);
  return true;
}

bool ChildFrame::onResponseData(const ipc::ResponseData& m) {
  if (m.fetch != fetch_) return page_ && page_->onResponseData(m);
  page_->onResponseData({0, m.bytes});
  return true;
}

bool ChildFrame::onResponseEnd(const ipc::ResponseEnd& m) {
  if (next_ && next_->fetch == m.fetch) {
    next_.reset();
    showNote("What would be here cannot be shown: " + m.error + ".");
    return true;
  }
  if (m.fetch != fetch_) return page_ && page_->onResponseEnd(m);
  fetch_ = 0;
  page_->onResponseEnd({0, m.error});
  return true;
}

// ---- The `load` event ----

void ChildFrame::documentOpened() {
  if (isFiring_ && page_) mutedDocument_ = page_->options_.document;
  stop();  // what would replace it
}

bool ChildFrame::isLoading() const { return isBusy_ || next_ || (page_ && !page_->isLoadFired_); }

void ChildFrame::pageLoaded(const Page& page) {
  if (&page == page_.get() && !next_ && !frame_->isClosed()) settle();
}

void ChildFrame::settle() {
  if (!parent_.context_) {
    isBusy_ = false;
    return parent_.afterTask();
  }
  isBusy_ = true;
  parent_.context_->post([this, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired() || next_ || frame_->isClosed()) return;
    isBusy_ = false;
    if (page_ && page_->options_.document == mutedDocument_) return;
    isFiring_ = true;
    parent_.context_->fire(element_, "load");
    if (!alive.expired()) isFiring_ = false;
  });
}

// ---- Size and focus ----

gfx::Rect ChildFrame::area() const {
  const layout::Layout::Found* f = parent_.layout_ ? parent_.layout_->find(element_) : nullptr;
  if (!f || f->box->kind != layout::Box::Kind::Replaced) return {};
  const float s = parent_.cssViewport().scale;
  float x = f->x + f->box->contentX(), y = f->y + f->box->contentY();
  if (f->transform) f->transform->map(x, y, x, y);
  x -= f->isFixed ? 0 : parent_.scrollX_;
  y -= f->isFixed ? 0 : parent_.scrollY_;
  const float w = f->box->contentWidth(), h = std::max(0.f, f->box->height - f->box->verticalEdges());
  const gfx::Rect r{std::round(x * s), std::round(y * s), 0, 0};
  constexpr float kMost = 1 << 16;
  return {r.x, r.y, std::clamp(std::round((x + w) * s) - r.x, 0.f, kMost), std::clamp(std::round((y + h) * s) - r.y, 0.f, kMost)};
}

void ChildFrame::updateSize() {
  if (!page_ || !parent_.layout_) return;
  const gfx::Rect r = area();
  const ipc::Viewport v{static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h), parent_.viewport_.scale};
  const ipc::Viewport& old = page_->viewport_;
  if (v.width != old.width || v.height != old.height || v.scale != old.scale) page_->setViewport(v);
}

void ChildFrame::measure() {
  if (frame_->isClosed()) return;
  parent_.ensureLayout();
  updateSize();
}

void ChildFrame::focusFrame() {
  if (frame_->isClosed()) return;
  parent_.focus(&element_, false);
  if (parent_.options_.holder) parent_.options_.holder->focusFrame();
}

}  // namespace twb::renderer
