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

bool isLoopback(const url::Url& url) {
  const std::string host = url.host();
  return host == "localhost" || host.ends_with(".localhost") || host == "[::1]" ||
         (host.starts_with("127.") && url::registrableDomain(host).empty());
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

Loader::Loader(EventLoop& loop, net::Transport& transport, LoadKind kind, url::Url url,
               std::optional<url::Url> page, Delegate* delegate)
    : loop_(loop),
      transport_(transport),
      kind_(kind),
      url_(std::move(url)),
      page_(std::move(page)),
      delegate_(delegate) {
  TWB_CHECK(url_.isHttp() && (kind == LoadKind::Navigation) == !page_);
  send();
}

Loader::~Loader() {
  loop_.cancelTimer(sniffTimer_);
  transport_.cancel(request_);
}

void Loader::send() {
  // Images and stylesheets of secure pages are never fetched insecurely.
  if (page_ && page_->scheme() == "https" && url_.scheme() == "http") url_ = upgradeToHttps(url_);
  if (page_ && url_.origin() != page_->origin()) {
    distance_ = std::max(distance_, url_.site() == page_->site() ? Distance::SameSite
                                                                 : Distance::CrossSite);
  }
  net::Request request;
  request.url = url_.href(false);
  request.headers = requestHeaders();
  request_ = transport_.start(std::move(request), this);
}

std::vector<net::Header> Loader::requestHeaders() const {
  std::vector<net::Header> headers;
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
  if (url_.scheme() == "https" || isLoopback(url_)) {
    const char* site = "cross-site";
    // Only the browser knows whether the user or a page started a navigation.
    // "none" would tell the server that it was the user, so do not claim it.
    if (page_ && distance_ == Distance::SameOrigin) site = "same-origin";
    if (page_ && distance_ == Distance::SameSite) site = "same-site";
    headers.push_back({"Sec-Fetch-Site", site});
    headers.push_back({"Sec-Fetch-Mode", page_ ? "no-cors" : "navigate"});
    headers.push_back({"Sec-Fetch-Dest", kind_ == LoadKind::Navigation ? "document"
                                         : kind_ == LoadKind::Image    ? "image"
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
  transport_.cancel(request_);
  url_ = std::move(*target);
  send();
}

void Loader::onHead(const net::ResponseHead& head) {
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
      sniffTimer_ = loop_.addTimer(kSniffTime, [this] { sniff(); });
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
  loop_.cancelTimer(sniffTimer_);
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
  transport_.cancel(std::exchange(request_, 0));
  delegate_->onEnd(error, detail);
}

}  // namespace twb::network
