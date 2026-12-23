// twb-fetch: downloads one URL through TWB's transport. For testing.

#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <string_view>

#include "base/event_loop.h"
#include "net/transport.h"

namespace {

using namespace twb;
using namespace twb::net;

class Printer final : public TransportClient {
 public:
  Printer(EventLoop& loop, bool showHead) : loop_(loop), showHead_(showHead) {}

  void onHead(const ResponseHead& head) override {
    if (!showHead_) return;
    std::cerr << toString(head.version) << ' ' << head.status << '\n';
    for (const Header& h : head.headers) std::cerr << h.name << ": " << h.value << '\n';
    std::cerr << '\n';
  }
  void onData(std::span<const uint8_t> data) override {
    writeFailed_ |= std::fwrite(data.data(), 1, data.size(), stdout) != data.size();
  }
  void onDone(NetError error, std::string_view detail) override {
    writeFailed_ |= std::fflush(stdout) != 0;
    if (error != NetError::Ok) std::cerr << "twb-fetch: " << toString(error) << ": " << detail << '\n';
    if (writeFailed_) std::cerr << "twb-fetch: cannot write to stdout\n";
    ok_ = error == NetError::Ok && !writeFailed_;
    loop_.quit();
  }
  bool ok() const { return ok_; }

 private:
  EventLoop& loop_;
  bool showHead_;
  bool writeFailed_ = false;
  bool ok_ = false;
};

int usage() {
  std::cerr << "usage: twb-fetch [-i] [--http1 | --http2 | --http3] [--cacert FILE] URL\n"
               "  -i  print the response head to stderr\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  Request request;
  TransportConfig config;
  bool showHead = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "-i") {
      showHead = true;
    } else if (arg == "--http1") {
      request.version = VersionPolicy::Http1Only;
    } else if (arg == "--http2") {
      request.version = VersionPolicy::Http2;
    } else if (arg == "--http3") {
      request.version = VersionPolicy::Http3Only;
    } else if (arg == "--cacert" && i + 1 < argc) {
      config.caFile = argv[++i];
    } else if (!arg.starts_with('-') && request.url.empty()) {
      request.url = arg;
    } else {
      return usage();
    }
  }
  if (request.url.empty()) return usage();

  EventLoop loop;
  const auto transport = createCurlTransport(loop, std::move(config));
  Printer printer(loop, showHead);
  transport->start(std::move(request), &printer);
  loop.run();
  return printer.ok() ? 0 : 1;
}
