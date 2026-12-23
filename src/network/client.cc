#include "network/client.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "base/log.h"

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

}  // namespace

class Client::Fetch final : public Loader::Delegate {
 public:
  Fetch(Client& client, ipc::FetchId id) : client_(client), id_(id) {}

  void start(LoadKind kind, url::Url url) {
    loader_ = std::make_unique<Loader>(
        client_.session_, LoadRequest{kind, std::move(url), client_.page_, client_.cacheMode_}, this);
  }
  void adopt(std::unique_ptr<Loader> navigation) {
    loader_ = std::move(navigation);
    onResponse(loader_->response());
    loader_->release(this);
  }

  bool isRunning() const { return loader_ != nullptr; }
  bool isSettled() const { return !loader_ && outstanding_ == 0; }
  void stop() {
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
    client_.channel_.send(ipc::ResponseStart{id_, r.url, r.status, r.mimeType, r.charset});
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
    client_.fetchEnded(id_, error);  // destroys this
  }

  Client& client_;
  const ipc::FetchId id_;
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

Client::~Client() = default;

void Client::deliver(std::unique_ptr<Loader> navigation) {
  TWB_CHECK(!page_);
  page_ = navigation->url();
  // Asking again about a page says nothing about its images, which rarely change.
  if (navigation->cacheMode() != ipc::CacheMode::Validate) cacheMode_ = navigation->cacheMode();
  Fetch& fetch = *fetches_.emplace(0, std::make_unique<Fetch>(*this, 0)).first->second;
  ++running_;
  fetch.adopt(std::move(navigation));
}

void Client::on(ipc::StartFetch m) {
  if (!page_) return misbehave("a fetch before it has a page");
  if (m.fetch <= lastId_) return misbehave("a fetch id out of order");
  lastId_ = m.fetch;
  if (waiting_.size() >= kMaxWaiting) {
    return channel_.send(ipc::ResponseEnd{m.fetch, "too many requests"});
  }
  // Nothing can be shown before the stylesheets are there.
  if (m.kind == ipc::FetchKind::Stylesheet) {
    waiting_.push_front(std::move(m));
  } else {
    waiting_.push_back(std::move(m));
  }
  startWaiting();
}

void Client::startWaiting() {
  while (running_ < kMaxRunning && !waiting_.empty()) {
    const ipc::StartFetch m = std::move(waiting_.front());
    waiting_.pop_front();
    auto url = m.url.size() <= kMaxUrlLength ? url::Url::parse(m.url) : std::nullopt;
    if (!url || !url->isHttp() || url->href().size() > kMaxUrlLength) {
      channel_.send(ipc::ResponseEnd{m.fetch, "invalid URL"});
      continue;
    }
    Fetch& fetch = *fetches_.emplace(m.fetch, std::make_unique<Fetch>(*this, m.fetch)).first->second;
    ++running_;
    fetch.start(m.kind == ipc::FetchKind::Image ? LoadKind::Image : LoadKind::Stylesheet,
                std::move(*url));
  }
}

void Client::fetchEnded(ipc::FetchId id, const std::string& error) {
  channel_.send(ipc::ResponseEnd{id, error});
  on(ipc::CancelFetch{id});  // what remains to be done is the same
}

void Client::on(ipc::CancelFetch m) {
  if (!page_ || m.fetch > lastId_) return misbehave("a cancelled fetch that never was");
  std::erase_if(waiting_, [&](const ipc::StartFetch& w) { return w.fetch == m.fetch; });
  const auto it = fetches_.find(m.fetch);
  if (it == fetches_.end() || !it->second->isRunning()) return;
  it->second->stop();
  if (it->second->isSettled()) fetches_.erase(it);
  --running_;
  startWaiting();
}

void Client::on(ipc::DataUsed m) {
  const auto it = fetches_.find(m.fetch);
  if (it == fetches_.end()) {
    if (m.bytes > 0 || !page_ || m.fetch > lastId_) misbehave("use of data it does not have");
    return;
  }
  if (!it->second->dataUsed(m.bytes)) return misbehave("use of data it does not have");
  if (it->second->isSettled()) fetches_.erase(it);
}

void Client::misbehave(std::string_view what) {
  TWB_LOG(Warning) << "a renderer sent " << what;
  channel_.close();
  const auto handler = std::move(onGone_);
  handler(true);
}

}  // namespace twb::network
