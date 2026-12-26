// Plays a hostile renderer and hostile servers against the network process.
//
// Each step of the input is a byte for what to do and one for the length of its
// argument, followed by that.

#include <map>
#include <string_view>

#include "base/log.h"
#include "network/service.h"
#include "network/web_socket_frames.h"

namespace {

using namespace twb;

class FakeTransport final : public net::Transport {
 public:
  RequestId start(net::Request request, net::TransportClient* client) override {
    TWB_CHECK(request.url.starts_with("http://") || request.url.starts_with("https://"));
    TWB_CHECK(request.url.find_first_of(std::string_view(" #\r\n\0", 5)) == std::string::npos);
    for (const net::Header& h : request.headers) {
      TWB_CHECK(h.value.find_first_of(std::string_view("\r\n\0", 3)) == std::string::npos);
    }
    running.emplace(++last_, Running{client});
    return last_;
  }
  void cancel(RequestId id) override { running.erase(id); }
  void pause(RequestId) override {}
  void resume(RequestId) override {}
  std::unique_ptr<net::Stream> connect(const std::string& origin, net::StreamClient* client) override {
    TWB_CHECK(origin.starts_with("http://") || origin.starts_with("https://"));
    return std::make_unique<FakeStream>(*this, client);
  }

  struct FakeStream final : net::Stream {
    FakeStream(FakeTransport& o, net::StreamClient* c) : owner(o), client(c) { owner.streams.push_back(this); }
    ~FakeStream() override { std::erase(owner.streams, this); }
    void write(std::string bytes) override {
      if (key.empty()) {
        constexpr std::string_view kName = "Sec-WebSocket-Key: ";
        const size_t at = bytes.find(kName);
        TWB_CHECK(at != std::string::npos && bytes.ends_with("\r\n\r\n"));
        key = bytes.substr(at + kName.size(), 24);
      }
    }
    void pause() override {}
    void resume() override {}
    FakeTransport& owner;
    net::StreamClient* client;
    std::string key;
  };
  std::vector<FakeStream*> streams;

  struct Running {
    net::TransportClient* client;
    bool hasHead = false;
  };
  std::map<RequestId, Running> running;

 private:
  RequestId last_ = 0;
};

class Input {
 public:
  Input(const uint8_t* data, size_t size) : left_(data, size) {}
  bool empty() const { return left_.empty(); }
  uint8_t byte() {
    if (left_.empty()) return 0;
    const uint8_t b = left_[0];
    left_ = left_.subspan(1);
    return b;
  }
  std::span<const uint8_t> bytes() {
    const auto out = left_.first(std::min<size_t>(byteLength(), left_.size()));
    left_ = left_.subspan(out.size());
    return out;
  }

 private:
  size_t byteLength() { return byte(); }
  std::span<const uint8_t> left_;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  setLogLevel(LogLevel::Fatal);
  EventLoop loop;
  FakeTransport transport;
  auto [browserSocket, serviceSocket] = ipc::createSocketPair();
  network::Session session(loop, transport, {});
  network::Service service(session, std::move(serviceSocket), [] {});
  int misbehaved = 0;
  ipc::Channel<ipc::NetworkToBrowser, ipc::BrowserToNetwork> browser(
      loop, std::move(browserSocket),
      [&](ipc::NetworkToBrowser m) {
        misbehaved += std::holds_alternative<ipc::ClientMisbehaved>(m);
        // A page goes to its renderer as soon as it is ready.
        if (const auto* ready = std::get_if<ipc::NavigationReady>(&m)) {
          browser.send(ipc::Deliver{ready->navigation, 1});
        }
      },
      [](std::string_view) { TWB_CHECK(false) << "the browser lost its channel"; });

  // What the renderer got must agree with what the protocol promises.
  std::map<ipc::FetchId, int> stage;  // 1 after ResponseStart, 2 after ResponseEnd
  std::map<ipc::SocketId, int> socketStage;
  bool closed = false;
  auto [rendererSocket, clientSocket] = ipc::createSocketPair();
  browser.send(ipc::AddClient{1, std::move(clientSocket)});
  ipc::RawChannel renderer(
      loop, std::move(rendererSocket),
      [&](std::span<const uint8_t> bytes, std::span<UniqueFd> fds) {
        const auto m = ipc::decode<ipc::NetworkToRenderer>(bytes, fds);
        TWB_CHECK(m);
        if (const auto* start = std::get_if<ipc::ResponseStart>(&*m)) {
          TWB_CHECK(stage[start->fetch]++ == 0);
        } else if (const auto* body = std::get_if<ipc::ResponseData>(&*m)) {
          TWB_CHECK(stage[body->fetch] == 1 && !body->bytes.empty());
          TWB_CHECK(body->bytes.size() <= 32 * 1024);
        } else if (const auto* end = std::get_if<ipc::ResponseEnd>(&*m)) {
          int& s = stage[end->fetch];
          TWB_CHECK(s < 2);
          s = 2;
        } else if (const auto* opened = std::get_if<ipc::SocketOpened>(&*m)) {
          TWB_CHECK(socketStage[opened->socket]++ == 0);
        } else if (const auto* piece = std::get_if<ipc::SocketData>(&*m)) {
          TWB_CHECK(socketStage[piece->socket] == 1 && piece->bytes.size() <= 32 * 1024);
        } else if (const auto* gone = std::get_if<ipc::SocketClosed>(&*m)) {
          int& s = socketStage[gone->socket];
          TWB_CHECK(s < 2 && gone->reason.size() <= 123);
          s = 2;
        }
        return true;
      },
      [&](std::string_view) { closed = true; });
  browser.send(ipc::Navigate{1, "https://user:pw@www.example.com/a/b?c#d", "https://example.org/", {}});

  const auto settle = [&] {
    for (int i = 0; i < 4; ++i) loop.runPending();
  };
  settle();
  Input in(data, size);
  ipc::FetchId lastFetch = 0;
  ipc::DocumentId lastDocument = 0;
  ipc::SocketId lastSocket = 0;
  while (!in.empty()) {
    const unsigned what = in.byte();
    const auto argument = in.bytes();
    const std::string text(argument.begin(), argument.end());
    // The higher bits choose a request.
    auto request = transport.running.begin();
    if (request != transport.running.end()) {
      std::advance(request, (what >> 3) % transport.running.size());
    }
    const bool hasRequest = request != transport.running.end();
    switch (what & 7) {
      case 0:
        // An empty message looks like the end of the connection.
        if (!argument.empty()) renderer.send({argument.begin(), argument.end()}, {});
        break;
      case 1:
        if (text.starts_with("ws")) {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::OpenSocket{++lastSocket, text, what >> 3 & 3, {}})), {});
          break;
        }
        if (text.starts_with("/")) {  // something in a frame or a worker, with small numbers that may be wrong
          ipc::StartFetch m{.fetch = ++lastFetch, .kind = text.starts_with("/w") ? ipc::FetchKind::Worker : ipc::FetchKind::Document,
                            .url = "https://www.example.com" + text};
          m.document = what >> 3 & 3;
          m.parent = what >> 5 & 3;
          m.frame = ++lastDocument;
          m.isOpaque = what & 128;
          renderer.send(ipc::encode(ipc::RendererToNetwork(std::move(m))), {});
          break;
        }
        lastFetch = std::max<ipc::FetchId>(lastFetch, what >> 4);
        renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::StartFetch{
                          what >> 4, what & 8 ? ipc::FetchKind::Image : ipc::FetchKind::Stylesheet,
                          text})),
                      {});
        break;
      case 2:
        renderer.send(ipc::encode(ipc::RendererToNetwork(
                          ipc::DataUsed{what >> 3, static_cast<uint32_t>(argument.size())})),
                      {});
        break;
      case 3:
        if (argument.size() == 1) {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::AddDocument{++lastDocument, what >> 3 & 3, what >> 5 & 3, (what & 128) != 0})), {});
        } else if (argument.size() == 2) {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::RemoveDocument{what >> 3})), {});
        } else if (text.starts_with("s")) {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::SendToSocket{what >> 3, (text.size() & 1) != 0, ipc::Bytes::of(text)})), {});
        } else if (text.starts_with("c")) {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::CloseSocket{what >> 3, 1000, text})), {});
        } else if (text.starts_with("u")) {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::SocketDataUsed{what >> 3, static_cast<uint32_t>(text.size() - 1)})), {});
        } else {
          renderer.send(ipc::encode(ipc::RendererToNetwork(ipc::CancelFetch{what >> 3})), {});
        }
        break;
      case 4:
      case 5: {
        if (!hasRequest || request->second.hasHead) break;
        request->second.hasHead = true;
        net::ResponseHead head;
        head.status = what & 1 ? 302 : 200;
        head.headers = {{what & 1 ? "Location" : "Content-Type", text}};
        request->second.client->onHead(head);
        break;
      }
      case 6:
        if (hasRequest && request->second.hasHead && !argument.empty()) {
          request->second.client->onData(argument);
        } else if (!hasRequest && !transport.streams.empty()) {
          FakeTransport::FakeStream& s = *transport.streams[(what >> 3) % transport.streams.size()];
          if (s.key.empty()) {
            s.client->onConnected();
          } else if (text.starts_with("+")) {  // a right answer, with what comes after it
            const std::string head = "HTTP/1.1 101 A\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + network::acceptFor(s.key) +
                                     "\r\n\r\n" + text.substr(1);
            s.client->onBytes({reinterpret_cast<const uint8_t*>(head.data()), head.size()});
          } else {
            s.client->onBytes(argument);
          }
        }
        break;
      case 7:
        if (hasRequest) {
          net::TransportClient* client = request->second.client;
          const bool ok = request->second.hasHead && argument.empty();
          transport.running.erase(request);
          client->onDone(ok ? net::NetError::Ok : net::NetError::Protocol, text);
        } else if (!transport.streams.empty()) {
          transport.streams[(what >> 3) % transport.streams.size()]->client->onClosed(net::NetError::Ok, "");
        }
        break;
    }
    settle();
  }
  settle();
  // A renderer is only ever cut off with a notice, and only once.
  TWB_CHECK(misbehaved == (closed ? 1 : 0)) << misbehaved;
  return 0;
}
