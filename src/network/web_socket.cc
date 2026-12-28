#include "network/web_socket.h"

#include <sys/random.h>

#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "base/user_agent.h"

namespace twb::network {
namespace {

using namespace std::chrono_literals;

constexpr auto kAnswerLimit = 60s;  // for connecting and the first answer
constexpr auto kCloseLimit = 5s;    // for the server to agree with the end
constexpr auto kHangUpLimit = 1s;   // and then to end the connection
constexpr size_t kMaxHead = 64 * 1024;
constexpr size_t kMaxWaiting = 256u << 20;  // of what the server does not take

template <size_t n>
std::array<uint8_t, n> randomBytes() {
  std::array<uint8_t, n> out;
  TWB_CHECK(::getrandom(out.data(), n, 0) == static_cast<ssize_t>(n));
  return out;
}

std::span<const uint8_t> bytesOf(std::string_view s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }

// "%41b" is "Ab".
std::string unescaped(std::string_view s) {
  std::string out;
  const auto digit = [](char c) { return isAsciiDigit(c) ? c - '0' : asciiLower(c) >= 'a' && asciiLower(c) <= 'f' ? asciiLower(c) - 'a' + 10 : -1; };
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

url::Url withHttp(const url::Url& url) {
  auto out = url::Url::parse((url.scheme() == "wss" ? "https" : "http") + url.href(false).substr(url.scheme().size()));
  TWB_CHECK(out && (url.scheme() == "ws" || url.scheme() == "wss")) << url.href();
  return std::move(*out);
}

}  // namespace

WebSocket::WebSocket(Session& session, SocketRequest request, Delegate* delegate)
    : session_(session), url_(withHttp(request.url)), request_(std::move(request)), delegate_(delegate) {
  if (url_.scheme() == "http" && session_.hsts.mustUpgrade(url_)) {
    url_ = *url::Url::parse("https" + url_.href(false).substr(4));
  }
  if (request_.page.scheme() == "https" && !isTrustworthy(url_)) {
    failLater("a secure page cannot use an insecure connection");
  } else if (url::isBlockedPort(url_)) {
    failLater("this port is for something else");
  } else {
    setTimer(kAnswerLimit);
    stream_ = session_.transport.connect(url_.origin(), this);
  }
}

WebSocket::~WebSocket() { session_.loop.cancelTimer(timer_); }

void WebSocket::failLater(const char* why) {
  session_.loop.post([this, why, alive = std::weak_ptr<int>(alive_)] {
    if (!alive.expired()) end(kAbnormalClosure, "", false, why);
  });
}

void WebSocket::setTimer(std::chrono::milliseconds limit) {
  session_.loop.cancelTimer(timer_);
  timer_ = session_.loop.addTimer(limit, [this] {
    timer_ = 0;
    if (closed_) return end(closed_->first, closed_->second, true, "");
    end(kAbnormalClosure, "", false, "the server does not answer");
  });
}

CookieContext WebSocket::cookieContext() const {
  return {.topSite = request_.topSite, .isCrossSite = request_.isOpaque || url_.site() != request_.page.site()};
}

// ---- The start ----

void WebSocket::onConnected() {
  phase_ = Phase::Handshake;
  const auto random = randomBytes<16>();
  key_ = encodeBase64({reinterpret_cast<const char*>(random.data()), random.size()});
  const std::string origin = url_.origin();
  std::string target = url_.path() + (url_.query() ? "?" + *url_.query() : "");
  std::string text = "GET " + target + " HTTP/1.1\r\n";
  const auto add = [&](std::string_view name, std::string_view value) {
    TWB_CHECK(value.find_first_of(std::string_view("\r\n\0", 3)) == std::string_view::npos);
    text.append(name).append(": ").append(value).append("\r\n");
  };
  add("Host", std::string_view(origin).substr(origin.find("://") + 3));
  add("User-Agent", kUserAgent);
  add("Accept", "*/*");
  add("Sec-WebSocket-Version", "13");
  add("Origin", request_.isOpaque ? "null" : request_.page.origin());
  std::string protocols;
  for (const std::string& p : request_.protocols) protocols += (protocols.empty() ? "" : ", ") + p;
  if (!protocols.empty()) add("Sec-WebSocket-Protocol", protocols);
  add("Sec-WebSocket-Key", key_);
  add("Connection", "keep-alive, Upgrade");
  if (!url_.username().empty() || !url_.password().empty()) add("Authorization", "Basic " + encodeBase64(unescaped(url_.username()) + ":" + unescaped(url_.password())));
  if (const std::string cookies = session_.cookies.header(url_, cookieContext()); !cookies.empty()) add("Cookie", cookies);
  if (isTrustworthy(url_)) {
    add("Sec-Fetch-Dest", "empty");
    add("Sec-Fetch-Mode", "websocket");
    add("Sec-Fetch-Site", !request_.isOpaque && url_.origin() == request_.page.origin() ? "same-origin" : cookieContext().isCrossSite ? "cross-site" : "same-site");
  }
  add("Pragma", "no-cache");
  add("Cache-Control", "no-cache");
  add("Upgrade", "websocket");
  text += "\r\n";
  unsent_.push_back({.bytes = text.size(), .payload = 0, .isPong = false});
  waiting_ += text.size();
  stream_->write(std::move(text));
}

void WebSocket::takeHead(std::string_view text) {
  const auto head = parseHead(text);
  if (!head) return end(kAbnormalClosure, "", false, "the server does not speak HTTP");
  for (const net::Header& h : head->headers) {
    if (equalsIgnoreAsciiCase(h.name, "Set-Cookie")) session_.cookies.set(url_, h.value, cookieContext());
  }
  if (const std::string* sts = head->find("Strict-Transport-Security")) session_.hsts.update(url_, *sts);
  const Handshake result = checkHandshake(*head, key_, request_.protocols);
  if (!result.isAccepted) return end(kAbnormalClosure, "", false, result.problem);
  phase_ = Phase::Open;
  session_.loop.cancelTimer(std::exchange(timer_, 0));
  delegate_->onOpen(result.protocol);
}

void WebSocket::onBytes(std::span<const uint8_t> bytes) {
  if (phase_ != Phase::Handshake) return read(bytes);
  const size_t seen = head_.size() < 3 ? 0 : head_.size() - 3;
  const size_t before = head_.size();
  head_.append(bytes.begin(), bytes.end());
  const size_t end = head_.find("\r\n\r\n", seen);
  if (end == std::string::npos) {
    if (head_.size() > kMaxHead) this->end(kAbnormalClosure, "", false, "the answer of the server is too long");
    return;
  }
  const std::string head = std::exchange(head_, "").substr(0, end + 4);
  takeHead(head);
  // The first messages may have come along.
  if (phase_ == Phase::Open) read(bytes.subspan(end + 4 - before));
}

// ---- Messages ----

void WebSocket::read(std::span<const uint8_t> bytes) {
  if (closed_ || frames_.problem() != 0 || frames_.read(bytes)) return;
  sendClose(frames_.problem(), "");
  end(kAbnormalClosure, "", false, "the server does not keep to the protocol");
}

void WebSocket::onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) {
  if (phase_ == Phase::Open) delegate_->onMessage(isText, isLast, piece);
}

void WebSocket::onPing(std::span<const uint8_t> payload) {
  // One that sends them without reading the answers gets no more of these. The limit counts the pongs that wait only: a large
  // message of the page must not make the server's pings go unanswered.
  if (!hasSentClose_ && waitingPongs_ < kMaxHead) write(Opcode::Pong, payload);
}

void WebSocket::onClose(uint16_t code, std::string reason) {
  sendClose(code, "");
  phase_ = Phase::Closing;
  closed_ = {code, std::move(reason)};
  // It is the server that hangs up.
  setTimer(kHangUpLimit);
}

void WebSocket::write(Opcode opcode, std::span<const uint8_t> payload) {
  std::string bytes = frame(opcode, true, payload, randomBytes<4>());
  const bool isPong = opcode == Opcode::Pong;
  unsent_.push_back({.bytes = bytes.size(), .payload = static_cast<uint8_t>(opcode) & 8 ? 0 : payload.size(), .isPong = isPong});
  waiting_ += bytes.size();
  if (isPong) waitingPongs_ += bytes.size();
  stream_->write(std::move(bytes));
}

void WebSocket::send(bool isText, std::span<const uint8_t> message) {
  if (phase_ != Phase::Open || hasSentClose_) return;
  if (waiting_ + message.size() > kMaxWaiting) return end(kAbnormalClosure, "", false, "too much is waiting to be sent");
  write(isText ? Opcode::Text : Opcode::Binary, message);
}

void WebSocket::sendClose(uint16_t code, const std::string& reason) {
  if (std::exchange(hasSentClose_, true)) return;
  std::string payload;
  if (code != kNoStatus) {
    payload = {static_cast<char>(code >> 8), static_cast<char>(code & 255)};
    payload += reason;
  }
  write(Opcode::Close, bytesOf(payload));
}

void WebSocket::close(uint16_t code, const std::string& reason) {
  if (phase_ == Phase::Done || phase_ == Phase::Closing) return;
  if (phase_ != Phase::Open) return failLater("it was closed before it was open");
  sendClose(code, reason);
  phase_ = Phase::Closing;
  // Its answer has to be read, whatever comes before it.
  stream_->resume();
  setTimer(kCloseLimit);
}

void WebSocket::pause() {
  if (stream_ && phase_ == Phase::Open) stream_->pause();
}
void WebSocket::resume() {
  if (stream_) stream_->resume();
}

void WebSocket::onWritten(size_t bytes) {
  size_t payload = 0;
  waiting_ -= std::min(waiting_, bytes);
  while (bytes > 0 && !unsent_.empty()) {
    Written& first = unsent_.front();
    const size_t n = std::min(bytes, first.bytes);
    bytes -= n;
    first.bytes -= n;
    if (first.isPong) waitingPongs_ -= std::min(waitingPongs_, n);
    // The payload is at the end of the frame.
    const size_t sent = first.payload - std::min(first.payload, first.bytes);
    first.payload -= sent;
    payload += sent;
    if (first.bytes == 0) unsent_.pop_front();
  }
  if (payload > 0 && phase_ != Phase::Done) delegate_->onSent(payload);
}

// ---- The end ----

void WebSocket::onClosed(net::NetError error, std::string_view detail) {
  // Many servers hang up without a proper end of the encryption.
  if (closed_) return end(closed_->first, closed_->second, true, "");
  std::string why = error == net::NetError::Ok ? "the server has hung up" : net::toString(error);
  if (!detail.empty()) why += ": " + std::string(detail);
  end(kAbnormalClosure, "", false, why);
}

void WebSocket::end(uint16_t code, const std::string& reason, bool isClean, const std::string& problem) {
  if (std::exchange(phase_, Phase::Done) == Phase::Done) return;
  session_.loop.cancelTimer(std::exchange(timer_, 0));
  // Later, as callers may go on for a moment.
  session_.loop.post([this, code, reason, isClean, problem, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired()) return;
    stream_.reset();
    delegate_->onClosed(code, reason, isClean, problem);
  });
}

}  // namespace twb::network
