#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "net/transport.h"

// The protocol of RFC 6455, from the side of the client and without any extensions.

namespace twb::network {

enum class Opcode : uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

inline constexpr uint16_t kNoStatus = 1005;       // the other side gave no reason
inline constexpr uint16_t kAbnormalClosure = 1006;  // the connection was just gone

// ---- The start ----

std::string acceptFor(std::string_view key);  // what the server has to answer to it

struct Handshake {
  bool isAccepted = false;
  std::string problem;   // if it is not
  std::string protocol;  // that the server has chosen
};
// `head` is all that the server has sent up to the empty line.
std::optional<net::ResponseHead> parseHead(std::string_view head);
Handshake checkHandshake(const net::ResponseHead& head, std::string_view key, const std::vector<std::string>& protocols);

// ---- What is sent ----

using Mask = std::array<uint8_t, 4>;
std::string frame(Opcode opcode, bool isLast, std::span<const uint8_t> payload, Mask mask);

// ---- What is received ----

// Goes on where the text before has ended.
class Utf8Checker {
 public:
  bool take(std::span<const uint8_t> bytes);  // false if this can never be right
  bool isWhole() const { return missing_ == 0; }

 private:
  int missing_ = 0;                    // so many bytes of a character are still to come
  uint8_t low_ = 0x80, high_ = 0xBF;  // what the next one may be
};

class FrameReader {
 public:
  class Sink {
   public:
    virtual ~Sink() = default;
    // A piece of a message; texts are valid, but a character may go on in the next one.
    virtual void onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) = 0;
    virtual void onPing(std::span<const uint8_t> payload) = 0;
    // Nothing comes after it.
    virtual void onClose(uint16_t code, std::string reason) = 0;
  };
  explicit FrameReader(Sink& sink) : sink_(sink) {}

  // False if the server does not keep to the protocol; the code says why. Nothing more
  // may be read then. The sink must not destroy this.
  bool read(std::span<const uint8_t> bytes);
  uint16_t problem() const { return problem_; }

 private:
  bool startFrame();
  bool endFrame();
  bool fail(uint16_t code) {
    problem_ = code;
    return false;
  }

  Sink& sink_;
  std::vector<uint8_t> head_;     // of the frame, until it is whole
  std::vector<uint8_t> control_;  // the payload of a control frame
  bool isInFrame_ = false, isLast_ = false;
  Opcode opcode_ = Opcode::Continuation;
  uint64_t left_ = 0;  // of the payload
  bool isInMessage_ = false, isText_ = false, isClosed_ = false;
  Utf8Checker utf8_;
  uint16_t problem_ = 0;
};

// Whether a script or a server may give this as the reason of a close.
bool isCloseCode(uint16_t code);

}  // namespace twb::network
