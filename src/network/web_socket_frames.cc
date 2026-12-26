#include "network/web_socket_frames.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

#include "base/strings.h"

namespace twb::network {
namespace {

constexpr uint16_t kProtocolError = 1002, kInvalidData = 1007;

// Of no use for secrets any more, but the protocol asks for it.
std::array<uint8_t, 20> sha1(std::string text) {
  std::array<uint32_t, 5> h{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  const uint64_t bits = uint64_t{text.size()} * 8;
  text += '\x80';
  while (text.size() % 64 != 56) text += '\0';
  for (int i = 7; i >= 0; --i) text += static_cast<char>(bits >> (8 * i));
  for (size_t at = 0; at < text.size(); at += 64) {
    std::array<uint32_t, 80> w{};
    for (size_t i = 0; i < 64; ++i) w[i / 4] = w[i / 4] << 8 | static_cast<uint8_t>(text[at + i]);
    for (size_t i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    auto [a, b, c, d, e] = h;
    for (size_t i = 0; i < 80; ++i) {
      const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
      const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
      const uint32_t next = std::rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = std::rotl(b, 30);
      b = a;
      a = next;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::array<uint8_t, 20> out{};
  for (size_t i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
  return out;
}

// The parts of a list, as in "keep-alive, Upgrade".
std::vector<std::string_view> itemsOf(std::string_view list) {
  std::vector<std::string_view> out;
  while (!list.empty()) {
    const size_t end = std::min(list.find(','), list.size());
    if (const auto item = trimHttpSpace(list.substr(0, end)); !item.empty()) out.push_back(item);
    list.remove_prefix(std::min(end + 1, list.size()));
  }
  return out;
}

}  // namespace

// ---- The start ----

std::string acceptFor(std::string_view key) {
  const auto hash = sha1(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
  return encodeBase64({reinterpret_cast<const char*>(hash.data()), hash.size()});
}

std::optional<net::ResponseHead> parseHead(std::string_view text) {
  net::ResponseHead out;
  const auto line = [&] {
    const size_t end = std::min(text.find('\n'), text.size());
    std::string_view l = text.substr(0, end);
    text.remove_prefix(std::min(end + 1, text.size()));
    if (l.ends_with('\r')) l.remove_suffix(1);
    return l;
  };
  const std::string_view first = line();
  // "HTTP/1.1 101 Switching Protocols"
  if (!first.starts_with("HTTP/1.1 ") || first.size() < 12 || (first.size() > 12 && first[12] != ' ')) return std::nullopt;
  for (const char c : first.substr(9, 3)) {
    if (c < '0' || c > '9') return std::nullopt;
    out.status = out.status * 10 + (c - '0');
  }
  while (!text.empty()) {
    const std::string_view l = line();
    if (l.empty()) break;
    const size_t colon = l.find(':');
    if (colon == std::string_view::npos || !isHttpToken(l.substr(0, colon)) || l.find('\0') != std::string_view::npos) return std::nullopt;
    out.headers.push_back({std::string(l.substr(0, colon)), std::string(trimHttpSpace(l.substr(colon + 1)))});
  }
  return out;
}

Handshake checkHandshake(const net::ResponseHead& head, std::string_view key, const std::vector<std::string>& protocols) {
  Handshake out;
  const auto refuse = [&](std::string why) {
    out.problem = std::move(why);
    return out;
  };
  if (head.status != 101) return refuse("the server answered with " + std::to_string(head.status));
  const auto all = [&](std::string_view name) {
    std::vector<std::string_view> values;
    for (const net::Header& h : head.headers) {
      if (equalsIgnoreAsciiCase(h.name, name)) values.push_back(h.value);
    }
    return values;
  };
  const auto upgrade = all("Upgrade"), accept = all("Sec-WebSocket-Accept"), protocol = all("Sec-WebSocket-Protocol");
  if (upgrade.size() != 1 || !equalsIgnoreAsciiCase(upgrade[0], "websocket")) return refuse("the server changes to another protocol");
  const auto connection = all("Connection");
  if (std::none_of(connection.begin(), connection.end(), [](std::string_view v) {
        const auto items = itemsOf(v);
        return std::any_of(items.begin(), items.end(), [](std::string_view i) { return equalsIgnoreAsciiCase(i, "upgrade"); });
      })) {
    return refuse("the server does not change the protocol");
  }
  if (accept.size() != 1 || accept[0] != acceptFor(key)) return refuse("the server has given a wrong answer to the key");
  for (const std::string_view v : all("Sec-WebSocket-Extensions")) {
    if (!itemsOf(v).empty()) return refuse("the server uses extensions that it was not asked for");
  }
  if (protocol.size() > 1) return refuse("the server has chosen several protocols");
  if (protocol.empty() != protocols.empty()) {
    return refuse(protocol.empty() ? "the server has not chosen a protocol" : "the server has chosen a protocol that it was not asked for");
  }
  if (!protocol.empty()) {
    if (std::find(protocols.begin(), protocols.end(), protocol[0]) == protocols.end()) return refuse("the server has chosen a protocol that it was not asked for");
    out.protocol = protocol[0];
  }
  out.isAccepted = true;
  return out;
}

// ---- What is sent ----

std::string frame(Opcode opcode, bool isLast, std::span<const uint8_t> payload, Mask mask) {
  std::string out;
  const size_t size = payload.size();
  out.reserve(size + 14);
  out += static_cast<char>((isLast ? 0x80 : 0) | static_cast<uint8_t>(opcode));
  const auto number = [&](int bytes) {
    for (int i = bytes - 1; i >= 0; --i) out += static_cast<char>(uint64_t{size} >> (8 * i));
  };
  if (size < 126) {
    out += static_cast<char>(0x80 | size);
  } else if (size < 65536) {
    out += static_cast<char>(0x80 | 126);
    number(2);
  } else {
    out += static_cast<char>(0x80 | 127);
    number(8);
  }
  for (const uint8_t m : mask) out += static_cast<char>(m);
  for (size_t i = 0; i < size; ++i) out += static_cast<char>(payload[i] ^ mask[i % 4]);
  return out;
}

// ---- What is received ----

bool Utf8Checker::take(std::span<const uint8_t> bytes) {
  for (const uint8_t b : bytes) {
    if (missing_ > 0) {
      if (b < low_ || b > high_) return false;
      low_ = 0x80, high_ = 0xBF;
      --missing_;
    } else if (b >= 0x80) {
      if (b < 0xC2 || b > 0xF4) return false;
      missing_ = b < 0xE0 ? 1 : b < 0xF0 ? 2 : 3;
      // Nothing that could be shorter, no surrogates, and not beyond the last one.
      if (b == 0xE0) low_ = 0xA0;
      if (b == 0xED) high_ = 0x9F;
      if (b == 0xF0) low_ = 0x90;
      if (b == 0xF4) high_ = 0x8F;
    }
  }
  return true;
}

bool isCloseCode(uint16_t code) {
  return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

// Whether `head_` is whole by now and all right so far.
bool FrameReader::startFrame() {
  const uint8_t a = head_[0];
  opcode_ = static_cast<Opcode>(a & 15);
  isLast_ = a & 0x80;
  const bool isControl = a & 8;
  if ((a & 0x70) || (a & 7) > 2 || (isControl && !isLast_)) return fail(kProtocolError);
  if (!isControl && (opcode_ == Opcode::Continuation) != isInMessage_) return fail(kProtocolError);
  if (head_.size() < 2) return true;
  const uint8_t b = head_[1];
  if ((b & 0x80) || (isControl && b > 125)) return fail(kProtocolError);  // only clients mask
  const size_t more = b == 126 ? 2 : b == 127 ? 8 : 0;
  if (head_.size() < 2 + more) return true;
  left_ = more == 0 ? b : 0;
  for (size_t i = 0; i < more; ++i) left_ = left_ << 8 | head_[2 + i];
  // The shortest way to write it is the only one.
  if ((more == 2 && left_ < 126) || (more == 8 && (left_ < 65536 || (left_ >> 63)))) return fail(kProtocolError);
  head_.clear();
  control_.clear();
  isInFrame_ = true;
  if (!isControl && opcode_ != Opcode::Continuation) {
    isInMessage_ = true;
    isText_ = opcode_ == Opcode::Text;
    utf8_ = {};
  }
  return left_ > 0 || endFrame();
}

bool FrameReader::endFrame() {
  isInFrame_ = false;
  switch (opcode_) {
    case Opcode::Ping: sink_.onPing(control_); return true;
    case Opcode::Pong: return true;
    case Opcode::Close: {
      uint16_t code = kNoStatus;
      if (control_.size() == 1) return fail(kProtocolError);
      if (!control_.empty()) {
        code = static_cast<uint16_t>(control_[0] << 8 | control_[1]);
        if (!isCloseCode(code)) return fail(kProtocolError);
      }
      const std::span<const uint8_t> reason = std::span(control_).subspan(std::min<size_t>(control_.size(), 2));
      Utf8Checker check;
      if (!check.take(reason) || !check.isWhole()) return fail(kInvalidData);
      isClosed_ = true;
      sink_.onClose(code, {reason.begin(), reason.end()});
      return true;
    }
    default:
      if (!isLast_) return true;
      isInMessage_ = false;
      if (isText_ && !utf8_.isWhole()) return fail(kInvalidData);
      sink_.onMessage(isText_, true, {});
      return true;
  }
}

bool FrameReader::read(std::span<const uint8_t> bytes) {
  while (!bytes.empty() && !isClosed_) {
    if (!isInFrame_) {
      head_.push_back(bytes[0]);
      bytes = bytes.subspan(1);
      if (!startFrame()) return false;
      continue;
    }
    const auto piece = bytes.first(static_cast<size_t>(std::min<uint64_t>(left_, bytes.size())));
    bytes = bytes.subspan(piece.size());
    left_ -= piece.size();
    if (static_cast<uint8_t>(opcode_) & 8) {
      control_.insert(control_.end(), piece.begin(), piece.end());
    } else {
      if (isText_ && !utf8_.take(piece)) return fail(kInvalidData);
      sink_.onMessage(isText_, false, piece);
    }
    if (left_ == 0 && !endFrame()) return false;
  }
  return true;
}

}  // namespace twb::network
