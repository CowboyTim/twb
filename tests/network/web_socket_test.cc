#include "network/web_socket_frames.h"

#include <string>

#include "test.h"

using namespace twb;
using namespace twb::network;

namespace {

std::span<const uint8_t> bytes(std::string_view s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }

struct Log final : FrameReader::Sink {
  void onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) override {
    message.append(piece.begin(), piece.end());
    if (isLast) text += (isText ? "text(" : "binary(") + std::exchange(message, "") + ")";
  }
  void onPing(std::span<const uint8_t> payload) override { text += "ping(" + std::string(payload.begin(), payload.end()) + ")"; }
  void onClose(uint16_t code, std::string reason) override { text += "close(" + std::to_string(code) + reason + ")"; }
  std::string text, message;
};

// What comes of it, at once and byte by byte.
std::string read(std::string_view s) {
  std::string out;
  for (const size_t step : {s.size(), size_t{1}, size_t{3}}) {
    Log log;
    FrameReader reader(log);
    bool isRight = true;
    for (size_t at = 0; isRight && at < s.size(); at += step) isRight = reader.read(bytes(s.substr(at, step)));
    if (!isRight) log.text += "!" + std::to_string(reader.problem());
    if (out.empty()) out = log.text;
    EXPECT_EQ(log.text, out);
  }
  return out;
}

std::string handshake(const std::string& text, const std::vector<std::string>& protocols = {}) {
  const auto head = parseHead(text);
  if (!head) return "no head";
  const Handshake h = checkHandshake(*head, "dGhlIHNhbXBsZSBub25jZQ==", protocols);
  return h.isAccepted ? "ok " + h.protocol : h.problem.empty() ? "no reason" : "refused";
}

}  // namespace

TEST(messages) {
  EXPECT_EQ(read(std::string_view("\x81\x02hi\x82\x01\0\x81\0", 9)), std::string("text(hi)binary(\0)text()", 23));
  EXPECT_EQ(read("\x01\x02on\x89\x01p\x80\x01" "e"), "ping(p)text(one)");
  EXPECT_EQ(read("\x81\x7e\x01\x04" + std::string(260, 'x')), "text(" + std::string(260, 'x') + ")");
  EXPECT_EQ(read(std::string("\x82\x7f\0\0\0\0\0\x01\0\0", 10) + std::string(65536, 'x')), "binary(" + std::string(65536, 'x') + ")");
  // A character may be in two frames, but not half of one at the end.
  EXPECT_EQ(read("\x01\x02" "a\xC3\x80\x01\xA9"), "text(a\xC3\xA9)");
  EXPECT_EQ(read("\x81\x01\xC3"), "!1007");
  EXPECT_EQ(read("\x81\x03\xED\xA0\x80"), "!1007");
  EXPECT_EQ(read("\x82\x01\xC3"), "binary(\xC3)");
}

TEST(ends) {
  EXPECT_EQ(read(std::string_view("\x88\0\x81\x01x", 5)), "close(1005)");
  EXPECT_EQ(read("\x88\x04\x03\xE8ok"), "close(1000ok)");
  EXPECT_EQ(read("\x88\x01\x03"), "!1002");
  EXPECT_EQ(read("\x88\x02\x03\xED"), "!1002");  // 1005 is never sent
  EXPECT_EQ(read("\x88\x03\x03\xE8\xFF"), "!1007");
}

TEST(what_servers_must_not_send) {
  EXPECT_EQ(read("\xC1\x01x"), "!1002");                                        // an extension
  EXPECT_EQ(read("\x83\x01x"), "!1002");                                        // no such kind
  EXPECT_EQ(read("\x8B\x01x"), "!1002");
  EXPECT_EQ(read("\x81\x81" "aaaax"), "!1002");                                 // a mask
  EXPECT_EQ(read("\x80\x01x"), "!1002");                                        // goes on with nothing
  EXPECT_EQ(read("\x01\x01x\x81\x01x"), "!1002");                               // starts within another
  EXPECT_EQ(read("\x09\x01x"), "!1002");                                        // a ping in parts
  EXPECT_EQ(read(std::string_view("\x89\x7e\0\x7e", 4)), "!1002");              // a long one
  EXPECT_EQ(read(std::string_view("\x81\x7e\0\x01x", 5)), "!1002");             // not the shortest way
  EXPECT_EQ(read(std::string_view("\x81\x7f\x80\0\0\0\0\0\0\0", 10)), "!1002");  // no such length
}

TEST(what_is_sent) {
  const Mask mask{1, 2, 3, 4};
  EXPECT_EQ(frame(Opcode::Text, true, bytes("abcde"), mask), std::string("\x81\x85\x01\x02\x03\x04" "\x60\x60\x60\x60\x64"));
  EXPECT_EQ(frame(Opcode::Binary, false, bytes(std::string(126, '\0')), mask).substr(0, 9), std::string("\x02\xFE\0\x7E\x01\x02\x03\x04\x01", 9));
  EXPECT_EQ(frame(Opcode::Binary, true, bytes(std::string(65536, '\0')), mask).substr(0, 11), std::string("\x82\xFF\0\0\0\0\0\x01\0\0\x01", 11));
}

TEST(handshakes) {
  EXPECT_EQ(acceptFor("dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  const std::string first = "HTTP/1.1 101 Switching Protocols\r\n", upgrade = "Upgrade: WebSocket\r\n", connection = "Connection: keep-alive, upgrade\r\n",
                    accept = "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n";
  const std::string all = first + upgrade + connection + accept;
  EXPECT_EQ(handshake(all + "\r\n"), "ok ");
  EXPECT_EQ(handshake("HTTP/1.1 200 OK\r\n" + upgrade + connection + accept + "\r\n"), "refused");
  EXPECT_EQ(handshake(first + connection + accept + "\r\n"), "refused");
  EXPECT_EQ(handshake(first + upgrade + accept + "\r\n"), "refused");
  EXPECT_EQ(handshake(first + upgrade + connection + "\r\n"), "refused");
  EXPECT_EQ(handshake(all + accept + "\r\n"), "refused");
  EXPECT_EQ(handshake(all + "Sec-WebSocket-Extensions: permessage-deflate\r\n\r\n"), "refused");
  EXPECT_EQ(handshake(all + "Sec-WebSocket-Protocol: b\r\n\r\n", {"a", "b"}), "ok b");
  EXPECT_EQ(handshake(all + "Sec-WebSocket-Protocol: c\r\n\r\n", {"a", "b"}), "refused");
  EXPECT_EQ(handshake(all + "Sec-WebSocket-Protocol: a\r\n\r\n"), "refused");
  EXPECT_EQ(handshake(all + "\r\n", {"a"}), "refused");
  EXPECT_EQ(handshake("SSH-2.0-OpenSSH\r\n\r\n"), "no head");
  EXPECT_EQ(handshake("HTTP/1.1 101\r\nno colon\r\n\r\n"), "no head");
}
