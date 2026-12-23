#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "base/event_loop.h"
#include "base/unique_fd.h"
#include "ipc/serialize.h"

namespace twb::ipc {

// Longest encoded message. Larger data goes in a SharedBlob.
inline constexpr size_t kMaxMessageSize = 64 * 1024;
inline constexpr size_t kMaxMessageFds = 8;

std::pair<UniqueFd, UniqueFd> createSocketPair();

// Message boundaries, descriptor passing and queueing over a SOCK_SEQPACKET
// socket. Use Channel below, which adds types.
class RawChannel {
 public:
  // Returns false if the message is malformed, which closes the channel.
  using MessageHandler = std::function<bool(std::span<const uint8_t>, std::span<UniqueFd>)>;
  // Called at most once, and never from inside send(). Not called for close().
  using ClosedHandler = std::function<void(std::string_view reason)>;

  RawChannel(EventLoop& loop, UniqueFd socket, MessageHandler onMessage, ClosedHandler onClosed);
  ~RawChannel();
  RawChannel(const RawChannel&) = delete;
  RawChannel& operator=(const RawChannel&) = delete;

  // Never blocks. Messages to a closed channel are dropped.
  void send(std::vector<uint8_t> bytes, std::vector<UniqueFd> fds);
  void close();

 private:
  struct Outgoing {
    std::vector<uint8_t> bytes;
    std::vector<UniqueFd> fds;
  };

  void onReady(uint32_t events);
  void receive();
  bool flush();
  void updateWatch();
  void fail(std::string_view reason);

  EventLoop& loop_;
  UniqueFd socket_;
  MessageHandler onMessage_;
  ClosedHandler onClosed_;
  std::deque<Outgoing> queue_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

// A bidirectional connection to another process. In and Out are std::variants
// of message structs. Handlers may destroy the channel.
template <typename In, typename Out>
class Channel {
 public:
  Channel(EventLoop& loop, UniqueFd socket, std::function<void(In)> onMessage,
          RawChannel::ClosedHandler onClosed)
      : raw_(
            loop, std::move(socket),
            [handler = std::move(onMessage)](auto bytes, auto fds) {
              auto message = decode<In>(bytes, fds);
              if (!message) return false;
              // The copy survives if the handler destroys this channel.
              const auto call = handler;
              call(std::move(*message));
              return true;
            },
            std::move(onClosed)) {}

  void send(Out message) {
    Writer w;
    w.put(message);
    raw_.send(std::move(w.bytes), std::move(w.fds));
  }
  void close() { raw_.close(); }

 private:
  RawChannel raw_;
};

}  // namespace twb::ipc
