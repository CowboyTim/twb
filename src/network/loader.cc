#include "network/loader.h"

#include <algorithm>
#include <charconv>
#include <set>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "ipc/serialize.h"
#include "network/disposition.h"
#include "network/mime.h"

namespace twb::network {
namespace {

using namespace std::chrono_literals;

constexpr int kMaxRedirects = 20;  // as in the Fetch standard

// How long a navigation without a type waits for enough data to tell.
constexpr auto kSniffTime = 500ms;

// Of a response, as far as scripts get to see it. It has to fit into a message.
constexpr size_t kMaxHeaderBytes = 24 * 1024;
constexpr size_t kMaxStatusText = 200;

bool isRedirect(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// The default port follows the scheme, as Url leaves it out.
url::Url upgradeToHttps(const url::Url& url) {
  auto upgraded = url::Url::parse("https" + url.href().substr(url.scheme().size()));
  TWB_CHECK(upgraded) << url.href();
  return std::move(*upgraded);
}

// Those that say something about the request that scripts must not lie about.
bool isForbiddenHeader(std::string_view name) {
  constexpr std::string_view kNames[] = {
      "accept-charset", "accept-encoding", "access-control-request-headers", "access-control-request-method",
      "access-control-request-private-network", "connection", "content-length", "cookie", "cookie2", "date", "dnt",
      "expect", "host", "keep-alive", "origin", "referer", "set-cookie", "te", "trailer", "transfer-encoding",
      "upgrade", "upgrade-insecure-requests", "user-agent", "via"};
  const std::string n = toAsciiLower(name);
  return std::find(std::begin(kNames), std::end(kNames), n) != std::end(kNames) || n.starts_with("proxy-") ||
         n.starts_with("sec-");
}

bool isSafeMethod(const std::string& method) { return method == "GET" || method == "HEAD" || method == "OPTIONS"; }

bool isJavaScript(const std::string& type) {
  return type == "text/javascript" || type == "application/javascript" || type == "application/x-javascript" ||
         type == "text/ecmascript" || type == "application/ecmascript" || type == "text/jscript" ||
         type == "text/x-javascript" || type == "text/x-ecmascript" || type == "text/livescript";
}

// A server that answers with these did not mean to give out a script.
bool isNoScript(const std::string& type, bool noSniff, bool isOwn) {
  if (type.starts_with("image/") || type.starts_with("audio/") || type.starts_with("video/") || type == "text/csv") {
    return true;
  }
  if (noSniff && !isJavaScript(type)) return true;
  // Someone else's data must not get into this page's process. Some old servers
  // call everything plain text, though.
  return !isOwn && type != "text/plain" && isDocumentType(type);
}

// Whether a value could be sent as a header: no line breaks and no NUL.
bool isPlainValue(std::string_view value) { return value.find_first_of(std::string_view("\r\n\0", 3)) == std::string_view::npos; }

// Whether a service worker's answer has what no browser would make: a status that no server sends, or names and values
// that cannot be headers. Scripts may make other things, such as long status texts or addresses of data: or blob:,
// which are shown as far as they can be.
bool isValidAnswer(const ipc::ServiceResponseHead& head) {
  const bool isOpaque = head.type == ipc::ServiceResponseType::Opaque || head.type == ipc::ServiceResponseType::OpaqueRedirect;
  if (head.status < 200 && !(isOpaque && head.status == 0)) return false;
  if (head.status > 599) return false;
  if (!isPlainValue(head.statusText)) return false;
  if (head.location.size() > kMaxUrlLength || !isPlainValue(head.location)) return false;
  for (const ipc::HttpHeader& h : head.headers) {
    if (!isHttpToken(h.name) || !isPlainValue(h.value)) return false;
  }
  return true;
}

}  // namespace

AnswerFeed::AnswerFeed(std::function<void()> acknowledge) : acknowledge_(std::move(acknowledge)) {}

void AnswerFeed::push(std::vector<uint8_t> piece) {
  if (isDetached_) return acknowledge_();
  pieces_.push_back(std::move(piece));
  if (wake_) wake_();
}

void AnswerFeed::end(bool isOk) {
  if (isDetached_ || isEnded_) return;
  isEnded_ = true;
  isOk_ = isOk;
  if (wake_) wake_();
}

void AnswerFeed::attach(std::function<void()> wake) { wake_ = std::move(wake); }

void AnswerFeed::detach() {
  wake_ = nullptr;
  isDetached_ = true;
  while (!pieces_.empty()) {
    pieces_.pop_front();
    acknowledge_();
  }
}

std::optional<std::vector<uint8_t>> AnswerFeed::take() {
  if (pieces_.empty()) return std::nullopt;
  std::vector<uint8_t> piece = std::move(pieces_.front());
  pieces_.pop_front();
  acknowledge_();
  return piece;
}

std::optional<ipc::ServiceResponseHead> readAnswer(const ipc::Bytes& bytes) {
  const auto encoded = bytes.take(ipc::kMaxServiceFetchHead);
  if (!encoded) return std::nullopt;
  const auto head = ipc::decode<ipc::ServiceResponseHead>(
      std::span(reinterpret_cast<const uint8_t*>(encoded->data()), encoded->size()));
  if (!head || !isValidAnswer(*head)) return std::nullopt;
  return head;
}

Loader::Loader(Session& session, LoadRequest request, Delegate* delegate)
    : session_(session),
      kind_(request.kind),
      url_(std::move(request.url)),
      page_(std::move(request.page)),
      isOpaque_(request.isOpaque),
      frame_(std::move(request.frame)),
      cacheMode_(request.cacheMode),
      method_(std::move(request.method)),
      extraHeaders_(std::move(request.headers)),
      body_(std::move(request.body)),
      wantsProgress_(request.wantsProgress),
      mode_(request.mode),
      credentials_(request.credentials),
      referrerPolicy_(request.referrerPolicy),
      redirectMode_(request.redirect),
      policies_(std::move(request.policies)),
      policyCredentials_(std::move(request.policyCredentials)),
      wantsOpaque_(request.wantsOpaque),
      delegate_(delegate),
      answerHead_(std::move(request.answerHead)),
      answer_(std::move(request.answer)) {
  TWB_CHECK(url_.isHttp() && (kind_ == LoadKind::Navigation || page_) && (kind_ == LoadKind::Frame) == (frame_ != nullptr));
  std::erase_if(extraHeaders_, [](const net::Header& h) { return isForbiddenHeader(h.name); });
  if (answer_) {
    // The head is looked at once the constructor is done, as the delegate may not be called from here.
    answer_->attach([this] { scheduleDrain(); });
    session_.loop.post([this, alive = std::weak_ptr<int>(alive_)] {
      if (!alive.expired()) startAnswer();
    });
    return;
  }
  send();
}

Loader::~Loader() {
  session_.loop.cancelTimer(sniffTimer_);
  session_.http.cancel(request_);
  discardAnswer();
}

// Returns why the address may not be loaded, if it may not.
std::optional<std::string> Loader::checkAddress() {
  // Images and stylesheets of secure pages are never fetched insecurely.
  const bool isMixed = kind_ != LoadKind::Navigation && page_->scheme() == "https";
  if (url_.scheme() == "http" && (isMixed || (!answer_ && session_.hsts.mustUpgrade(url_)))) url_ = upgradeToHttps(url_);
  if (url::isBlockedPort(url_)) return "this port is for something else";
  // Pages of other sites need a process of their own.
  if (frame_ && url_.site() != frame_->site) return "a frame of another site";
  if (page_ && (isOpaque_ || url_.origin() != page_->origin())) {
    if (mode_ == ipc::RequestMode::SameOrigin) return "another origin";
    distance_ = std::max(distance_, url_.site() == page_->site() ? Relation::SameSite : Relation::CrossSite);
  }
  return std::nullopt;
}

void Loader::send() {
  const auto failLater = [this](const std::string& why) {
    // The delegate expects nothing yet if this is the first request.
    session_.loop.post([this, why, alive = std::weak_ptr<int>(alive_)] {
      if (!alive.expired()) fail("blocked", why);
    });
  };
  if (const auto why = checkAddress()) return failLater(*why);
  if (kind_ == LoadKind::Fetch && mode_ == ipc::RequestMode::NoCors) {
    // Nothing that a form could not do as well.
    if (!isSafelistedMethod(method_)) return failLater("a method that needs CORS");
    if (redirectMode_ != ipc::RedirectMode::Follow && distance_ != Relation::SameOrigin) return failLater("another origin");
    std::erase_if(extraHeaders_, [](const net::Header& h) {
      return !isSafelistedHeader(h) || equalsIgnoreAsciiCase(h.name, "range");
    });
  }
  if (isCors()) {
    const std::vector<std::string> headers = unsafeHeaderNames(extraHeaders_);
    if (!isSafelistedMethod(method_) || !headers.empty() || wantsProgress_) {
      const Permission* known = session_.permissions.find(permissionKey(), currentTime());
      if (!known || known->problemWith(method_, headers)) return sendPreflight(headers);
    }
  }
  sendRequest();
}

// ---- Answers of service workers ----

void Loader::startAnswer() {
  scheduleDrain();
  ipc::ServiceResponseHead answer = std::move(*answerHead_);
  answerHead_.reset();
  if (const auto why = checkAddress()) return fail("blocked", *why);
  // The answer decides what is shown, and the request decides which answers may come. Not CORS: the answer is the
  // service worker's own, and it has checked CORS already.
  if (answer.type == ipc::ServiceResponseType::Cors && mode_ == ipc::RequestMode::SameOrigin) {
    return fail("blocked", "a response of another origin to a request of the same origin");
  }
  // A page is navigated to, not loaded in no-cors mode, so an opaque response is never shown as one.
  if (answer.type == ipc::ServiceResponseType::Opaque && (mode_ != ipc::RequestMode::NoCors || isDocument())) {
    return fail("blocked", "an opaque response to a request with CORS or to a page");
  }
  // Documents count as redirect mode Manual: an opaque redirect leads on, and the answer may not say it was redirected.
  const ipc::RedirectMode effective = isDocument() ? ipc::RedirectMode::Manual : redirectMode_;
  if (answer.type == ipc::ServiceResponseType::OpaqueRedirect && effective != ipc::RedirectMode::Manual) {
    return fail("blocked", "an opaque redirect that the request does not allow");
  }
  if (answer.isRedirected && effective != ipc::RedirectMode::Follow) {
    return fail("blocked", "a redirected response that the request does not allow");
  }
  net::ResponseHead head;
  head.status = answer.status;
  head.reason = answer.statusText;
  for (const ipc::HttpHeader& h : answer.headers) head.headers.push_back({h.name, h.value});
  if (answer.type == ipc::ServiceResponseType::OpaqueRedirect) {
    discardAnswer();
    if (!isDocument()) return respondRedirect(answer.location);
    // A document leads on, as the redirect is one of the origin's. Without a location, there is nowhere to lead.
    if (answer.location.empty()) return fail("invalid redirect", "the answer has no location");
    return followRedirect(answer.status, answer.location);
  }
  // Redirects are followed as those of a server are, and relative to the address that was asked for.
  if (isRedirect(answer.status)) {
    if (const std::string* location = head.find("Location")) return followRedirect(answer.status, *location);
  }
  // Documents keep the address they asked for. Another address of http(s) is checked as the request's own; any other
  // one is shown, but the checks stay with the address that was asked for.
  std::string shown = url_.href();
  if (!isDocument() && !answer.url.empty()) {
    auto target = url::Url::parse(answer.url);
    if (target && target->isHttp() && target->href().size() <= kMaxUrlLength) {
      if (target->href() != url_.href()) {
        url_ = std::move(*target);
        if (const auto why = checkAddress()) return fail("blocked", *why);
        if (!isAllowedByPolicies()) return fail("blocked", "the policy of the page forbids this address");
        shown = url_.href();
      }
    } else if (target && answer.url.size() <= kMaxUrlLength) {
      shown = answer.url;
    }
  }
  if (answer.type == ipc::ServiceResponseType::Opaque && !isForOthers(head, distance_)) {
    return fail("blocked", "the server allows it only for its own pages");
  }
  ignoresBody_ = answer.status == 204 || answer.status == 205 || answer.status == 304 || method_ == "HEAD";
  const bool isOpaque = answer.type == ipc::ServiceResponseType::Opaque;
  Response base{.url = std::move(shown),
                .isRedirected = answer.isRedirected,
                .isOpaque = isOpaque,
                .isCors = answer.type == ipc::ServiceResponseType::Cors,
                .isDefault = answer.type == ipc::ServiceResponseType::Default};
  respondTo(head, std::move(base), true);
}

// Takes the pieces of the answer as the loader can pass them on, and then the end.
void Loader::drainAnswer() {
  if (!answer_) return;
  const std::weak_ptr<int> alive = alive_;
  while (answer_ && !isPaused_ && (phase_ == Phase::Sniffing || phase_ == Phase::Body)) {
    std::optional<std::vector<uint8_t>> piece = answer_->take();
    if (!piece) break;
    if (!ignoresBody_) {
      onData(*piece);
      if (alive.expired() || !answer_) return;
    }
  }
  if (!answer_ || !answer_->isEnded() || answer_->pending() > 0 || isPaused_) return;
  if (phase_ != Phase::Sniffing && phase_ != Phase::Body) return;
  const bool isOk = answer_->isOk();
  discardAnswer();
  finishBody(isOk ? "" : "the service worker broke off", "");
}

void Loader::scheduleDrain() {
  if (!answer_ || drainIsPosted_) return;
  drainIsPosted_ = true;
  session_.loop.post([this, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired()) return;
    drainIsPosted_ = false;
    drainAnswer();
  });
}

// What is left of the answer is acknowledged and dropped from here on.
void Loader::discardAnswer() {
  if (!answer_) return;
  answer_->detach();
  answer_.reset();
}

std::string Loader::permissionKey() const {
  return page_->site() + '\n' + origin() + '\n' + url_.href(false) + (withCredentials() ? "\n+" : "\n-");
}

void Loader::sendPreflight(const std::vector<std::string>& names) {
  phase_ = Phase::Preflight;
  net::Request request;
  request.url = url_.href(false);
  request.method = "OPTIONS";
  request.headers = {{"Accept", "*/*"}, {"Access-Control-Request-Method", method_}};
  if (!names.empty()) {
    std::string list;
    for (const std::string& n : names) list += (list.empty() ? "" : ",") + n;
    request.headers.push_back({"Access-Control-Request-Headers", std::move(list)});
  }
  request.headers.push_back({"Origin", origin()});
  addContext(request.headers);
  request_ = session_.http.start(std::move(request), page_->site(), ipc::CacheMode::NoStore, this);
}

void Loader::onPermission(const net::ResponseHead& head) {
  session_.http.cancel(std::exchange(request_, 0));
  if (const auto problem = corsProblem(head, origin(), withCredentials())) return fail("blocked", *problem);
  if (head.status < 200 || head.status > 299) return fail("blocked", "the server did not agree to the request");
  Permission p = Permission::from(head, withCredentials(), currentTime());
  if (const auto problem = p.problemWith(method_, unsafeHeaderNames(extraHeaders_))) return fail("blocked", *problem);
  session_.permissions.store(permissionKey(), std::move(p));
  phase_ = Phase::Head;
  sendRequest();
}

void Loader::sendRequest() {
  net::Request request;
  request.url = url_.href(false);
  request.method = method_;
  request.headers = requestHeaders();
  request.body = body_;
  auto mode = cacheMode_;
  for (const net::Header& h : extraHeaders_) {
    // The answer is only right for someone who asked like this.
    const std::string n = toAsciiLower(h.name);
    if (n == "range" || n.starts_with("if-") || n == "authorization") mode = ipc::CacheMode::NoStore;
  }
  // Every site has a cache of its own. In there, what one origin was allowed to
  // read is apart, as many servers mention this only when they are asked.
  std::string partition = cookieContext().topSite;
  if (isCors()) partition += "\ncors " + origin() + (withCredentials() ? " +" : " -");
  request_ = session_.http.start(std::move(request), partition, mode, this);
}

CookieContext Loader::cookieContext() const {
  CookieContext c;
  c.isNavigation = kind_ == LoadKind::Navigation;
  c.topSite = c.isNavigation ? url_.site() : page_->site();
  c.isCrossSite = page_ && url_.site() != page_->site();
  c.isUnsafe = !isSafeMethod(method_);
  return c;
}

void Loader::takeCookies(const net::ResponseHead& head) {
  for (const net::Header& h : head.headers) {
    if (withCredentials() && equalsIgnoreAsciiCase(h.name, "Set-Cookie")) session_.cookies.set(url_, h.value, cookieContext());
  }
  if (const std::string* sts = head.find("Strict-Transport-Security")) session_.hsts.update(url_, *sts);
}

std::vector<net::Header> Loader::requestHeaders() const {
  std::vector<net::Header> headers;
  switch (kind_) {
    case LoadKind::Navigation:
    case LoadKind::Frame:
      headers = {{"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
                 {"Upgrade-Insecure-Requests", "1"}};
      break;
    case LoadKind::Image:
      headers = {{"Accept", "image/avif,image/webp,image/png,image/svg+xml,image/*;q=0.8,*/*;q=0.5"}};
      break;
    case LoadKind::Stylesheet:
      headers = {{"Accept", "text/css,*/*;q=0.1"}};
      break;
    case LoadKind::Font:
    case LoadKind::Script:
    case LoadKind::Module:
    case LoadKind::Worker:
    case LoadKind::Fetch:
    case LoadKind::Report: break;
  }
  const auto setsItself = [&](std::string_view name) {
    return std::any_of(extraHeaders_.begin(), extraHeaders_.end(),
                       [&](const net::Header& h) { return equalsIgnoreAsciiCase(h.name, name); });
  };
  if (headers.empty() && !setsItself("Accept")) headers.push_back({"Accept", "*/*"});
  if (!setsItself("Accept-Language")) headers.push_back({"Accept-Language", "en"});
  headers.insert(headers.end(), extraHeaders_.begin(), extraHeaders_.end());
  if (isCors()) {
    headers.push_back({"Origin", origin()});
  } else if (method_ != "GET" && method_ != "HEAD") {
    // Not more than the policy allows to say.
    const bool isHidden = !page_ || (page_->isHttp() && url::referrerFor(*page_, url_, referrerPolicy_).empty());
    headers.push_back({"Origin", isHidden ? "null" : origin()});
  }
  if (withCredentials()) {
    if (std::string value = session_.cookies.header(url_, cookieContext()); !value.empty()) {
      headers.push_back({"Cookie", std::move(value)});
    }
  }
  addContext(headers);
  return headers;
}

void Loader::addContext(std::vector<net::Header>& headers) const {
  const bool isNavigation = isDocument();
  if (page_ && !isOpaque_) {
    if (std::string value = url::referrerFor(*page_, url_, referrerPolicy_); !value.empty()) {
      headers.push_back({"Referer", std::move(value)});
    }
  }
  if (isTrustworthy(url_)) {
    const char* site = !page_                               ? "none"
                       : distance_ == Relation::SameOrigin ? "same-origin"
                       : distance_ == Relation::SameSite   ? "same-site"
                                                           : "cross-site";
    headers.push_back({"Sec-Fetch-Site", site});
    headers.push_back({"Sec-Fetch-Mode", isNavigation                              ? "navigate"
                                          : mode_ == ipc::RequestMode::Cors       ? "cors"
                                          : mode_ == ipc::RequestMode::SameOrigin ? "same-origin"
                                                                                  : "no-cors"});
    const char* destination = "empty";
    switch (kind_) {
      case LoadKind::Navigation: destination = "document"; break;
      case LoadKind::Frame: destination = "iframe"; break;
      case LoadKind::Image: destination = "image"; break;
      case LoadKind::Stylesheet: destination = "style"; break;
      case LoadKind::Font: destination = "font"; break;
      case LoadKind::Script:
      case LoadKind::Module: destination = "script"; break;
      case LoadKind::Worker: destination = "worker"; break;
      case LoadKind::Report: destination = "report"; break;
      case LoadKind::Fetch: break;
    }
    headers.push_back({"Sec-Fetch-Dest", destination});
  }
}

// The page only gets to know that there is a redirect, and where it leads if the request was for its own origin.
void Loader::respondRedirect(std::string_view location) {
  response_ = {.url = url_.href()};
  if (distance_ == Relation::SameOrigin && !isOpaque_) {
    if (auto target = redirectTarget(location); target && target->isHttp() && target->href().size() <= kMaxUrlLength) {
      response_.location = target->href();
    }
  }
  session_.http.cancel(std::exchange(request_, 0));
  const std::weak_ptr<int> alive = alive_;
  delegate_->onResponse(response_);
  if (!alive.expired()) delegate_->onEnd("", "");
}

// Where a redirect to `location` leads: relative to the address, and with its fragment if it has none.
std::optional<url::Url> Loader::redirectTarget(std::string_view location) const {
  auto target = url::Url::parse(location, &url_);
  if (target && !target->fragment() && url_.fragment()) target = url::Url::parse(target->href() + "#" + *url_.fragment());
  return target;
}

void Loader::followRedirect(int status, std::string_view location) {
  discardAnswer();
  if (redirectMode_ == ipc::RedirectMode::Error) return fail("redirected", "which the page does not allow");
  if (redirectMode_ == ipc::RedirectMode::Manual) return respondRedirect(location);
  if (!isRedirect(status)) status = 302;  // an opaque redirect of a service worker may have no status
  if (++redirects_ > kMaxRedirects) return fail("too many redirects", "");
  auto target = redirectTarget(location);
  if (!target) return fail("invalid redirect", "the target is not a valid URL");
  if (!target->isHttp()) return fail("invalid redirect", "to the scheme " + target->scheme());
  if (target->href().size() > kMaxUrlLength) return fail("invalid redirect", "the URL is too long");
  const bool isSameOrigin = target->origin() == url_.origin();
  if (mode_ == ipc::RequestMode::Cors && (isCors() || !isSameOrigin) && (!target->username().empty() || !target->password().empty())) {
    return fail("blocked", "a redirect to a URL with a user name");
  }
  session_.http.cancel(request_);
  // Browsers have always asked with a GET after these, whatever the first was.
  if ((status == 303 && method_ != "GET" && method_ != "HEAD") ||
      ((status == 301 || status == 302) && method_ == "POST")) {
    method_ = "GET";
    body_ = {};
    std::erase_if(extraHeaders_, [](const net::Header& h) { return toAsciiLower(h.name).starts_with("content-"); });
  }
  if (!isSameOrigin) {
    isTainted_ |= page_ && url_.origin() != page_->origin();
    std::erase_if(extraHeaders_, [](const net::Header& h) { return equalsIgnoreAsciiCase(h.name, "authorization"); });
  }
  url_ = std::move(*target);
  if (!isAllowedByPolicies()) return fail("blocked", "the policy of the page forbids where a redirect leads");
  send();
}

bool Loader::isAllowedByPolicies() {
  if (!policies_) return true;
  csp::Load what = csp::Load::Connect;
  switch (kind_) {
    case LoadKind::Navigation:
    case LoadKind::Report: return true;
    case LoadKind::Frame: what = csp::Load::Frame; break;
    case LoadKind::Image: what = csp::Load::Image; break;
    case LoadKind::Stylesheet: what = csp::Load::Style; break;
    case LoadKind::Font: what = csp::Load::Font; break;
    case LoadKind::Script:
    case LoadKind::Module: what = csp::Load::Script; break;
    case LoadKind::Worker: what = csp::Load::Worker; break;
    case LoadKind::Fetch: break;
  }
  if (policies_->upgradesRequests() && url_.scheme() == "http") url_ = upgradeToHttps(url_);
  std::vector<csp::Violation> violations;
  if (policies_->allowsLoad(what, url_, frame_ ? frame_->parent : *page_, policyCredentials_, &violations, true)) return true;
  for (const csp::Violation& v : violations) {
    if (!v.isReportOnly) forbiddenBy_ |= uint64_t{1} << v.index;
  }
  return false;
}

void Loader::onSent(uint64_t bytes) {
  constexpr std::chrono::milliseconds kPause{50};
  const auto now = EventLoop::Clock::now();
  if (!wantsProgress_ || phase_ != Phase::Head || (bytes < body_.size() && now - lastSent_ < kPause)) return;
  lastSent_ = now;
  delegate_->onSent(bytes);
}

void Loader::onHead(const net::ResponseHead& head) {
  if (phase_ == Phase::Preflight) return onPermission(head);
  takeCookies(head);
  if (isCors()) {
    if (const auto problem = corsProblem(head, origin(), withCredentials())) return fail("blocked", *problem);
  } else if (!isDocument() && !isForOthers(head, distance_)) {
    return fail("blocked", "the server allows it only for its own pages");
  }
  if (const auto policy = joinedHeader(head, "Referrer-Policy"); policy && isRedirect(head.status)) {
    referrerPolicy_ = url::referrerPolicyFromHeader(*policy).value_or(referrerPolicy_);
  }
  if (const std::string* location = head.find("Location"); location && isRedirect(head.status)) {
    return followRedirect(head.status, *location);
  }
  respondTo(head,
            {.url = url_.href(),
             .isRedirected = redirects_ > 0,
             .isOpaque = mode_ == ipc::RequestMode::NoCors && distance_ != Relation::SameOrigin,
             .isCors = isCors()},
            false);
}

// The response of a server, or of a service worker's answer (`fromAnswer`), once its head is there. `base` has what the
// caller knows of it already.
void Loader::respondTo(const net::ResponseHead& head, Response base, bool fromAnswer) {
  ContentType type = contentType(head);
  base.status = head.status;
  base.mimeType = std::move(type.mimeType);
  base.charset = std::move(type.charset);
  base.statusText = head.reason.substr(0, kMaxStatusText);
  response_ = std::move(base);
  const std::string* options = head.find("X-Content-Type-Options");
  noSniff_ = options && equalsIgnoreAsciiCase(trimHttpSpace(*options), "nosniff");
  if (kind_ == LoadKind::Report || (kind_ == LoadKind::Fetch && response_.isOpaque)) {
    // The page could not do anything with it, so its process does not get it, unless a script asked for it as it is.
    const bool isHidden = isDocumentType(response_.mimeType) && (response_.mimeType != "text/plain" || noSniff_);
    if (kind_ == LoadKind::Fetch && wantsOpaque_ && !isHidden) return respondOpaque(head);
    response_ = {.isOpaque = true};
    discardAnswer();
    session_.http.cancel(std::exchange(request_, 0));
    const std::weak_ptr<int> alive = alive_;
    delegate_->onResponse(response_);
    if (!alive.expired()) delegate_->onEnd("", "");
    return;
  }
  if (isForScripts() && kind_ != LoadKind::Worker) {
    size_t size = 0;
    const ExposedHeaders exposed(head, withCredentials());
    for (const net::Header& h : head.headers) {
      if (equalsIgnoreAsciiCase(h.name, "Set-Cookie") || equalsIgnoreAsciiCase(h.name, "Set-Cookie2")) continue;
      // An answer's headers are those the service worker's response has, which it has filtered already.
      if (!fromAnswer && response_.isCors && !exposed.contains(h.name)) continue;
      size += h.name.size() + h.value.size() + 8;
      if (size > kMaxHeaderBytes) break;
      response_.headers.push_back(h);
    }
  }
  if ((isDocument() || kind_ == LoadKind::Worker) && !takePolicies(head)) return fail("bad response", "the headers are too long");
  if (isDocument()) {
    if (const auto value = joinedHeader(head, "Content-Disposition")) {
      Disposition d = parseDisposition(*value);
      response_.isDownload = d.isAttachment;
      response_.fileName = std::move(d.fileName);
    }
    if (const std::string* length = head.find("Content-Length"); length && !head.find("Content-Encoding")) {
      const std::string_view n = trimHttpSpace(*length);
      if (std::from_chars(n.data(), n.data() + n.size(), response_.length).ec != std::errc() || response_.length < 0) response_.length = -1;
    }
  }
  if (frame_ && !response_.isDownload && !mayBeFramed(head)) return fail("refused", "the page does not allow to be shown in this frame");

  switch (kind_) {
    case LoadKind::Navigation:
    case LoadKind::Frame:
      if (!response_.mimeType.empty() || response_.isDownload) return respond();
      phase_ = Phase::Sniffing;
      sniffTimer_ = session_.loop.addTimer(kSniffTime, [this] { sniff(); });
      return;
    case LoadKind::Stylesheet:
      if (response_.mimeType != "text/css") return fail("blocked", "not a stylesheet");
      return respond();
    case LoadKind::Script:
      if (isNoScript(response_.mimeType, noSniff_, !response_.isOpaque)) return fail("blocked", "not a script");
      return respond();
    case LoadKind::Font:
    case LoadKind::Module:
    case LoadKind::Worker:
    case LoadKind::Fetch:
    case LoadKind::Report: return respond();
    case LoadKind::Image:
      if (isDocumentType(response_.mimeType)) return fail("blocked", "not an image");
      // SVG is text, so its bytes cannot confirm that it is an image.
      if (response_.mimeType == "image/svg+xml") return respond();
      phase_ = Phase::Sniffing;
      return;
  }
}

// A script asked for the answer of another origin as it is: with its address, status and type, and the headers that
// the page needs to use it. The type is needed for a stylesheet or a script, which is refused without one. The body is
// that of the response, as the cache keeps it.
void Loader::respondOpaque(const net::ResponseHead& head) {
  response_ = {.url = url_.href(), .status = head.status, .mimeType = response_.mimeType, .charset = response_.charset, .isOpaque = true};
  for (const char* name : {"Content-Type", "X-Content-Type-Options", "Cross-Origin-Resource-Policy"}) {
    if (auto value = joinedHeader(head, name)) response_.headers.push_back({name, std::move(*value)});
  }
  respond();
}

// The renderer needs those that restrict the page or worker. It must not go without one.
bool Loader::takePolicies(const net::ResponseHead& head) {
  size_t size = 0;
  for (const char* name : {"Content-Security-Policy", "Content-Security-Policy-Report-Only", "Referrer-Policy", "X-Frame-Options"}) {
    if (auto value = joinedHeader(head, name)) {
      size += value->size();
      response_.headers.push_back({name, std::move(*value)});
    }
  }
  return size <= kMaxHeaderBytes;
}

bool Loader::mayBeFramed(const net::ResponseHead& head) const {
  csp::Policies policies;
  if (const auto value = joinedHeader(head, "Content-Security-Policy")) policies.addHeader(*value, false);
  if (policies.has("frame-ancestors")) {
    return std::all_of(frame_->ancestors.begin(), frame_->ancestors.end(),
                       [&](const url::Url& a) { return policies.allowsTarget("frame-ancestors", a, url_, nullptr); });
  }
  const auto options = joinedHeader(head, "X-Frame-Options");
  if (!options) return true;
  std::set<std::string> words;
  for (std::string_view rest = *options;;) {
    const size_t end = std::min(rest.find(','), rest.size());
    words.insert(toAsciiLower(trimHttpSpace(rest.substr(0, end))));
    if (end == rest.size()) break;
    rest.remove_prefix(end + 1);
  }
  // Contradictions count as a no.
  if (words.contains("deny") || (words.size() > 1 && (words.contains("sameorigin") || words.contains("allowall")))) return false;
  return !words.contains("sameorigin") ||
         std::all_of(frame_->ancestors.begin(), frame_->ancestors.end(), [&](const url::Url& a) { return a.origin() == url_.origin(); });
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
  finishBody(error == net::NetError::Ok ? "" : net::toString(error), std::string(detail));
}

// The body is over, for better or worse. A short body is known in full only now. If it broke off, what came may still
// be shown.
void Loader::finishBody(const std::string& error, const std::string& detail) {
  if (phase_ == Phase::Sniffing) {
    if (!decideType()) return fail("blocked", "not an image");
    respond();
  }
  if (phase_ == Phase::Held) {
    end_ = End{error, detail};
  } else {
    delegate_->onEnd(error, detail);
  }
}

void Loader::sniff() {
  if (!decideType()) return fail("blocked", "not an image");
  respond();
}

// Returns false if the page may not have this response.
bool Loader::decideType() {
  if (isDocument()) {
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
  if (isDocument() && response_.status >= 200 && response_.status < 300 && response_.status != 204 && response_.status != 205) {
    // A frame rather says that it cannot show something, as saving that would be a surprise.
    response_.isDownload |= frame_ ? response_.mimeType == "application/octet-stream" : !isShownAsPage(response_.mimeType);
  } else {
    response_.isDownload = false;
  }
  if (kind_ == LoadKind::Navigation || response_.isDownload) {
    phase_ = Phase::Held;
    pause();
    return delegate_->onResponse(response_);
  }
  phase_ = Phase::Body;
  delegate_->onResponse(response_);
  if (!buffer_.empty()) delegate_->onBody(std::exchange(buffer_, {}));
  scheduleDrain();
}

namespace {
constexpr size_t kMaxAbandoned = 100;
constexpr std::chrono::seconds kAbandonedTime{60};

class Nobody final : public Loader::Delegate {
 public:
  Nobody(Session& session, uint64_t id, std::unique_ptr<Loader> loader) : session_(session), id_(id), loader_(std::move(loader)) {}
  void onResponse(const Response&) override {}
  void onBody(std::span<const uint8_t>) override {}
  void onEnd(const std::string&, const std::string&) override { session_.abandoned.erase(id_); }  // destroys this

 private:
  Session& session_;
  const uint64_t id_;
  const std::unique_ptr<Loader> loader_;
};
}  // namespace

void Loader::letGo(std::unique_ptr<Loader> loader) {
  Session& session = loader->session_;
  if (session.abandoned.size() >= kMaxAbandoned) return;
  Loader& l = *loader;
  const uint64_t id = ++session.lastAbandoned;
  const auto nobody = std::make_shared<Nobody>(session, id, std::move(loader));
  l.delegate_ = nobody.get();
  session.abandoned.emplace(id, nobody);
  session.loop.addTimer(kAbandonedTime, [&session, id] { session.abandoned.erase(id); });
  l.resume();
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
  discardAnswer();
  delegate_->onEnd(error, detail);
}

}  // namespace twb::network
