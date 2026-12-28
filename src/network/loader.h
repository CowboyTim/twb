#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "csp/policy.h"
#include "ipc/bytes.h"
#include "ipc/service_fetch_messages.h"
#include "net/transport.h"
#include "network/cors.h"
#include "network/http.h"
#include "url/url.h"

namespace twb::network {

// Longer URLs fail. They would not fit in a message.
inline constexpr size_t kMaxUrlLength = 32 * 1024;

enum class LoadKind { Navigation, Frame, Image, Stylesheet, Font, Script, Module, Worker, Fetch, Report };

// Where a document would be shown.
struct FrameTerms {
  std::string site;  // that of the tab
  url::Url parent;   // whose policies count
  std::vector<url::Url> ancestors;
};

// The body of a service worker's answer, as its pieces come in. The sender pushes pieces and then the end. The loader
// takes pieces as it can pass them on, and each one is acknowledged when it is taken. Once detached, nothing waits for
// the pieces: they are acknowledged and dropped.
class AnswerFeed {
 public:
  explicit AnswerFeed(std::function<void()> acknowledge);
  AnswerFeed(const AnswerFeed&) = delete;
  AnswerFeed& operator=(const AnswerFeed&) = delete;

  void push(std::vector<uint8_t> piece);
  void end(bool isOk);
  // Pieces that are not acknowledged yet.
  size_t pending() const { return pieces_.size(); }
  bool isEnded() const { return isEnded_; }
  bool isOk() const { return isOk_; }

  // The loader's side. `wake` is called when a piece or the end comes.
  void attach(std::function<void()> wake);
  void detach();
  std::optional<std::vector<uint8_t>> take();

 private:
  std::function<void()> acknowledge_, wake_;
  std::deque<std::vector<uint8_t>> pieces_;
  bool isEnded_ = false, isOk_ = true, isDetached_ = false;
};

// Decodes the head of an answer; nothing if it is not one that a service worker could give.
std::optional<ipc::ServiceResponseHead> readAnswer(const ipc::Bytes& bytes);

struct LoadRequest {
  LoadKind kind = LoadKind::Navigation;
  url::Url url;
  // The document that wants this; for navigations the one with the link, and
  // none if the user chose the URL.
  std::optional<url::Url> page;
  bool isOpaque = false;  // it is of no origin that others could be of, too
  ipc::RequestMode mode = ipc::RequestMode::NoCors;
  ipc::Credentials credentials = ipc::Credentials::Include;
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  ipc::CacheMode cacheMode = ipc::CacheMode::Normal;
  std::string method = "GET";
  std::vector<net::Header> headers = {};  // those that a script may not set are left out
  Content body = {};
  bool wantsProgress = false;  // Delegate::onSent
  ipc::RedirectMode redirect = ipc::RedirectMode::Follow;
  // Those of the page. The renderer has applied them to `url`; here they count
  // for where redirects lead. Null if there are none.
  std::shared_ptr<const csp::Policies> policies = nullptr;
  csp::Credentials policyCredentials = {};
  std::shared_ptr<const FrameTerms> frame = nullptr;  // for LoadKind::Frame, whose policies are those of the parent
  // An answer of a service worker, with its body in `answer`. Then nothing is asked of a server, unless the
  // answer is an opaque redirect that is to be followed.
  std::optional<ipc::ServiceResponseHead> answerHead = std::nullopt;
  std::shared_ptr<AnswerFeed> answer = nullptr;
  bool wantsOpaque = false;  // see ipc::StartFetch
};

struct Response {
  std::string url;
  int status = 0;
  std::string mimeType;
  std::string charset;
  std::string statusText = {};
  std::vector<net::Header> headers = {};
  bool isRedirected = false, isOpaque = false, isCors = false;
  bool isDefault = false;  // made by a script
  // For RedirectMode::Manual, where the redirect leads, if the request was for the origin of the client.
  std::string location = {};
  // Of documents: it is to be saved, under this name, which may be empty or anything else.
  bool isDownload = false;
  std::string fileName = {};
  int64_t length = -1;  // of the body, if known
};

// Loads one resource: follows redirects, chooses request headers, determines
// the type, and withholds what the page may not have.
class Loader final : private net::TransportClient {
 public:
  // onResponse comes at most once, then any onBody, then one onEnd. The loader
  // may be destroyed from inside onEnd, but not from the others.
  class Delegate {
   public:
    virtual ~Delegate() = default;
    // Before that, and not too often.
    virtual void onSent(uint64_t /*bytes*/) {}
    virtual void onResponse(const Response& response) = 0;
    virtual void onBody(std::span<const uint8_t> data) = 0;
    // `error` is empty if the response is complete.
    virtual void onEnd(const std::string& error, const std::string& detail) = 0;
  };

  // The delegate is never called from inside the constructor.
  Loader(Session& session, LoadRequest request, Delegate* delegate);
  ~Loader() override;
  Loader(const Loader&) = delete;
  Loader& operator=(const Loader&) = delete;

  const url::Url& url() const { return url_; }  // the latest, after redirects
  const Response& response() const { return response_; }
  ipc::CacheMode cacheMode() const { return cacheMode_; }

  // A navigation, or anything that is to be saved, stops after onResponse, until this gives it a new delegate for
  // the rest: the body so far, and if it has ended already, that.
  void release(Delegate* delegate);

  // Goes on without anyone who wants the answer, though not forever.
  static void letGo(std::unique_ptr<Loader> loader);

  // A bit for each policy that forbids where a redirect leads.
  uint64_t forbiddenBy() const { return forbiddenBy_; }

  // Holds back the body (of a service worker's answer, too) until resume().
  void pause() {
    isPaused_ = true;
    session_.http.pause(request_);
  }
  void resume() {
    isPaused_ = false;
    session_.http.resume(request_);
    scheduleDrain();
  }

 private:
  enum class Phase {
    Preflight,  // asks the server whether the request may be made
    Head,
    Sniffing,  // the type depends on the start of the body, kept in buffer_
    Held,      // waits for release(), with the body going to buffer_
    Body,
  };

  void onSent(uint64_t bytes) override;
  void onHead(const net::ResponseHead& head) override;
  void onData(std::span<const uint8_t> data) override;
  void onDone(net::NetError error, std::string_view detail) override;

  void send();
  std::optional<std::string> checkAddress();
  void sendRequest();
  void sendPreflight(const std::vector<std::string>& headers);
  void onPermission(const net::ResponseHead& head);
  std::string permissionKey() const;
  CookieContext cookieContext() const;
  void takeCookies(const net::ResponseHead& head);
  std::vector<net::Header> requestHeaders() const;
  void followRedirect(int status, std::string_view location);
  std::optional<url::Url> redirectTarget(std::string_view location) const;
  void respondRedirect(std::string_view location);
  void addContext(std::vector<net::Header>& headers) const;  // who asks, and for what
  bool isForScripts() const { return kind_ == LoadKind::Module || kind_ == LoadKind::Worker || kind_ == LoadKind::Fetch; }
  // Whether another origin has a say in it.
  bool isCors() const { return mode_ == ipc::RequestMode::Cors && distance_ != Relation::SameOrigin; }
  bool withCredentials() const {
    return credentials_ == ipc::Credentials::Include ||
           (credentials_ == ipc::Credentials::SameOrigin && distance_ == Relation::SameOrigin);
  }
  std::string origin() const { return page_ && page_->isHttp() && !isTainted_ && !isOpaque_ ? page_->origin() : "null"; }
  bool isAllowedByPolicies();
  bool takePolicies(const net::ResponseHead& head);
  bool mayBeFramed(const net::ResponseHead& head) const;
  bool isDocument() const { return kind_ == LoadKind::Navigation || kind_ == LoadKind::Frame; }
  void sniff();
  bool decideType();
  void respond();
  void respondTo(const net::ResponseHead& head, Response base, bool fromAnswer);
  void respondOpaque(const net::ResponseHead& head);
  void fail(const std::string& error, const std::string& detail);
  void finishBody(const std::string& error, const std::string& detail);

  void startAnswer();
  void drainAnswer();
  void scheduleDrain();
  void discardAnswer();

  Session& session_;
  const LoadKind kind_;
  url::Url url_;
  const std::optional<url::Url> page_;
  const bool isOpaque_;
  const std::shared_ptr<const FrameTerms> frame_;
  const ipc::CacheMode cacheMode_;
  std::string method_;
  std::vector<net::Header> extraHeaders_;
  Content body_;
  const bool wantsProgress_;
  EventLoop::Clock::time_point lastSent_{};
  const ipc::RequestMode mode_;
  const ipc::Credentials credentials_;
  url::ReferrerPolicy referrerPolicy_;
  const ipc::RedirectMode redirectMode_;
  const std::shared_ptr<const csp::Policies> policies_;
  const csp::Credentials policyCredentials_;
  const bool wantsOpaque_;
  uint64_t forbiddenBy_ = 0;
  bool isTainted_ = false;  // another origin has sent it on, so ours must not be named
  Delegate* delegate_;

  CachingTransport::RequestId request_ = 0;
  int redirects_ = 0;
  // How far the sites of all requests so far are from the page's.
  Relation distance_ = Relation::SameOrigin;

  Phase phase_ = Phase::Head;
  bool noSniff_ = false;
  Response response_;
  std::vector<uint8_t> buffer_;
  EventLoop::TimerId sniffTimer_ = 0;
  struct End {
    std::string error, detail;
  };
  std::optional<End> end_;  // while held

  // An answer of a service worker: its head until it is looked at, and its body until it is taken.
  std::optional<ipc::ServiceResponseHead> answerHead_;
  std::shared_ptr<AnswerFeed> answer_;
  bool isPaused_ = false;      // pieces of the answer wait
  bool ignoresBody_ = false;   // there is no body for this status or method
  bool drainIsPosted_ = false;

  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::network
