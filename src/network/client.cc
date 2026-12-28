#include "network/client.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "base/log.h"
#include "base/strings.h"
#include "csp/sandbox.h"
#include "network/web_socket.h"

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
constexpr size_t kMaxSkippedDocuments = 10000;
constexpr size_t kMaxSockets = 255;

// Workers count as documents, too: they have an address and policies of their own.
bool makesDocument(const ipc::StartFetch& m) { return m.kind == ipc::FetchKind::Document || m.kind == ipc::FetchKind::Worker; }

}  // namespace

class Client::Fetch final : public Loader::Delegate {
 public:
  Fetch(Client& client, const ipc::StartFetch& m) : client_(client), id_(m.fetch), document_(m.document) {
    if (makesDocument(m)) frame_ = {m.frame, m.parent, m.isOpaque};
    mayDownload_ = m.mayDownload;
    isKeptAlive_ = m.isKeptAlive && m.kind == ipc::FetchKind::Fetch;
  }
  // A document outlives the one with the link that led to it.
  bool belongsTo(ipc::DocumentId d) const { return frame_ ? frame_->id == d || frame_->parent == d : document_ == d; }

  void start(LoadRequest request) {
    answer_ = request.answer;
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
  // The answer of a service worker that this fetch has, if any.
  AnswerFeed* answer() const { return answer_.get(); }
  // Whether it counts for the running fetches, which are limited.
  bool isCounted() const { return isCounted_; }
  void setCounted() { isCounted_ = true; }
  bool isStarted() const { return isStarted_; }  // and not stopped
  bool isSettled() const { return !loader_ && outstanding_ == 0; }
  void stop() {
    isStarted_ = false;
    isCounted_ = false;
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
  void onSent(uint64_t bytes) override { client_.channel_.send(ipc::FetchProgress{id_, bytes}); }
  void onResponse(const Response& r) override {
    if (r.isDownload && frame_) {
      if (mayDownload_) {
        // The answer's pieces still come from the page, for the download, if they are not all there yet.
        if (answer_ && !answer_->isEnded()) client_.handedOff_.emplace(id_, answer_);
        client_.onDownload_(std::move(loader_));
      } else {
        TWB_LOG(Info) << r.url << ": the sandbox of the frame forbids downloads";
        // It is the one that calls this.
        client_.session_.loop.post([loader = std::shared_ptr<Loader>(std::move(loader_))] {});
      }
      // The frame stays as it is.
      client_.channel_.send(ipc::ResponseStart{.fetch = id_, .url = r.url, .status = 204});
      return client_.fetchEnded(id_, "", 0);  // destroys this
    }
    if (frame_) client_.documents_[frame_->id] = documentFrom(loader_->url(), r.headers, frame_->parent, frame_->isOpaque);
    ipc::ResponseStart m{.fetch = id_,
                         .url = r.url,
                         .status = r.status,
                         .mimeType = r.mimeType,
                         .charset = r.charset,
                         .statusText = r.statusText,
                         .isRedirected = r.isRedirected,
                         .isOpaque = r.isOpaque,
                         .isCors = r.isCors,
                         .isDefault = r.isDefault,
                         .location = r.location};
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
  std::optional<Frame> frame_;  // for a document or worker
  bool isKeptAlive_ = false, isStarted_ = true, mayDownload_ = true, isCounted_ = false;
  std::shared_ptr<AnswerFeed> answer_;  // of a service worker, if this fetch has one
  std::unique_ptr<Loader> loader_;  // null once it has ended
  size_t outstanding_ = 0;
  std::deque<size_t> messages_;  // the unacknowledged part of each
  std::vector<uint8_t> pending_;  // not sent yet
  bool paused_ = false;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

class Client::Socket final : public WebSocket::Delegate {
 public:
  Socket(Client& client, ipc::SocketId id, SocketRequest request, ipc::DocumentId d)
      : document(d), client_(client), id_(id), socket_(std::make_unique<WebSocket>(client.session_, std::move(request), this)) {}

  WebSocket* get() const { return socket_.get(); }
  void stop() { socket_ = nullptr; }
  bool isSettled() const { return !socket_ && outstanding_ == 0; }

  // Returns false if the renderer claims to have used more than it got.
  bool dataUsed(size_t bytes) {
    if (bytes >= outstanding_ || messages_ == 0) return false;
    outstanding_ -= bytes + 1;
    --messages_;
    if (isPaused_ && socket_ && outstanding_ < kMaxOutstandingBytes / 2 && messages_ < kMaxOutstandingMessages / 2) {
      isPaused_ = false;
      socket_->resume();
    }
    return true;
  }

  const ipc::DocumentId document;

 private:
  void onOpen(const std::string& protocol) override { client_.channel_.send(ipc::SocketOpened{id_, protocol}); }
  void onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) override {
    do {
      const auto chunk = piece.first(std::min(piece.size(), kMaxChunk));
      piece = piece.subspan(chunk.size());
      outstanding_ += chunk.size() + 1;  // so that empty ones count too
      ++messages_;
      client_.channel_.send(ipc::SocketData{id_, isText, isLast && piece.empty(), {chunk.begin(), chunk.end()}});
    } while (!piece.empty());
    if (!isPaused_ && (outstanding_ > kMaxOutstandingBytes || messages_ > kMaxOutstandingMessages)) {
      isPaused_ = true;
      socket_->pause();
    }
  }
  void onSent(size_t bytes) override { client_.channel_.send(ipc::SocketSent{id_, bytes}); }
  void onClosed(uint16_t code, const std::string& reason, bool isClean, const std::string& problem) override {
    client_.channel_.send(ipc::SocketClosed{id_, code, reason, isClean, problem});
    stop();
    if (isSettled()) client_.sockets_.erase(id_);  // destroys this
  }

  Client& client_;
  const ipc::SocketId id_;
  std::unique_ptr<WebSocket> socket_;  // null once it is closed
  size_t outstanding_ = 0, messages_ = 0;
  bool isPaused_ = false;
};

Client::Client(Session& session, UniqueFd channel, std::optional<url::Url> page, bool isOpaque, GoneHandler onGone,
               DownloadHandler onDownload)
    : session_(session),
      onGone_(std::move(onGone)),
      onDownload_(std::move(onDownload)),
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
          }) {
  if (page) documents_.emplace(0, Document{.url = *page, .parent = 0, .isOpaque = isOpaque, .policies = nullptr});
}

Client::~Client() {
  alive_.reset();
  for (const auto& [id, f] : fetches_) f->abandon();
  // A download that waits for the rest of its answer ends with an error, as the rest will not come.
  for (const auto& [id, feed] : handedOff_) feed->end(false);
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
  fetch.setCounted();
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
  if (m.kind == ipc::FetchKind::Worker) m.parent = m.document;
  if (makesDocument(m) && !takeNumber(m.frame)) return misbehave("a document id out of order");
  if (m.answer.size() > 1) return misbehave("several answers");
  if (!m.answer.empty()) {
    // Reports are never asked, so nothing answers them.
    if (m.kind == ipc::FetchKind::Report) return misbehave("an answer to a report");
    auto answer = readAnswer(m.answer[0]);
    if (!answer) return misbehave("an answer that is none");
    // An answer needs no connection, so it does not wait.
    return startFetch(std::move(m), std::move(answer));
  }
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
    startFetch(std::move(m), std::nullopt);
  }
}

void Client::startFetch(ipc::StartFetch m, std::optional<ipc::ServiceResponseHead> answer) {
  auto url = m.url.size() <= kMaxUrlLength ? url::Url::parse(m.url) : std::nullopt;
  if (!url || !url->isHttp() || url->href().size() > kMaxUrlLength) {
    return channel_.send(ipc::ResponseEnd{m.fetch, "invalid URL"});
  }
  // What has an answer is not kept alive: its body comes from the page, which is gone then.
  const bool hasAnswer = answer.has_value();
  m.isKeptAlive = m.isKeptAlive && !hasAnswer;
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
    case ipc::FetchKind::Script:
      request.kind = LoadKind::Script;
      if (m.cacheMode != ipc::CacheMode::Normal) request.cacheMode = m.cacheMode;
      break;
    case ipc::FetchKind::Module: request.kind = LoadKind::Module; break;
    case ipc::FetchKind::Worker:
      request.kind = LoadKind::Worker;
      request.mode = ipc::RequestMode::SameOrigin;
      break;
    case ipc::FetchKind::Document:
      prepareFrame(m, request);
      // A body is taken with an answer too: a redirect that is followed sends it again.
      if (!m.body.empty()) {
        auto body = m.body[0].take();
        if (!body) return channel_.send(ipc::ResponseEnd{m.fetch, "what is to be sent cannot be read"});
        request.method = "POST";
        request.body = std::move(*body);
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
        auto body = m.body[0].take();
        if (!body) return channel_.send(ipc::ResponseEnd{m.fetch, "what is to be sent cannot be read"});
        request.body = std::move(*body);
      }
      request.wantsProgress = m.wantsProgress;
      request.redirect = m.redirect;
      request.wantsOpaque = m.wantsOpaque && m.mode == ipc::RequestMode::NoCors;
      if (m.cacheMode != ipc::CacheMode::Normal) request.cacheMode = m.cacheMode;
      break;
    }
  }
  if (hasAnswer) {
    request.answerHead = std::move(answer);
    // The acknowledgement goes to the page of this client, which may be gone when the body is taken.
    request.answer = std::make_shared<AnswerFeed>([alive = std::weak_ptr<int>(alive_), this, id = m.fetch] {
      if (!alive.expired()) channel_.send(ipc::AnswerUsed{id});
    });
  }
  Fetch& fetch = *fetches_.emplace(m.fetch, std::make_unique<Fetch>(*this, m)).first->second;
  if (!hasAnswer) {
    fetch.setCounted();
    ++running_;
  }
  fetch.start(std::move(request));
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

// A page holds back some requests, so a number may come after a higher one. Each number comes once.
bool Client::takeNumber(ipc::DocumentId id) {
  if (id == 0 || documents_.size() >= kMaxDocuments) return false;
  if (id <= lastDocument_) return skippedDocuments_.erase(id) == 1;
  ipc::DocumentId first = lastDocument_ + 1;
  if (id - first > kMaxSkippedDocuments) first = id - kMaxSkippedDocuments;
  for (ipc::DocumentId skipped = first; skipped < id; ++skipped) skippedDocuments_.insert(skipped);
  // Beyond the limit the lowest are given up, which counts as used.
  while (skippedDocuments_.size() > kMaxSkippedDocuments) skippedDocuments_.erase(skippedDocuments_.begin());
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
  // A number that was skipped is used up now, and no document has it.
  if (skippedDocuments_.erase(m.document) == 1) return;
  if (!documents_.contains(m.document)) return;
  for (const auto& [id, d] : documents_) {
    if (d.parent == m.document && id != 0) return misbehave("the end of a document that still has frames");
  }
  std::erase_if(sockets_, [&](const auto& s) { return s.second->document == m.document; });
  std::vector<ipc::FetchId> ended;
  for (const ipc::StartFetch& w : waiting_) {
    if (w.document != m.document && w.parent != m.document && !(makesDocument(w) && w.frame == m.document)) continue;
    ended.push_back(w.fetch);
    // Nobody would tell the frame otherwise.
    if (makesDocument(w) && w.parent != m.document && w.frame != m.document) {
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
  const bool wasCounted = it->second->isCounted();
  it->second->stop();
  if (it->second->isSettled()) fetches_.erase(it);
  if (wasCounted) --running_;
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

// ---- Answers of service workers ----

void Client::on(ipc::AnswerData m) {
  if (m.fetch == 0) return misbehave("answer data for the page");
  if (const auto it = fetches_.find(m.fetch); it != fetches_.end()) {
    if (!it->second->answer()) return misbehave("answer data for a fetch without an answer");
    return addAnswerPiece(*it->second->answer(), std::move(m));
  }
  if (const auto it = handedOff_.find(m.fetch); it != handedOff_.end()) return addAnswerPiece(*it->second, std::move(m));
  if (m.fetch > lastId_) return misbehave("answer data for a fetch that never was");
  // The fetch has ended or was cancelled, and nothing waits for the piece.
  channel_.send(ipc::AnswerUsed{m.fetch});
}

void Client::addAnswerPiece(AnswerFeed& feed, ipc::AnswerData m) {
  if (feed.isEnded()) return misbehave("answer data after its end");
  if (feed.pending() >= ipc::kServiceFetchWindow) return misbehave("more answer data than the window allows");
  const auto data = m.data.take(ipc::kMaxServiceFetchPiece);
  if (!data) return misbehave("an answer piece that is too long");
  const auto* bytes = reinterpret_cast<const uint8_t*>(data->data());
  feed.push(std::vector<uint8_t>(bytes, bytes + data->size()));
}

void Client::on(ipc::AnswerEnd m) {
  if (m.fetch == 0) return misbehave("the end of the answer to the page");
  if (const auto it = fetches_.find(m.fetch); it != fetches_.end()) {
    AnswerFeed* feed = it->second->answer();
    if (!feed) return misbehave("the end of an answer for a fetch without one");
    if (feed->isEnded()) return misbehave("the end of an answer twice");
    return feed->end(m.isOk);
  }
  if (const auto it = handedOff_.find(m.fetch); it != handedOff_.end()) {
    if (it->second->isEnded()) return misbehave("the end of an answer twice");
    it->second->end(m.isOk);
    return void(handedOff_.erase(m.fetch));
  }
  if (m.fetch > lastId_) return misbehave("the end of an answer that never was");
}

// ---- WebSockets ----

void Client::on(ipc::OpenSocket m) {
  const Document* const d = find(m.document);
  if (!d) return misbehave("a socket for a document that is not there");
  if (m.socket <= lastSocket_) return misbehave("a socket id out of order");
  lastSocket_ = m.socket;
  const auto refuse = [&](const char* why) { channel_.send(ipc::SocketClosed{m.socket, kAbnormalClosure, "", false, why}); };
  auto url = m.url.size() <= kMaxUrlLength ? url::Url::parse(m.url) : std::nullopt;
  if (!url || (url->scheme() != "ws" && url->scheme() != "wss")) return refuse("invalid URL");
  if (sockets_.size() >= kMaxSockets) return refuse("too many connections");
  for (const std::string& p : m.protocols) {
    if (!isHttpToken(p)) return misbehave("a protocol that is none");
  }
  sockets_.emplace(m.socket, std::make_unique<Socket>(*this, m.socket,
                                                      SocketRequest{.url = std::move(*url),
                                                                    .page = d->url,
                                                                    .isOpaque = d->isOpaque,
                                                                    .topSite = find(0)->url.site(),
                                                                    .protocols = std::move(m.protocols)},
                                                      m.document));
}

void Client::on(ipc::SendToSocket m) {
  if (m.socket == 0 || m.socket > lastSocket_) return misbehave("a message for a socket that never was");
  // It may be closed by now, which the renderer has not heard of.
  const auto it = sockets_.find(m.socket);
  if (it == sockets_.end() || !it->second->get()) return;
  const auto message = m.message.take(ipc::kMaxSocketMessage);
  if (!message) return misbehave("a message that is too long or not valid");
  it->second->get()->send(m.isText, {reinterpret_cast<const uint8_t*>(message->data()), message->size()});
}

void Client::on(ipc::CloseSocket m) {
  if (m.socket == 0 || m.socket > lastSocket_) return misbehave("the end of a socket that never was");
  if ((m.code != kNoStatus && !isCloseCode(m.code)) || m.reason.size() > 123) return misbehave("a reason that is none");
  const auto it = sockets_.find(m.socket);
  if (it != sockets_.end() && it->second->get()) it->second->get()->close(m.code, m.reason);
}

void Client::on(ipc::SocketDataUsed m) {
  const auto it = sockets_.find(m.socket);
  if (it == sockets_.end()) {
    // Those of a document that is gone have not waited for this.
    if (m.socket == 0 || m.socket > lastSocket_) misbehave("use of data it does not have");
    return;
  }
  if (!it->second->dataUsed(m.bytes)) return misbehave("use of data it does not have");
  if (it->second->isSettled()) sockets_.erase(it);
}

// ---- Cookies ----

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
