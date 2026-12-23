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
  network::Session::Options options;
  // Some sites turn away anything that does not start like this.
  config.userAgent = "Mozilla/5.0 (X11; Linux x86_64) TWB/0.1";
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--no-sandbox") sandboxed = false;
    if (arg == "--ca-file" && i + 1 < argc) config.caFile = argv[++i];  // for tests
    if (arg == "--data-dir" && i + 1 < argc) options.dataDirectory = argv[++i];
    if (arg == "--cache-dir" && i + 1 < argc) options.cacheDirectory = argv[++i];
  }
  if (sandboxed) {
    std::vector<std::string> readable;
    if (!config.caFile.empty()) readable.push_back(config.caFile);
    std::vector<std::string> writable;
    for (const std::string& d : {options.dataDirectory, options.cacheDirectory}) {
      if (!d.empty()) writable.push_back(d);
    }
    sandbox::enter(sandbox::Policy::Network, readable, writable);
  }
  EventLoop loop;
  const auto transport = net::createCurlTransport(loop, std::move(config));
  network::Session session(loop, *transport, options);
  network::Service service(session, UniqueFd(sandbox::kChannelFd), [] { ::_exit(0); });
  loop.run();
}
