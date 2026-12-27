#pragma once

#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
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
inline constexpr size_t kMaxMessageFds = 72;  // more than a request needs that sends files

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

  // Blocks only after waitWhenFull(). Messages to a closed channel are dropped.
  void send(std::vector<uint8_t> bytes, std::vector<UniqueFd> fds);
  void close();
  size_t queued() const { return queue_.size(); }
  // From now on, send() waits for a peer that is slower than this side. For a
  // process whose peers never wait for it; without this, the channel fails.
  void waitWhenFull() { waitsWhenFull_ = true; }

  struct Message {
    std::vector<uint8_t> bytes;
    std::vector<UniqueFd> fds;
  };
  // Blocks until there is a message that `isWanted` accepts, and returns it. All
  // others are handled later, in their order. Nothing if the other side is gone
  // or does not answer in time.
  std::optional<Message> waitFor(const std::function<bool(std::span<const uint8_t>)>& isWanted,
                                 std::chrono::milliseconds limit);

  void onReady(uint32_t events);
  void receive();
  enum class Status { Got, Empty, Closed, Lost, Oversized };
  Status read(Message& out);
  static std::string_view describe(Status s);
  // Returns false if there is nothing more to do, as this may be gone.
  bool handle(Message m);
  void handlePostponed();
  bool flush();
  bool makeRoom();
  void updateWatch();
  void fail(std::string_view reason);

  EventLoop& loop_;
  UniqueFd socket_;
  MessageHandler onMessage_;
  ClosedHandler onClosed_;
  std::deque<Message> queue_;
  std::deque<Message> postponed_;  // came in while waiting for another
  bool waitsWhenFull_ = false;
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
  // Messages that the other side has not made room for yet.
  size_t queued() const { return raw_.queued(); }
  void waitWhenFull() { raw_.waitWhenFull(); }

  // Blocks until the other side sends a T, which does not go to the handler.
  // Only for asking someone who is trusted to answer at once.
  template <typename T>
  std::optional<T> waitFor(std::chrono::milliseconds limit = std::chrono::seconds(10)) {
    auto message = waitForAny<T>(limit);
    if (!message) return std::nullopt;
    return std::get<T>(std::move(*message));
  }

  // The same for the first message that is one of these.
  template <typename... T>
  std::optional<In> waitForAny(std::chrono::milliseconds limit = std::chrono::seconds(10)) {
    auto m = raw_.waitFor(
        [](std::span<const uint8_t> bytes) {
          uint32_t index = 0;
          if (bytes.size() < sizeof index) return false;
          std::memcpy(&index, bytes.data(), sizeof index);
          return ((index == In(std::in_place_type<T>).index()) || ...);
        },
        limit);
    if (!m) return std::nullopt;
    return decode<In>(m->bytes, m->fds);
  }

 private:
  RawChannel raw_;
};

}  // namespace twb::ipc
