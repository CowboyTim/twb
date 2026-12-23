// twb-network: the only process that talks to the internet.

#include <unistd.h>

#include <string>
#include <string_view>
#include <vector>

#include "base/event_loop.h"
#include "net/transport.h"
#include "network/service.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

int main(int argc, char** argv) {
  using namespace twb;
  bool sandboxed = true;
  net::TransportConfig config;
  // Some sites turn away anything that does not start like this.
  config.userAgent = "Mozilla/5.0 (X11; Linux x86_64) TWB/0.1";
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--no-sandbox") sandboxed = false;
    if (arg == "--ca-file" && i + 1 < argc) config.caFile = argv[++i];  // for tests
  }
  if (sandboxed) {
    std::vector<std::string> readable;
    if (!config.caFile.empty()) readable.push_back(config.caFile);
    sandbox::enter(sandbox::Policy::Network, readable);
  }
  EventLoop loop;
  const auto transport = net::createCurlTransport(loop, std::move(config));
  network::Service service(loop, *transport, UniqueFd(sandbox::kChannelFd), [] { ::_exit(0); });
  loop.run();
}
