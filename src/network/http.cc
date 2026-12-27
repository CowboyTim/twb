#include "network/http.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "base/strings.h"

namespace twb::network {
namespace {

constexpr uint64_t kDiskCacheBytes = 512u << 20;
constexpr uint64_t kMemoryCacheBytes = 64u << 20;
constexpr size_t kPiece = 64 * 1024;

std::string fileIn(const std::string& directory, const char* name) {
  return directory.empty() ? "" : directory + "/" + name;
}

}  // namespace

class CachingTransport::Exchange final : public net::TransportClient,
                                         public std::enable_shared_from_this<Exchange> {
 public:
  Exchange(CachingTransport& owner, RequestId id, std::string key, net::TransportClient* client)
      : owner_(owner), id_(id), key_(std::move(key)), client_(client) {}
  ~Exchange() override {
    if (inner_) owner_.transport_.cancel(inner_);
  }

  void start(net::Request request, ipc::CacheMode mode) {
    requested_ = currentTime();
    request_ = std::move(request);
    net::Request actual = request_;
    if (request_.method == "GET") {
      mayStore_ = mode != ipc::CacheMode::NoStore;
      const CacheEntry* e =
          mode == ipc::CacheMode::Bypass || !mayStore_ ? nullptr : owner_.cache_.find(key_);
      if (e && !matchesVary(*e, request_)) e = nullptr;
      if (e && (mode == ipc::CacheMode::PreferCache ||
                (mode == ipc::CacheMode::Normal && isFresh(*e, requested_)))) {
        const net::ResponseHead head = headOf(*e);
        if (body_ = owner_.cache_.body(key_); body_) {
          owner_.cache_.touch(key_, requested_);
          head_ = head;
          return deliverLater();
        }
        e = nullptr;
      }
      if (mode == ipc::CacheMode::Validate) actual.headers.push_back({"Cache-Control", "max-age=0"});
      if (mode == ipc::CacheMode::Bypass || !mayStore_) {
        actual.headers.push_back({"Cache-Control", "no-cache"});
        actual.headers.push_back({"Pragma", "no-cache"});
      }
      if (e) validates_ = addValidators(*e, actual);
      // Another request may drop it from the cache before the answer comes.
      if (validates_) {
        old_ = *e;
        body_ = owner_.cache_.body(key_);
        if (!body_) return startWithout();
      }
    }
    inner_ = owner_.transport_.start(std::move(actual), this);
  }

  void pause() {
    paused_ = true;
    if (inner_) owner_.transport_.pause(inner_);
  }
  void resume() {
    if (!std::exchange(paused_, false)) return;
    if (inner_) owner_.transport_.resume(inner_);
    if (isLocal_) deliverLater();
  }

 private:
  void startWithout() {
    validates_ = false;
    inner_ = owner_.transport_.start(request_, this);
  }

  static net::ResponseHead headOf(const CacheEntry& e) {
    net::ResponseHead head;
    head.status = e.status;
    for (const CacheHeader& h : e.headers) head.headers.push_back({h.name, h.value});
    return head;
  }

  // ---- From the network ----

  void onSent(uint64_t bytes) override { client_->onSent(bytes); }

  void onHead(const net::ResponseHead& head) override {
    const auto self = shared_from_this();  // the client may cancel this
    const Time now = currentTime();
    if (validates_ && head.status == 304) {
      refresh(old_, head, requested_, now);
      const CacheEntry* current = owner_.cache_.find(key_);
      if (current && current->bodyId == old_.bodyId) {
        owner_.cache_.update(key_, old_);
        owner_.cache_.touch(key_, now);
      }
      net::ResponseHead merged = headOf(old_);
      // These are not stored, but are for the client.
      for (const net::Header& h : head.headers) {
        if (equalsIgnoreAsciiCase(h.name, "Set-Cookie") ||
            equalsIgnoreAsciiCase(h.name, "Strict-Transport-Security")) {
          merged.headers.push_back(h);
        }
      }
      head_ = std::move(merged);
      return deliverLater();
    }
    body_ = nullptr;
    if (request_.method == "GET") {
      stores_ = mayStore_ && isStorable(head);
      if (stores_) entry_ = makeEntry(request_, head, requested_, now);
      // The old one is out of date now, whether or not this one replaces it.
      if (!stores_ && mayStore_ && head.status < 400) owner_.cache_.remove(key_);
    } else if (request_.method != "HEAD" && request_.method != "OPTIONS" && head.status < 400) {
      owner_.cache_.remove(key_);  // the request may have changed it
    }
    client_->onHead(head);
  }

  void onData(std::span<const uint8_t> data) override {
    const auto self = shared_from_this();
    if (isLocal_) return;  // the body of a 304, which should have none
    if (stores_ && collected_.size() + data.size() > HttpCache::kMaxBody) {
      stores_ = false;
      collected_ = {};
    }
    if (stores_) collected_.insert(collected_.end(), data.begin(), data.end());
    client_->onData(data);
  }

  void onDone(net::NetError error, std::string_view detail) override {
    inner_ = 0;
    if (isLocal_) return;
    if (stores_ && error == net::NetError::Ok) {
      owner_.cache_.store(key_, std::move(entry_), std::move(collected_));
    }
    finish(error, detail);
  }

  void finish(net::NetError error, std::string_view detail) {
    const auto self = shared_from_this();
    owner_.exchanges_.erase(id_);
    client_->onDone(error, detail);
  }

  // ---- From the cache ----

  // Each step comes from the loop, as the client expects no calls from inside
  // its own.
  void deliverLater() {
    isLocal_ = true;
    if (std::exchange(scheduled_, true)) return;
    owner_.loop_.post([weak = weak_from_this()] {
      if (const auto self = weak.lock()) self->deliver();
    });
  }

  void deliver() {
    scheduled_ = false;
    // Cancelling only drops the owner's reference, which is the last but for
    // the one that the caller holds.
    const auto isCancelled = [this] { return !owner_.exchanges_.contains(id_); };
    if (isCancelled()) return;
    if (head_) {
      const net::ResponseHead head = *std::exchange(head_, std::nullopt);
      client_->onHead(head);
      if (isCancelled()) return;
    }
    if (paused_) return;
    if (sent_ < body_->size()) {
      const auto piece = std::span(*body_).subspan(sent_, std::min(kPiece, body_->size() - sent_));
      sent_ += piece.size();
      client_->onData(piece);
      if (isCancelled()) return;
    }
    if (sent_ == body_->size()) return finish(net::NetError::Ok, "");
    if (!paused_) deliverLater();
  }

  CachingTransport& owner_;
  const RequestId id_;
  const std::string key_;
  net::TransportClient* const client_;
  net::Request request_;
  net::Transport::RequestId inner_ = 0;
  Time requested_ = 0;
  bool paused_ = false;

  bool validates_ = false;
  CacheEntry old_;  // that is being validated

  bool mayStore_ = false, stores_ = false;
  CacheEntry entry_;
  std::vector<uint8_t> collected_;

  bool isLocal_ = false;  // the response comes from the cache
  bool scheduled_ = false;
  std::optional<net::ResponseHead> head_;
  HttpCache::Body body_;
  size_t sent_ = 0;
};

CachingTransport::CachingTransport(EventLoop& loop, net::Transport& transport, HttpCache& cache)
    : loop_(loop), transport_(transport), cache_(cache) {}
CachingTransport::~CachingTransport() = default;

CachingTransport::RequestId CachingTransport::start(net::Request request, const std::string& partition,
                                                    ipc::CacheMode mode, net::TransportClient* client) {
  const RequestId id = ++lastId_;
  const auto exchange = std::make_shared<Exchange>(*this, id, partition + '\n' + request.url, client);
  exchanges_.emplace(id, exchange);
  exchange->start(std::move(request), mode);
  return id;
}

void CachingTransport::cancel(RequestId id) {
  const auto it = exchanges_.find(id);
  if (it == exchanges_.end()) return;
  const auto exchange = std::move(it->second);
  exchanges_.erase(it);
}

void CachingTransport::pause(RequestId id) {
  if (const auto it = exchanges_.find(id); it != exchanges_.end()) it->second->pause();
}

void CachingTransport::resume(RequestId id) {
  if (const auto it = exchanges_.find(id); it != exchanges_.end()) it->second->resume();
}

Session::Session(EventLoop& eventLoop, net::Transport& netTransport, const Options& options)
    : loop(eventLoop),
      transport(netTransport),
      cookies(fileIn(options.dataDirectory, "cookies")),
      hsts(fileIn(options.dataDirectory, "hsts")),
      cache(options.cacheDirectory, options.cacheDirectory.empty() ? kMemoryCacheBytes : kDiskCacheBytes),
      http(eventLoop, transport, cache) {}

}  // namespace twb::network
