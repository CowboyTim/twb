#include "network/loader.h"

#include <algorithm>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "network/mime.h"

namespace twb::network {
namespace {

using namespace std::chrono_literals;

constexpr int kMaxRedirects = 20;  // as in the Fetch standard

// How long a navigation without a type waits for enough data to tell.
constexpr auto kSniffTime = 500ms;

bool isRedirect(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// The default port follows the scheme, as Url leaves it out.
url::Url upgradeToHttps(const url::Url& url) {
  auto upgraded = url::Url::parse("https" + url.href().substr(url.scheme().size()));
  TWB_CHECK(upgraded) << url.href();
  return std::move(*upgraded);
}

// The policy strict-origin-when-cross-origin. Empty for no referrer.
std::string referrer(const url::Url& page, const url::Url& target) {
  if (!page.isHttp()) return "";
  if (page.scheme() == "https" && target.scheme() == "http") return "";
  const std::string origin = page.origin();
  if (origin == target.origin()) {
    // Without user name, password and fragment.
    std::string full = origin + page.path() + (page.query() ? "?" + *page.query() : "");
    if (full.size() <= 4096) return full;
  }
  return origin + "/";
}

}  // namespace

Loader::Loader(Session& session, LoadRequest request, Delegate* delegate)
    : session_(session),
      kind_(request.kind),
      url_(std::move(request.url)),
      page_(std::move(request.page)),
      cacheMode_(request.cacheMode),
      delegate_(delegate) {
  TWB_CHECK(url_.isHttp() && (kind_ == LoadKind::Navigation || page_));
  send();
}

Loader::~Loader() {
  session_.loop.cancelTimer(sniffTimer_);
  session_.http.cancel(request_);
}

void Loader::send() {
  // Images and stylesheets of secure pages are never fetched insecurely.
  const bool isMixed = kind_ != LoadKind::Navigation && page_->scheme() == "https";
  if (url_.scheme() == "http" && (isMixed || session_.hsts.mustUpgrade(url_))) url_ = upgradeToHttps(url_);
  if (page_ && url_.origin() != page_->origin()) {
    distance_ = std::max(distance_, url_.site() == page_->site() ? Distance::SameSite
                                                                 : Distance::CrossSite);
  }
  net::Request request;
  request.url = url_.href(false);
  request.headers = requestHeaders();
  // Every site has a cache of its own.
  request_ = session_.http.start(std::move(request), cookieContext().topSite, cacheMode_, this);
}

CookieContext Loader::cookieContext() const {
  CookieContext c;
  c.isNavigation = kind_ == LoadKind::Navigation;
  c.topSite = c.isNavigation ? url_.site() : page_->site();
  c.isCrossSite = page_ && url_.site() != page_->site();
  return c;
}

void Loader::takeCookies(const net::ResponseHead& head) {
  for (const net::Header& h : head.headers) {
    if (equalsIgnoreAsciiCase(h.name, "Set-Cookie")) session_.cookies.set(url_, h.value, cookieContext());
  }
  if (const std::string* sts = head.find("Strict-Transport-Security")) session_.hsts.update(url_, *sts);
}

std::vector<net::Header> Loader::requestHeaders() const {
  std::vector<net::Header> headers;
  const bool isNavigation = kind_ == LoadKind::Navigation;
  switch (kind_) {
    case LoadKind::Navigation:
      headers = {{"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
                 {"Upgrade-Insecure-Requests", "1"}};
      break;
    case LoadKind::Image:
      headers = {{"Accept", "image/png,image/jpeg,image/*;q=0.8,*/*;q=0.5"}};
      break;
    case LoadKind::Stylesheet:
      headers = {{"Accept", "text/css,*/*;q=0.1"}};
      break;
  }
  headers.push_back({"Accept-Language", "en"});
  if (page_) {
    if (std::string value = referrer(*page_, url_); !value.empty()) {
      headers.push_back({"Referer", std::move(value)});
    }
  }
  if (std::string value = session_.cookies.header(url_, cookieContext()); !value.empty()) {
    headers.push_back({"Cookie", std::move(value)});
  }
  if (isTrustworthy(url_)) {
    const char* site = !page_                               ? "none"
                       : distance_ == Distance::SameOrigin ? "same-origin"
                       : distance_ == Distance::SameSite   ? "same-site"
                                                           : "cross-site";
    headers.push_back({"Sec-Fetch-Site", site});
    headers.push_back({"Sec-Fetch-Mode", isNavigation ? "navigate" : "no-cors"});
    headers.push_back({"Sec-Fetch-Dest", isNavigation                ? "document"
                                         : kind_ == LoadKind::Image ? "image"
                                                                    : "style"});
  }
  return headers;
}

// Every request is a GET without a body so far, so the kinds of redirect, which
// differ in what becomes of other methods, are all treated the same.
void Loader::followRedirect(std::string_view location) {
  if (++redirects_ > kMaxRedirects) return fail("too many redirects", "");
  auto target = url::Url::parse(location, &url_);
  if (!target) return fail("invalid redirect", "the target is not a valid URL");
  if (!target->isHttp()) return fail("invalid redirect", "to the scheme " + target->scheme());
  if (!target->fragment() && url_.fragment()) {
    target = url::Url::parse(target->href() + "#" + *url_.fragment());
    TWB_CHECK(target);
  }
  if (target->href().size() > kMaxUrlLength) return fail("invalid redirect", "the URL is too long");
  session_.http.cancel(request_);
  url_ = std::move(*target);
  send();
}

void Loader::onHead(const net::ResponseHead& head) {
  takeCookies(head);
  if (const std::string* location = head.find("Location"); location && isRedirect(head.status)) {
    return followRedirect(*location);
  }
  ContentType type = contentType(head);
  response_ = {url_.href(), head.status, std::move(type.mimeType), std::move(type.charset)};
  const std::string* options = head.find("X-Content-Type-Options");
  noSniff_ = options && equalsIgnoreAsciiCase(trimHttpSpace(*options), "nosniff");

  switch (kind_) {
    case LoadKind::Navigation:
      if (!response_.mimeType.empty()) return respond();
      phase_ = Phase::Sniffing;
      sniffTimer_ = session_.loop.addTimer(kSniffTime, [this] { sniff(); });
      return;
    case LoadKind::Stylesheet:
      if (response_.mimeType != "text/css") return fail("blocked", "not a stylesheet");
      return respond();
    case LoadKind::Image:
      if (isDocumentType(response_.mimeType)) return fail("blocked", "not an image");
      // SVG is text, so its bytes cannot confirm that it is an image.
      if (response_.mimeType == "image/svg+xml") return respond();
      phase_ = Phase::Sniffing;
      return;
  }
}

void Loader::onData(std::span<const uint8_t> data) {
  if (phase_ == Phase::Body) return delegate_->onBody(data);
  buffer_.insert(buffer_.end(), data.begin(), data.end());
  if (phase_ == Phase::Sniffing &&
      (buffer_.size() >= kSniffSize || !sniffImage(buffer_).empty())) {
    sniff();
  }
}

void Loader::onDone(net::NetError error, std::string_view detail) {
  request_ = 0;
  // A short body is known in full only now. If it broke off, what came may
  // still be shown.
  if (phase_ == Phase::Sniffing) {
    if (!decideType()) return fail("blocked", "not an image");
    respond();
  }
  const std::string text = error == net::NetError::Ok ? "" : net::toString(error);
  if (phase_ == Phase::Held) {
    end_ = End{text, std::string(detail)};
  } else {
    delegate_->onEnd(text, std::string(detail));
  }
}

void Loader::sniff() {
  if (!decideType()) return fail("blocked", "not an image");
  respond();
}

// Returns false if the page may not have this response.
bool Loader::decideType() {
  if (kind_ == LoadKind::Navigation) {
    response_.mimeType = sniffUnknown(buffer_);
    // Taking something for HTML that the server says not to guess about could
    // run scripts that someone uploaded there.
    if (noSniff_ && (response_.mimeType == "text/html" || response_.mimeType == "text/xml")) {
      response_.mimeType = "text/plain";
    }
    return true;
  }
  // The renderer gets only what is an image by its content, or says that it is
  // one without its content saying otherwise.
  if (std::string image = sniffImage(buffer_); !image.empty()) {
    response_.mimeType = std::move(image);
    return true;
  }
  return response_.mimeType.starts_with("image/") &&
         (buffer_.empty() || !isDocumentType(sniffUnknown(buffer_)));
}

void Loader::respond() {
  session_.loop.cancelTimer(sniffTimer_);
  if (kind_ == LoadKind::Navigation) {
    phase_ = Phase::Held;
    pause();
    return delegate_->onResponse(response_);
  }
  phase_ = Phase::Body;
  delegate_->onResponse(response_);
  if (!buffer_.empty()) delegate_->onBody(std::exchange(buffer_, {}));
}

void Loader::release(Delegate* delegate) {
  TWB_CHECK(phase_ == Phase::Held);
  delegate_ = delegate;
  phase_ = Phase::Body;
  resume();  // first, as the delegate may pause it again
  if (!buffer_.empty()) delegate_->onBody(std::exchange(buffer_, {}));
  if (end_) delegate_->onEnd(end_->error, end_->detail);
}

void Loader::fail(const std::string& error, const std::string& detail) {
  session_.http.cancel(std::exchange(request_, 0));
  delegate_->onEnd(error, detail);
}

}  // namespace twb::network
