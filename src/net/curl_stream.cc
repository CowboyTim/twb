#include <sys/epoll.h>

#include <chrono>
#include <deque>

#include "net/curl_common.h"

namespace twb::net {
namespace {

constexpr size_t kPiece = 16 * 1024;
constexpr int kPiecesAtOnce = 16;  // then others get their turn

// curl looks up the name, connects and does TLS; the bytes after that are ours.
class CurlStream final : public Stream {
 public:
  CurlStream(EventLoop& loop, const TransportConfig& config, const std::string& origin, StreamClient* client)
      : loop_(loop), client_(client), multi_(loop, [this](const CurlMulti::Results& r) { connected(r[0].second); }), easy_(curl_easy_init()) {
    TWB_CHECK(easy_);
    CURL* const e = easy_.get();
    setopt(e, CURLOPT_URL, origin.c_str());
    setopt(e, CURLOPT_PROTOCOLS_STR, "http,https");
    setopt(e, CURLOPT_CONNECT_ONLY, 1L);
    setopt(e, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
    setopt(e, CURLOPT_FRESH_CONNECT, 1L);
    setopt(e, CURLOPT_NOSIGNAL, 1L);
    setopt(e, CURLOPT_ERRORBUFFER, error_);
    setopt(e, CURLOPT_CAINFO, config.caFile.c_str());
    setopt(e, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    setopt(e, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(config.connectTimeout.count()));
    later([this] {
      const CURLMcode rc = curl_multi_add_handle(multi_.get(), easy_.get());
      TWB_CHECK(rc == CURLM_OK) << curl_multi_strerror(rc);
      isAdded_ = true;
    });
  }

  ~CurlStream() override {
    if (socket_ != CURL_SOCKET_BAD) loop_.unwatch(socket_);
    if (isAdded_) curl_multi_remove_handle(multi_.get(), easy_.get());
  }

  void write(std::string bytes) override {
    if (bytes.empty() || isClosed_) return;
    unsent_.push_back(std::move(bytes));
    if (socket_ != CURL_SOCKET_BAD && unsent_.size() == 1) later([this] { flush(); });
  }

  void pause() override {
    isPaused_ = true;
    watch();
  }
  void resume() override {
    if (!std::exchange(isPaused_, false)) return;
    // Some may have been decrypted already, of which the socket knows nothing.
    later([this] { receive(); });
  }

 private:
  // Dropped if this is gone by then.
  void later(EventLoop::Task task) {
    loop_.post([alive = std::weak_ptr<int>(alive_), task = std::move(task)] {
      if (!alive.expired()) task();
    });
  }

  void connected(CURLcode code) {
    if (code != CURLE_OK) return close(mapError(code), error_[0] ? error_ : curl_easy_strerror(code));
    curl_easy_getinfo(easy_.get(), CURLINFO_ACTIVESOCKET, &socket_);
    if (socket_ == CURL_SOCKET_BAD) return close(NetError::ConnectionFailed, "the connection is gone");
    // Not from inside of curl, which may still have something to do with the socket.
    later([this] {
      const std::weak_ptr<int> alive = alive_;
      client_->onConnected();
      if (alive.expired() || isClosed_) return;
      flush();
      if (!alive.expired()) receive();
    });
  }

  void watch() {
    if (socket_ == CURL_SOCKET_BAD || isClosed_) return;
    const uint32_t events = (isPaused_ ? 0u : uint32_t{EPOLLIN}) | (unsent_.empty() ? 0u : uint32_t{EPOLLOUT});
    if (events == 0) return loop_.unwatch(socket_);
    loop_.watch(socket_, events, [this](uint32_t got) {
      const std::weak_ptr<int> alive = alive_;
      if (got & (EPOLLOUT | EPOLLERR | EPOLLHUP)) flush();
      if (!alive.expired() && (got & (EPOLLIN | EPOLLERR | EPOLLHUP))) receive();
    });
  }

  void flush() {
    if (socket_ == CURL_SOCKET_BAD || isClosed_) return;
    size_t written = 0;
    while (!unsent_.empty()) {
      // What was refused has to be offered again from the same place.
      const std::string& s = unsent_.front();
      size_t n = 0;
      const CURLcode rc = curl_easy_send(easy_.get(), s.data() + sentOfFirst_, s.size() - sentOfFirst_, &n);
      if (rc == CURLE_AGAIN) break;
      if (rc != CURLE_OK) return close(mapError(rc), curl_easy_strerror(rc));
      written += n;
      sentOfFirst_ += n;
      if (sentOfFirst_ == s.size()) {
        unsent_.pop_front();
        sentOfFirst_ = 0;
      }
    }
    watch();
    if (written > 0) client_->onWritten(written);
  }

  void receive() {
    const std::weak_ptr<int> alive = alive_;
    for (int i = 0; i < kPiecesAtOnce; ++i) {
      if (isPaused_ || isClosed_ || socket_ == CURL_SOCKET_BAD) return;
      uint8_t bytes[kPiece];
      size_t n = 0;
      const CURLcode rc = curl_easy_recv(easy_.get(), bytes, sizeof bytes, &n);
      if (rc == CURLE_AGAIN) return watch();
      if (rc != CURLE_OK) return close(mapError(rc), curl_easy_strerror(rc));
      if (n == 0) return close(NetError::Ok, "");
      client_->onBytes({bytes, n});
      if (alive.expired()) return;
    }
    later([this] { receive(); });
  }

  void close(NetError error, std::string_view detail) {
    if (std::exchange(isClosed_, true)) return;
    if (socket_ != CURL_SOCKET_BAD) loop_.unwatch(std::exchange(socket_, CURL_SOCKET_BAD));
    // curl may be further up the stack.
    later([this, error, text = std::string(detail)] { client_->onClosed(error, text); });
  }

  EventLoop& loop_;
  StreamClient* const client_;
  CurlMulti multi_;
  CurlPtr<CURL> easy_;
  char error_[CURL_ERROR_SIZE] = {};
  bool isAdded_ = false, isPaused_ = false, isClosed_ = false;
  curl_socket_t socket_ = CURL_SOCKET_BAD;  // once connected
  std::deque<std::string> unsent_;
  size_t sentOfFirst_ = 0;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace

std::unique_ptr<Stream> connectWithCurl(EventLoop& loop, const TransportConfig& config, const std::string& origin, StreamClient* client) {
  return std::make_unique<CurlStream>(loop, config, origin, client);
}

}  // namespace twb::net
