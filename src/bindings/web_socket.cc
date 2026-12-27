#include "bindings/web_socket.h"

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "bindings/objects.h"
#include "js/operations.h"

namespace twb::bindings {

using namespace js;

namespace {

constexpr size_t kMaxMessage = 512u << 20;
constexpr size_t kMaxReason = 123;  // of UTF-8, with which a frame is full
constexpr uint16_t kNoCode = 1005, kTooBig = 1009;

void closed(Context& c, WebSocket& s, uint16_t code, const std::string& reason, bool isClean) {
  s.state = WebSocket::kClosed;
  s.message.clear();
  if (!isClean) c.fire(s, "error", false, false);
  c.dispatch(*c.event(Id::CloseEvent, "close", false, false,
                      {{"wasClean", Value(isClean)}, {"code", Value::number(static_cast<double>(code))}, {"reason", c.vm().string(reason)}}),
             s);
}

void received(Context& c, WebSocket& s, bool isText, bool isLast, std::span<const uint8_t> piece) {
  if (s.state != WebSocket::kOpen) return;
  if (s.message.size() + piece.size() > kMaxMessage) {
    s.state = WebSocket::kClosing;
    s.message.clear();
    return c.client().closeSocket(s.number, kTooBig, "");
  }
  s.message.append(reinterpret_cast<const char*>(piece.data()), piece.size());
  if (!isLast) return;
  const std::string m = std::exchange(s.message, "");
  Value data;
  if (isText) {
    data = c.vm().string(m);
  } else if (s.binaryType == "arraybuffer") {
    data = bufferFrom(c, m);
  } else {
    data = c.make<Blob>(Id::Blob, m, "");
  }
  if (c.vm().hasException()) return void(c.vm().takeException());
  const auto url = url::Url::parse(s.url);
  c.dispatch(*c.event(Id::MessageEvent, "message", false, false, {{"data", data}, {"origin", c.vm().string(url ? url->origin() : "")}}), s);
}

// A list or one of them; without repetitions.
bool readProtocols(Context& c, Value v, std::vector<std::string>& out) {
  VM& vm = c.vm();
  if (v.isUndefined()) return true;
  const auto add = [&](Value one) {
    const std::string s = toText(vm, one);
    if (vm.hasException()) return false;
    out.push_back(s);
    return true;
  };
  if (v.isObject()) {
    const Value method = v.asObject()->get(vm, vm.symbols.iterator);
    if (vm.hasException()) return false;
    if (!method.isNullish()) {
      if (!iterate(vm, v, add)) return false;
    } else if (!add(v)) {
      return false;
    }
  } else if (!add(v)) {
    return false;
  }
  for (size_t i = 0; i < out.size(); ++i) {
    if (!isHttpToken(out[i])) return domError(c, "SyntaxError", "'" + out[i] + "' is no name of a protocol"), false;
    for (size_t k = 0; k < i; ++k) {
      if (equalsIgnoreAsciiCase(out[i], out[k])) return domError(c, "SyntaxError", "'" + out[i] + "' is there twice"), false;
    }
  }
  return true;
}

}  // namespace

WebSocket* WebSocket_new(Context& c, const std::string& address, Value protocols) {
  VM& vm = c.vm();
  std::vector<std::string> wanted;
  if (!readProtocols(c, protocols, wanted) && vm.hasException()) return nullptr;
  auto url = c.resolve(address);
  if (url && url->isHttp()) url = url::Url::parse((url->scheme() == "https" ? "wss" : "ws") + url->href().substr(url->scheme().size()));
  if (!url || (url->scheme() != "ws" && url->scheme() != "wss")) return c.throwDom("SyntaxError", "'" + address + "' is no address of a WebSocket");
  if (url->fragment()) return c.throwDom("SyntaxError", "the address of a WebSocket has no fragment");
  auto* const s = c.make<WebSocket>(Id::WebSocket);
  s->url = url->href();
  // It lives as long as something may still come.
  const auto kept = std::make_shared<Handle<WebSocket>>(vm, s);
  SocketHandler h;
  h.onOpen = [&c, kept](const std::string& protocol) {
    WebSocket& socket = *kept->get();
    if (socket.state != WebSocket::kConnecting) return;
    socket.state = WebSocket::kOpen;
    socket.protocol = protocol;
    c.fire(socket, "open", false, false);
  };
  h.onMessage = [&c, kept](bool isText, bool isLast, std::span<const uint8_t> piece) { received(c, *kept->get(), isText, isLast, piece); };
  h.onSent = [kept](uint64_t bytes) { kept->get()->buffered -= std::min(bytes, kept->get()->buffered); };
  h.onClosed = [&c, kept](uint16_t code, const std::string& reason, bool isClean) { closed(c, *kept->get(), code, reason, isClean); };
  s->number = c.openSocket({.url = s->url, .protocols = std::move(wanted)}, std::move(h));
  return s;
}
std::string WebSocket_url(Context&, WebSocket& self) { return self.url; }
uint32_t WebSocket_readyState(Context&, WebSocket& self) { return self.state; }
double WebSocket_bufferedAmount(Context&, WebSocket& self) { return static_cast<double>(self.buffered); }
std::string WebSocket_extensions(Context&, WebSocket&) { return ""; }
std::string WebSocket_protocol(Context&, WebSocket& self) { return self.protocol; }
std::string WebSocket_binaryType(Context&, WebSocket& self) { return self.binaryType; }
void WebSocket_set_binaryType(Context&, WebSocket& self, const std::string& value) {
  if (value == "blob" || value == "arraybuffer") self.binaryType = value;
}

void WebSocket_send(Context& c, WebSocket& self, Value data) {
  std::string message;
  bool isText = false;
  std::span<uint8_t> bytes;
  if (const auto* b = objectOf<Blob>(c, data, Id::Blob)) {
    const auto all = readAll(c, b->content);
    if (!all) return;
    message = *all;
  } else if (js::bytesOf(data, bytes)) {
    message.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  } else {
    message = toText(c.vm(), data);
    if (c.vm().hasException()) return;
    isText = true;
  }
  if (self.state == WebSocket::kConnecting) return domError(c, "InvalidStateError", "the connection is not open yet");
  self.buffered += message.size();
  if (self.state == WebSocket::kOpen) c.client().sendToSocket(self.number, isText, std::move(message));
}

void WebSocket_close(Context& c, WebSocket& self, Value code, const std::optional<std::string>& reason) {
  uint16_t number = kNoCode;
  if (!code.isUndefined()) {
    const double d = toNumber(c.vm(), code);
    if (c.vm().hasException()) return;
    number = d > 0 ? static_cast<uint16_t>(std::nearbyint(std::min(d, 65535.0))) : uint16_t{0};
  }
  if (!code.isUndefined() && number != 1000 && (number < 3000 || number > 4999)) return domError(c, "InvalidAccessError", std::to_string(number) + " cannot be the reason");
  if (reason && reason->size() > kMaxReason) return domError(c, "SyntaxError", "the reason is too long");
  if (self.state >= WebSocket::kClosing) return;
  self.state = WebSocket::kClosing;
  // A reason needs a code.
  c.client().closeSocket(self.number, code.isUndefined() && reason && !reason->empty() ? uint16_t{1000} : number, reason.value_or(""));
}

}  // namespace twb::bindings
