#include "network/client.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "base/log.h"
#include "base/strings.h"
#include "csp/sandbox.h"

namespace twb::network {
namespace {

constexpr size_t kMaxChunk = 32 * 1024;

// Data the renderer has not acknowledged, per fetch. The number of messages
// counts too: a server that sends single bytes would otherwise fill the
// channel's queue.
constexpr size_t kMaxOutstandingBytes = 1024 * 1024;
constexpr size_t kMaxOutstandingMessages = 96;

// Together with the limit above this stays below what a channel can queue.
constexpr size_t kMaxRunning = 32;
constexpr size_t kMaxWaiting = 10000;

constexpr size_t kMaxCookieText = 48 * 1024;
constexpr size_t kMaxDocuments = 2000;

}  // namespace

class Client::Fetch final : public Loader::Delegate {
 public:
  Fetch(Client& client, const ipc::StartFetch& m) : client_(client), id_(m.fetch), document_(m.document) {
    if (m.kind == ipc::FetchKind::Document) frame_ = {m.frame, m.parent, m.isOpaque};
    isKeptAlive_ = m.isKeptAlive && m.kind == ipc::FetchKind::Fetch;
  }
  // A document outlives the one with the link that led to it.
  bool belongsTo(ipc::DocumentId d) const { return frame_ ? frame_->id == d || frame_->parent == d : document_ == d; }

  void start(LoadRequest request) {
    loader_ = std::make_unique<Loader>(client_.session_, std::move(request), this);
  }
  void adopt(std::unique_ptr<Loader> navigation) {
    loader_ = std::move(navigation);
    onResponse(loader_->response());
    loader_->release(this);
  }

  // The one who wanted it is gone.
  void abandon() {
    if (!isKeptAlive_ || !loader_) return;
    Loader::letGo(std::move(loader_));
    pending_.clear();
  }

  bool isRunning() const { return loader_ != nullptr; }
  bool isStarted() const { return isStarted_; }  // and not stopped
  bool isSettled() const { return !loader_ && outstanding_ == 0; }
  void stop() {
    isStarted_ = false;
    loader_.reset();
    pending_.clear();
  }

  // Returns false if the renderer claims to have used more than it got.
  bool dataUsed(size_t bytes) {
    if (bytes > outstanding_) return false;
    outstanding_ -= bytes;
    while (bytes > 0) {
      const size_t part = std::min(bytes, messages_.front());
      messages_.front() -= part;
      bytes -= part;
      if (messages_.front() == 0) messages_.pop_front();
    }
    if (paused_ && loader_ && outstanding_ < kMaxOutstandingBytes / 2 &&
        messages_.size() < kMaxOutstandingMessages / 2) {
      paused_ = false;
      loader_->resume();
    }
    return true;
  }

 private:
  void onResponse(const Response& r) override {
    if (frame_) client_.documents_[frame_->id] = documentFrom(loader_->url(), r.headers, frame_->parent, frame_->isOpaque);
    ipc::ResponseStart m{.fetch = id_,
                         .url = r.url,
                         .status = r.status,
                         .mimeType = r.mimeType,
                         .charset = r.charset,
                         .statusText = r.statusText,
                         .isRedirected = r.isRedirected,
                         .isOpaque = r.isOpaque,
                         .isCors = r.isCors};
    for (const net::Header& h : r.headers) m.headers.push_back({h.name, h.value});
    client_.channel_.send(std::move(m));
  }
  // HTTP/2 and 3 deliver data in small pieces, so gathers what comes in together.
  void onBody(std::span<const uint8_t> data) override {
    if (pending_.empty()) {
      client_.session_.loop.post([this, alive = std::weak_ptr<int>(alive_)] {
        if (!alive.expired()) flush();
      });
    }
    pending_.insert(pending_.end(), data.begin(), data.end());
    if (pending_.size() >= kMaxChunk) flush();
  }
  void flush() {
    std::span<const uint8_t> data = pending_;
    while (!data.empty()) {
      const auto chunk = data.first(std::min(data.size(), kMaxChunk));
      client_.channel_.send(ipc::ResponseData{id_, {chunk.begin(), chunk.end()}});
      outstanding_ += chunk.size();
      messages_.push_back(chunk.size());
      data = data.subspan(chunk.size());
    }
    pending_.clear();
    if (!paused_ && loader_ &&
        (outstanding_ > kMaxOutstandingBytes || messages_.size() > kMaxOutstandingMessages)) {
      paused_ = true;
      loader_->pause();
    }
  }
  void onEnd(const std::string& error, const std::string& detail) override {
    flush();
    if (!error.empty()) {
      TWB_LOG(Info) << loader_->url().href() << ": " << error << ": " << detail;
    }
    client_.fetchEnded(id_, error, loader_ ? loader_->forbiddenBy() : 0);  // destroys this
  }

  Client& client_;
  const ipc::FetchId id_;
  const ipc::DocumentId document_;
  struct Frame {
    ipc::DocumentId id, parent;
    bool isOpaque;
  };
  std::optional<Frame> frame_;  // for a document
  bool isKeptAlive_ = false, isStarted_ = true;
  std::unique_ptr<Loader> loader_;  // null once it has ended
  size_t outstanding_ = 0;
  std::deque<size_t> messages_;  // the unacknowledged part of each
  std::vector<uint8_t> pending_;  // not sent yet
  bool paused_ = false;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

Client::Client(Session& session, UniqueFd channel, GoneHandler onGone)
    : session_(session),
      onGone_(std::move(onGone)),
      channel_(
          session.loop, std::move(channel),
          [this](ipc::RendererToNetwork m) {
            std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
          },
          [this](std::string_view reason) {
            if (reason == "malformed message" || reason == "oversized message") {
              return misbehave(reason);
            }
            const auto handler = std::move(onGone_);
            handler(false);
          }) {}

Client::~Client() {
  for (const auto& [id, f] : fetches_) f->abandon();
}

Client::Document* Client::find(ipc::DocumentId id) {
  const auto it = documents_.find(id);
  return it == documents_.end() ? nullptr : &it->second;
}

Client::Document Client::documentFrom(const url::Url& url, const std::vector<net::Header>& headers, ipc::DocumentId parent, bool isOpaque) {
  csp::Policies policies;
  // In this order the renderer has them, too, and it counts for `forbiddenBy`.
  for (const net::Header& h : headers) {
    if (h.name.starts_with("Content-Security-Policy")) policies.addHeader(h.value, h.name.ends_with("Report-Only"));
  }
  Document d{.url = url, .parent = parent, .isOpaque = isOpaque || (policies.sandbox() & csp::kNoOrigin)};
  if (!policies.isEmpty()) d.policies = std::make_shared<const csp::Policies>(std::move(policies));
  return d;
}

void Client::deliver(std::unique_ptr<Loader> navigation) {
  TWB_CHECK(documents_.empty());
  documents_.emplace(0, documentFrom(navigation->url(), navigation->response().headers, 0, false));
  // Asking again about a page says nothing about its images, which rarely change.
  if (navigation->cacheMode() != ipc::CacheMode::Validate) cacheMode_ = navigation->cacheMode();
  Fetch& fetch = *fetches_.emplace(0, std::make_unique<Fetch>(*this, ipc::StartFetch())).first->second;
  ++running_;
  fetch.adopt(std::move(navigation));
}

void Client::on(ipc::StartFetch m) {
  if (documents_.empty()) return misbehave("a fetch before it has a page");
  if (!find(m.document) || !find(m.parent)) return misbehave("a fetch for a document that is not there");
  if (m.fetch <= lastId_) return misbehave("a fetch id out of order");
  lastId_ = m.fetch;
  if (waiting_.size() >= kMaxWaiting) {
    return channel_.send(ipc::ResponseEnd{m.fetch, "too many requests"});
  }
  if (m.body.size() > 1) return misbehave("a request with several bodies");
  if (m.kind == ipc::FetchKind::Document && !takeNumber(m.frame)) return misbehave("a document id out of order");
  // Nothing can be shown before the stylesheets are there, and scripts hold up
  // the page.
  if (m.kind != ipc::FetchKind::Image) {
    waiting_.push_front(std::move(m));
  } else {
    waiting_.push_back(std::move(m));
  }
  startWaiting();
}

void Client::startWaiting() {
  // Those that are kept alive do not wait, as the page may be gone soon.
  while (!waiting_.empty() && (running_ < kMaxRunning || (waiting_.front().isKeptAlive && running_ < 2 * kMaxRunning))) {
    ipc::StartFetch m = std::move(waiting_.front());
    waiting_.pop_front();
    auto url = m.url.size() <= kMaxUrlLength ? url::Url::parse(m.url) : std::nullopt;
    if (!url || !url->isHttp() || url->href().size() > kMaxUrlLength) {
      channel_.send(ipc::ResponseEnd{m.fetch, "invalid URL"});
      continue;
    }
    const Document& document = *find(m.document);
    LoadRequest request{.url = std::move(*url),
                        .page = document.url,
                        .isOpaque = document.isOpaque,
                        .mode = m.kind == ipc::FetchKind::Module && m.mode == ipc::RequestMode::NoCors ? ipc::RequestMode::Cors : m.mode,
                        .credentials = m.credentials,
                        .referrerPolicy = m.referrerPolicy,
                        .cacheMode = cacheMode_,
                        .policies = document.policies,
                        .policyCredentials = {std::move(m.nonce), std::move(m.integrity), m.isParserInserted}};
    switch (m.kind) {
      case ipc::FetchKind::Image: request.kind = LoadKind::Image; break;
      case ipc::FetchKind::Stylesheet: request.kind = LoadKind::Stylesheet; break;
      case ipc::FetchKind::Font:
        request.kind = LoadKind::Font;
        request.mode = ipc::RequestMode::Cors;
        break;
      case ipc::FetchKind::Script: request.kind = LoadKind::Script; break;
      case ipc::FetchKind::Module: request.kind = LoadKind::Module; break;
      case ipc::FetchKind::Document:
        prepareFrame(m, request);
        if (!m.body.empty()) {
          const auto body = m.body[0].map(ipc::kMaxRequestBody);
          if (!body) {
            channel_.send(ipc::ResponseEnd{m.fetch, "the request is too large"});
            continue;
          }
          request.method = "POST";
          request.body.assign(body->bytes().begin(), body->bytes().end());
          for (ipc::HttpHeader& h : m.headers) {
            if (equalsIgnoreAsciiCase(h.name, "Content-Type")) request.headers.push_back({std::move(h.name), std::move(h.value)});
          }
        }
        if (m.cacheMode != ipc::CacheMode::Normal) request.cacheMode = m.cacheMode;
        break;
      case ipc::FetchKind::Report:
        // Not more than what any page can send to anyone.
        request.mode = ipc::RequestMode::NoCors;
        m.method = "POST";
        m.headers = {{"Content-Type", "application/csp-report"}};
        [[fallthrough]];
      case ipc::FetchKind::Fetch: {
        request.kind = m.kind == ipc::FetchKind::Report ? LoadKind::Report : LoadKind::Fetch;
        request.method = m.method;
        for (ipc::HttpHeader& h : m.headers) request.headers.push_back({std::move(h.name), std::move(h.value)});
        if (!m.body.empty()) {
          const auto body = m.body[0].map(ipc::kMaxRequestBody);
          if (!body) {
            channel_.send(ipc::ResponseEnd{m.fetch, "the request is too large"});
            continue;
          }
          request.body.assign(body->bytes().begin(), body->bytes().end());
        }
        request.redirect = m.redirect;
        if (m.cacheMode != ipc::CacheMode::Normal) request.cacheMode = m.cacheMode;
        break;
      }
    }
    Fetch& fetch = *fetches_.emplace(m.fetch, std::make_unique<Fetch>(*this, m)).first->second;
    ++running_;
    fetch.start(std::move(request));
  }
}

void Client::fetchEnded(ipc::FetchId id, const std::string& error, uint64_t forbiddenBy) {
  channel_.send(ipc::ResponseEnd{id, error, forbiddenBy});
  on(ipc::CancelFetch{id});  // what remains to be done is the same
}

void Client::prepareFrame(const ipc::StartFetch& m, LoadRequest& request) {
  FrameTerms terms{.site = find(0)->url.site(), .parent = find(m.parent)->url, .ancestors = {}};
  for (ipc::DocumentId id = m.parent;; id = find(id)->parent) {
    const Document& d = *find(id);
    // One without an origin is like none that a policy could name.
    terms.ancestors.push_back(d.isOpaque ? *url::Url::parse("about:blank") : d.url);
    if (id == 0) break;
  }
  request.kind = LoadKind::Frame;
  request.mode = ipc::RequestMode::NoCors;
  request.credentials = ipc::Credentials::Include;
  request.policies = find(m.parent)->policies;
  request.frame = std::make_shared<const FrameTerms>(std::move(terms));
}

bool Client::takeNumber(ipc::DocumentId id) {
  if (id <= lastDocument_ || documents_.size() >= kMaxDocuments) return false;
  lastDocument_ = id;
  return true;
}

void Client::on(ipc::AddDocument m) {
  const Document* creator = find(m.creator);
  if (!creator || !find(m.parent)) return misbehave("a document made by none");
  if (!takeNumber(m.document)) return misbehave("a document id out of order");
  Document d = *creator;
  d.parent = m.parent;
  d.isOpaque |= m.isOpaque;
  documents_.emplace(m.document, std::move(d));
}

void Client::on(ipc::RemoveDocument m) {
  // It may never have come.
  if (m.document == 0 || m.document > lastDocument_) return misbehave("the end of a document that never was");
  if (!documents_.contains(m.document)) return;
  for (const auto& [id, d] : documents_) {
    if (d.parent == m.document && id != 0) return misbehave("the end of a document that still has frames");
  }
  std::vector<ipc::FetchId> ended;
  for (const ipc::StartFetch& w : waiting_) {
    if (w.document != m.document && w.parent != m.document && !(w.kind == ipc::FetchKind::Document && w.frame == m.document)) continue;
    ended.push_back(w.fetch);
    // Nobody would tell the frame otherwise.
    if (w.kind == ipc::FetchKind::Document && w.parent != m.document && w.frame != m.document) {
      channel_.send(ipc::ResponseEnd{w.fetch, "the page that wanted it is gone"});
    }
  }
  for (const auto& [id, f] : fetches_) {
    if (f->isRunning() && f->belongsTo(m.document)) ended.push_back(id);
  }
  // First, as others that were waiting may start then.
  documents_.erase(m.document);
  std::erase_if(waiting_, [&](const ipc::StartFetch& w) { return std::find(ended.begin(), ended.end(), w.fetch) != ended.end(); });
  for (const ipc::FetchId id : ended) {
    if (const auto it = fetches_.find(id); it != fetches_.end()) it->second->abandon();
    on(ipc::CancelFetch{id});
  }
}

void Client::on(ipc::AddPolicy m) {
  Document* const d = find(m.document);
  if (!d) return misbehave("a policy for a document that is not there");
  auto policies = d->policies ? std::make_shared<csp::Policies>(*d->policies) : std::make_shared<csp::Policies>();
  policies->addMeta(m.text);
  d->policies = std::move(policies);
}

void Client::on(ipc::CancelFetch m) {
  if (documents_.empty() || m.fetch > lastId_) return misbehave("a cancelled fetch that never was");
  std::erase_if(waiting_, [&](const ipc::StartFetch& w) { return w.fetch == m.fetch; });
  const auto it = fetches_.find(m.fetch);
  if (it == fetches_.end() || !it->second->isStarted()) return;
  it->second->stop();
  if (it->second->isSettled()) fetches_.erase(it);
  --running_;
  startWaiting();
}

void Client::on(ipc::DataUsed m) {
  const auto it = fetches_.find(m.fetch);
  if (it == fetches_.end()) {
    if (m.bytes > 0 || documents_.empty() || m.fetch > lastId_) misbehave("use of data it does not have");
    return;
  }
  if (!it->second->dataUsed(m.bytes)) return misbehave("use of data it does not have");
  if (it->second->isSettled()) fetches_.erase(it);
}

std::optional<url::Url> Client::ownUrl(const std::string& text, ipc::DocumentId document) {
  const Document* d = find(document);
  auto url = d && !d->isOpaque && text.size() <= kMaxUrlLength ? url::Url::parse(text) : std::nullopt;
  if (!url || url->origin() != d->url.origin()) return std::nullopt;
  return url;
}

void Client::on(ipc::GetCookies m) {
  const auto url = ownUrl(m.url, m.document);
  if (!url) return misbehave("a question about the cookies of others");
  std::string text = session_.cookies.header(*url, {.topSite = find(0)->url.site(), .isScript = true});
  // More than any server takes, and it has to fit into the message.
  if (text.size() > kMaxCookieText) text.resize(text.rfind("; ", kMaxCookieText));
  channel_.send(ipc::Cookies{std::move(text)});
}

void Client::on(ipc::SetCookie m) {
  const auto url = ownUrl(m.url, m.document);
  if (!url) return misbehave("a cookie for others");
  session_.cookies.set(*url, m.cookie, {.topSite = find(0)->url.site(), .isScript = true});
}

void Client::misbehave(std::string_view what) {
  TWB_LOG(Warning) << "a renderer sent " << what;
  channel_.close();
  const auto handler = std::move(onGone_);
  handler(true);
}

}  // namespace twb::network
