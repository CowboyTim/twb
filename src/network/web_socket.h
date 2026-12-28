#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "net/transport.h"
#include "network/http.h"
#include "network/web_socket_frames.h"
#include "url/url.h"

namespace twb::network {

struct SocketRequest {
  url::Url url;  // with ws or wss
  url::Url page;
  bool isOpaque = false;  // the page is of no origin that others could be of, too
  std::string topSite;    // of the tab
  std::vector<std::string> protocols = {};
};

// One connection for messages both ways.
class WebSocket final : private net::StreamClient, private FrameReader::Sink {
 public:
  // onOpen comes at most once, then any of the next two, then one onClosed. The
  // socket may be destroyed from inside onClosed, but not from the others.
  class Delegate {
   public:
    virtual ~Delegate() = default;
    virtual void onOpen(const std::string& protocol) = 0;
    virtual void onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) = 0;
    virtual void onSent(size_t bytes) = 0;  // so many of send()
    virtual void onClosed(uint16_t code, const std::string& reason, bool isClean, const std::string& problem) = 0;
  };

  // The delegate is never called from inside the constructor.
  WebSocket(Session& session, SocketRequest request, Delegate* delegate);
  ~WebSocket() override;
  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;

  // Has no effect unless the socket is open. Ends it if too much is waiting already.
  void send(bool isText, std::span<const uint8_t> message);
  // Without a code if that is kNoStatus. No messages come after it.
  void close(uint16_t code, const std::string& reason);

  void pause();
  void resume();

 private:
  enum class Phase { Connecting, Handshake, Open, Closing, Done };

  void onConnected() override;
  void onBytes(std::span<const uint8_t> bytes) override;
  void onWritten(size_t bytes) override;
  void onClosed(net::NetError error, std::string_view detail) override;

  void onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) override;
  void onPing(std::span<const uint8_t> payload) override;
  void onClose(uint16_t code, std::string reason) override;

  void takeHead(std::string_view head);
  void read(std::span<const uint8_t> bytes);
  void write(Opcode opcode, std::span<const uint8_t> payload);
  void sendClose(uint16_t code, const std::string& reason);
  void failLater(const char* why);
  void setTimer(std::chrono::milliseconds limit);
  // Ends it, and tells so.
  void end(uint16_t code, const std::string& reason, bool isClean, const std::string& problem);
  CookieContext cookieContext() const;

  Session& session_;
  url::Url url_;  // with http or https
  const SocketRequest request_;
  Delegate* delegate_;
  Phase phase_ = Phase::Connecting;
  std::string key_;
  std::string head_;  // of the answer, until it is whole
  FrameReader frames_{*this};
  bool hasSentClose_ = false;
  std::optional<std::pair<uint16_t, std::string>> closed_;  // by the server
  // What was given to the stream and not written yet: all of a frame, the payload in it, and whether it is a pong.
  struct Written {
    size_t bytes, payload;
    bool isPong;
  };
  std::deque<Written> unsent_;
  size_t waiting_ = 0;      // bytes of all of them, the page's messages included
  size_t waitingPongs_ = 0;  // bytes of the pongs among them: the only ones that onPing() limits
  EventLoop::TimerId timer_ = 0;
  std::unique_ptr<net::Stream> stream_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::network
