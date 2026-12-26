// What a hostile server sends through a WebSocket. The first byte says how it is cut.

#include <algorithm>

#include "base/log.h"
#include "network/web_socket_frames.h"

using namespace twb;
using namespace twb::network;

namespace {

struct Checker final : FrameReader::Sink {
  void onMessage(bool isText, bool isLast, std::span<const uint8_t> piece) override {
    TWB_CHECK(!isClosed && (!isInMessage || isText == wasText));
    if (!isInMessage) utf8 = {};
    wasText = isText;
    isInMessage = !isLast;
    TWB_CHECK(!isText || (utf8.take(piece) && (!isLast || utf8.isWhole())));
  }
  void onPing(std::span<const uint8_t> payload) override { TWB_CHECK(!isClosed && payload.size() <= 125); }
  void onClose(uint16_t code, std::string reason) override {
    TWB_CHECK(!isClosed && reason.size() <= 123 && (code == kNoStatus || isCloseCode(code)));
    isClosed = true;
  }
  Utf8Checker utf8;
  bool isInMessage = false, wasText = false, isClosed = false;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;
  const size_t step = data[0] % 16 + 1;
  const std::span<const uint8_t> all(data + 1, size - 1);
  Checker checker;
  FrameReader reader(checker);
  for (size_t at = 0; at < all.size(); at += step) {
    if (!reader.read(all.subspan(at, std::min(step, all.size() - at)))) {
      TWB_CHECK(reader.problem() == 1002 || reader.problem() == 1007);
      break;
    }
  }
  if (const auto head = parseHead({reinterpret_cast<const char*>(all.data()), all.size()})) {
    TWB_CHECK(!checkHandshake(*head, "a", {"b"}).isAccepted || head->status == 101);
  }
  return 0;
}
