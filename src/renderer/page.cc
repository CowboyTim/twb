#include "renderer/page.h"

#include <algorithm>
#include <cmath>

#include "renderer/data_url.h"

namespace twb::renderer {
namespace {

using namespace std::chrono_literals;

// How long the first paint waits for stylesheets.
constexpr auto kMaxSheetWait = 2s;
// While loading, layouts are at least this far apart, and take at most a
// quarter of the time.
constexpr auto kMinLayoutInterval = 50ms;
constexpr int kMaxImportDepth = 8;
constexpr size_t kMaxSheets = 1000;
constexpr size_t kMaxSheetBytes = 32u << 20;
constexpr float kLineStep = 40;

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

std::string escaped(std::string_view text) {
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

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  }
  return s;
}

bool hasWord(const std::string& list, std::string_view word) {
  const std::string all = lower(list);
  for (size_t at = 0; at < all.size();) {
    while (at < all.size() && dom::isHtmlSpace(all[at])) ++at;
    size_t end = at;
    while (end < all.size() && !dom::isHtmlSpace(all[end])) ++end;
    if (std::string_view(all).substr(at, end - at) == word) return true;
    at = end;
  }
  return false;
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

Page::Page(PageHost& host, const ipc::Viewport& viewport)
    : host_(host),
      viewport_(viewport),
      fonts_(host),
      images_(host),
      styles_(document_, [this](std::string_view u) {
        // For style attributes, whose URLs are relative to the document.
        const auto parsed = url::Url::parse(u, baseUrl_ ? &*baseUrl_ : nullptr);
        return parsed ? parsed->href() : std::string();
      }) {
  styles_.setViewport(cssViewport());
}

Page::~Page() = default;

// ---- Loading ----

void Page::onResponseStart(const ipc::ResponseStart& m) {
  if (m.fetch != 0) {
    if (images_.onResponseStart(m)) return;
    if (const auto it = sheetFetches_.find(m.fetch); it != sheetFetches_.end()) {
      LinkedSheet& s = *it->second;
      s.url = m.url;
      s.charset = m.charset;
      // Another site's page or data must not be read by treating it as CSS.
      s.isCss = m.status < 400 && (m.mimeType == "text/css" ||
                                   (document_.quirksMode == dom::QuirksMode::Full && url_ &&
                                    url::Url::parse(m.url)->origin() == url_->origin()));
    }
    return;
  }
  if (kind_ != Kind::None) return;
  url_ = url::Url::parse(m.url);
  baseUrl_ = url_;
  document_.url = m.url;
  if (url_) images_.setBaseUrl(*url_);
  if (m.mimeType == "text/html" || m.mimeType == "application/xhtml+xml") {
    kind_ = Kind::Html;
  } else if (m.mimeType.starts_with("image/") && m.mimeType != "image/svg+xml") {
    kind_ = Kind::Image;
  } else if (isTextType(m.mimeType)) {
    kind_ = Kind::Text;
  } else {
    kind_ = Kind::Unsupported;
  }
  parser_ = std::make_unique<html::Parser>(document_);
  if (kind_ == Kind::Html || kind_ == Kind::Text) {
    decoder_ = std::make_unique<html::DocumentDecoder>(m.charset);
  }
  if (kind_ == Kind::Text) parser_->write(kTextPage);
  if (kind_ == Kind::Unsupported) parser_->write(std::string(kUnsupportedPage) + escaped(m.mimeType));
  changed();
}

void Page::onResponseData(const ipc::ResponseData& m) {
  if (m.fetch != 0) {
    if (images_.onResponseData(m.fetch, m.bytes)) return;
    if (const auto it = sheetFetches_.find(m.fetch); it != sheetFetches_.end()) {
      std::string& bytes = it->second->bytes;
      if (bytes.size() + m.bytes.size() <= kMaxSheetBytes) bytes.append(m.bytes.begin(), m.bytes.end());
    }
    return;
  }
  if (documentDone_) return;
  if (kind_ == Kind::Image) imageFile_.insert(imageFile_.end(), m.bytes.begin(), m.bytes.end());
  if (decoder_) parse(decoder_->write(m.bytes));
}

void Page::onResponseEnd(const ipc::ResponseEnd& m) {
  if (m.fetch != 0) {
    if (images_.onResponseEnd(m)) return changed();
    if (const auto it = sheetFetches_.find(m.fetch); it != sheetFetches_.end()) {
      LinkedSheet& s = *it->second;
      sheetFetches_.erase(it);
      if (!m.error.empty()) s.isCss = false;
      finishSheet(s);
      changed();
    }
    return;
  }
  if (documentDone_) return;
  if (kind_ == Kind::None) {  // it ended before it began
    onResponseStart({0, "", 0, "text/html", "UTF-8"});
  }
  if (decoder_) parse(decoder_->finish());
  if (kind_ == Kind::Image) {
    images_.provide(url_ ? url_->href(false) : "", imageFile_);
    const std::string address = escaped(document_.url);
    parser_->write("<!DOCTYPE html><title>" + address.substr(address.rfind('/') + 1) +
                   "</title><style>body{margin:0;background:#222}img{display:block;margin:auto;"
                   "max-width:100%}</style><img src=\"" + address + "\">");
    imageFile_ = {};
  }
  finishDocument();
}

void Page::parse(std::string_view text) {
  if (text.empty()) return;
  if (kind_ == Kind::Text) {
    parser_->write(escaped(text));
  } else {
    parser_->write(text);
  }
  changed();
}

void Page::finishDocument() {
  parser_->finish();
  documentDone_ = true;
  changed();
}

void Page::changed() {
  needsLayout_ = true;
  host_.scheduleFrame();
}

bool Page::isComplete() const {
  return isDocumentDone() && sheetFetches_.empty() && !images_.isWaiting() && !fonts_.isWaiting() &&
         !needsLayout_ && !needsPaint_ && layout_;
}

void Page::onImageDecoded(ipc::ImageDecoded m) {
  images_.onDecoded(std::move(m));
  changed();
}

void Page::onDecoderGone() {
  images_.onDecoderGone();
  changed();
}

void Page::onFont(uint32_t request, const UniqueFd& file, const gfx::FontOptions& options) {
  fonts_.onFont(request, file, options);
  if (!fonts_.isWaiting()) changed();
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
  if (s.isCss) {
    const std::span bytes(reinterpret_cast<const uint8_t*>(s.bytes.data()), s.bytes.size());
    s.sheet = parseSheet(html::decodeText(bytes, s.charset), s.url);
  }
  s.bytes = {};
}

void Page::addSheet(const std::string& address, const std::string& media, int depth,
                    std::vector<css::AuthorSheet>& out) {
  auto it = linkedSheets_.find(address);
  if (it == linkedSheets_.end()) {
    if (linkedSheets_.size() >= kMaxSheets) return;
    it = linkedSheets_.try_emplace(address).first;
    LinkedSheet& s = it->second;
    const auto parsed = url::Url::parse(address);
    if (parsed && parsed->isHttp()) {
      s.isLoading = true;
      sheetFetches_[host_.fetch(ipc::FetchKind::Stylesheet, address)] = &s;
    } else if (const auto data = parsed ? parseDataUrl(*parsed) : std::nullopt;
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
    addSheet(import.url, import.media, depth + 1, out);
  }
}

// Finds the document's stylesheets, loading those that are new.
void Page::updateSheets() {
  std::vector<css::AuthorSheet> sheets;
  bool hasBase = false;
  for (const dom::Node* n = document_.firstChild(); n; n = n->next(&document_)) {
    const dom::Element* e = dom::asElement(n);
    if (!e) continue;
    const std::string* mediaAttribute = e->attribute("media");
    const std::string media = mediaAttribute ? *mediaAttribute : "";
    if (e->isHtml("base") && !hasBase) {
      const std::string* href = e->attribute("href");
      auto base = href ? url::Url::parse(*href, url_ ? &*url_ : nullptr) : std::nullopt;
      if (base && base->isHttp()) {
        hasBase = true;
        baseUrl_ = base;
        images_.setBaseUrl(*base);
      }
    } else if (e->isHtml("style")) {
      const std::string text = e->textContent();
      InlineSheet& s = inlineSheets_[e];
      if (!s.sheet || s.text != text) {
        s.sheet = parseSheet(text, baseUrl_ ? baseUrl_->href() : "");
        s.text = text;
      }
      if (!styles_.matchesMedia(media)) continue;
      addImports(*s.sheet, 0, sheets);
      sheets.push_back({s.sheet, media});
    } else if (e->isHtml("link")) {
      const std::string* rel = e->attribute("rel");
      const std::string* href = e->attribute("href");
      if (!rel || !href || href->empty() || e->hasAttribute("disabled") ||
          !hasWord(*rel, "stylesheet") || hasWord(*rel, "alternate")) {
        continue;
      }
      const auto address = url::Url::parse(*href, baseUrl_ ? &*baseUrl_ : nullptr);
      if (address) addSheet(address->href(false), media, 0, sheets);
    }
  }
  styles_.setAuthorSheets(std::move(sheets));
}

// ---- Layout and painting ----

css::Viewport Page::cssViewport() const {
  const float s = viewport_.scale > 0 ? viewport_.scale : 1;
  return {static_cast<float>(viewport_.width) / s, static_cast<float>(viewport_.height) / s, s};
}

void Page::resize(const ipc::Viewport& viewport) {
  viewport_ = viewport;
  styles_.setViewport(cssViewport());
  nextLayout_ = {};
  changed();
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
  if (layout_) return true;
  // Show nothing before there is something to see, or without its style.
  if (!document_.body() && !documentDone_) return false;
  if (sheetFetches_.empty()) return true;
  if (!sheetDeadline_) sheetDeadline_ = now + kMaxSheetWait;
  if (now >= *sheetDeadline_) return true;
  retry(*sheetDeadline_);
  return false;
}

void Page::layOut() {
  const auto start = Clock::now();
  auto next = layout::Layout::create(document_, styles_, cssViewport(), fonts_, images_);
  const auto end = Clock::now();
  const bool isLoading = !documentDone_ || !sheetFetches_.empty() || images_.isWaiting();
  nextLayout_ = isLoading ? end + std::max<Clock::duration>(kMinLayoutInterval, 3 * (end - start))
                          : Clock::time_point();
  // Text set in the wrong font would only flash up; the right one is on its way.
  if (fonts_.isWaiting()) return;
  needsLayout_ = false;
  needsPaint_ = true;
  layout_ = std::move(next);
  scrollTo(scrollX_, scrollY_);
  if (!hasScrolled_ && scrollGoal_) {
    scrollTo(scrollGoal_->first, scrollGoal_->second);
    if (isDocumentDone() && !images_.isWaiting()) scrollGoal_.reset();
  } else if (!hasScrolled_ && url_ && url_->fragment()) {
    scrollToFragment(*url_->fragment());
  }
  updateHover();
}

std::optional<gfx::Frame> Page::paint() {
  // Hovering may lead to a second layout.
  for (int i = 0; i < 2 && needsLayout_ && kind_ != Kind::None && mayLayOut(); ++i) {
    layOut();
    if (fonts_.isWaiting()) break;
  }
  std::string title = document_.title();
  if (title != title_) host_.setTitle(title_ = std::move(title));
  if (!layout_ || !needsPaint_) return std::nullopt;
  needsPaint_ = false;
  images_.setPainting(true);
  gfx::Frame frame = gfx::recordFrame(glyphs_, [&](gfx::Canvas& canvas) {
    layout_->paint(canvas, scrollX_, scrollY_, images_);
  });
  images_.setPainting(false);
  images_.addNewImages(frame);
  return frame;
}

// ---- Scrolling ----

void Page::scrollTo(float x, float y) {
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
    if (bounds) scrollTo(scrollX_, bounds->y);
    return bounds.has_value();
  }
  if (!decoded.empty() && lower(decoded) != "top") return false;
  scrollTo(scrollX_, 0);
  return true;
}

void Page::onWheel(const ipc::WheelEvent& m) {
  hasScrolled_ = true;
  scrollBy(m.dx, m.dy);
  updateHover();
}

void Page::scrollLater(float x, float y) {
  if (x > 0 || y > 0) scrollGoal_ = {x, y};
}

void Page::returnTo(const std::string& url, float x, float y) {
  if (const auto parsed = url::Url::parse(url)) url_ = parsed;
  hasScrolled_ = true;
  scrollTo(x, y);
  updateHover();
}

void Page::surfaceLost() {
  glyphs_ = {};
  images_.surfaceLost();
  needsPaint_ = true;
}

void Page::onKey(const ipc::KeyPressed& m) {
  if (m.ctrl || m.alt) return;
  hasScrolled_ = true;
  // Leaves a little of what was visible, to find one's place again.
  const float page = std::max(kLineStep, cssViewport().height - 2 * kLineStep);
  switch (m.key) {
    case ipc::Key::Up: return scrollBy(0, -kLineStep);
    case ipc::Key::Down: return scrollBy(0, kLineStep);
    case ipc::Key::Left: return scrollBy(-kLineStep, 0);
    case ipc::Key::Right: return scrollBy(kLineStep, 0);
    case ipc::Key::PageUp: return scrollBy(0, -page);
    case ipc::Key::PageDown: return scrollBy(0, page);
    case ipc::Key::Space: return scrollBy(0, m.shift ? -page : page);
    case ipc::Key::Home: return scrollTo(scrollX_, 0);
    case ipc::Key::End: return layout_ ? scrollTo(scrollX_, layout_->height()) : void();
    default: return;
  }
}

// ---- Pointer ----

const dom::Element* Page::linkAround(const dom::Node* node) {
  for (; node; node = node->parent()) {
    const dom::Element* e = dom::asElement(node);
    if (e && (e->isHtml("a") || e->isHtml("area")) && e->hasAttribute("href")) return e;
  }
  return nullptr;
}

void Page::setInteraction(const css::Interaction& next) {
  if (next.hover == interaction_.hover && next.active == interaction_.active) return;
  interaction_ = next;
  styles_.setInteraction(next);
  if (styles_.dependsOnHover()) changed();
}

void Page::updateHover() {
  css::Interaction next = interaction_;
  next.hover = nullptr;
  ipc::Cursor cursor = ipc::Cursor::Default;
  if (layout_ && pointer_) {
    const float s = cssViewport().scale;
    const auto hit = layout_->nodeAt(pointer_->first / s + scrollX_, pointer_->second / s + scrollY_,
                                     scrollX_, scrollY_);
    const dom::Element* e = dom::asElement(hit.node);
    next.hover = e || !hit.node ? e : hit.node->parentElement();
    switch (hit.cursor) {
      case css::Cursor::Auto:
        cursor = linkAround(hit.node)     ? ipc::Cursor::Pointer
                 : dom::asText(hit.node) ? ipc::Cursor::Text
                                          : ipc::Cursor::Default;
        break;
      case css::Cursor::Pointer: cursor = ipc::Cursor::Pointer; break;
      case css::Cursor::Text: cursor = ipc::Cursor::Text; break;
      default: break;
    }
  }
  if (cursor != cursor_) host_.setCursor(cursor_ = cursor);
  setInteraction(next);
}

void Page::onPointer(const ipc::PointerEvent& m) {
  if (m.action == ipc::PointerAction::Leave) {
    pointer_.reset();
  } else {
    pointer_ = {m.x, m.y};
  }
  updateHover();
  const bool isMiddle = m.button == ipc::PointerButton::Middle;
  if (m.button != ipc::PointerButton::Left && !isMiddle) return;
  css::Interaction next = interaction_;
  if (m.action == ipc::PointerAction::Press) {
    pressedLink_ = linkAround(interaction_.hover);
    next.active = interaction_.hover;
    setInteraction(next);
  } else if (m.action == ipc::PointerAction::Release) {
    const dom::Element* link = std::exchange(pressedLink_, nullptr);
    next.active = nullptr;
    setInteraction(next);
    if (link && link == linkAround(interaction_.hover)) follow(*link, isMiddle || m.ctrl);
  }
}

void Page::follow(const dom::Element& link, bool inNewTab) {
  const auto target = url::Url::parse(*link.attribute("href"), baseUrl_ ? &*baseUrl_ : nullptr);
  if (!target) return;
  const std::string* name = link.attribute("target");
  const bool wantsTab = name && !name->empty() && lower(*name) != "_self" && lower(*name) != "_parent" &&
                        lower(*name) != "_top";
  if (!inNewTab && !wantsTab && url_ && target->fragment() && target->href(false) == url_->href(false)) {
    hasScrolled_ = true;
    if (target->href() != url_->href()) {
      url_ = target;
      host_.wentToPart(url_->href());
    }
    scrollToFragment(*target->fragment());
    return;
  }
  // Only the browser's own pages link to each other.
  const bool isInternal = target->scheme() == "twb" && url_ && url_->scheme() == "twb";
  if (!target->isHttp() && !isInternal) return;
  host_.followLink(target->href(), inNewTab    ? ipc::LinkTarget::BackgroundTab
                                   : wantsTab ? ipc::LinkTarget::NewTab
                                              : ipc::LinkTarget::Current);
}

}  // namespace twb::renderer
