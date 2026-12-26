#pragma once

#include <map>
#include <memory>
#include <string>

#include "base/event_loop.h"
#include "ipc/network_messages.h"
#include "net/transport.h"
#include "network/cookies.h"
#include "network/cors.h"
#include "network/hsts.h"
#include "network/http_cache.h"

namespace twb::network {

// HTTP exchanges that go through the cache. It works like a Transport, and its
// clients cannot tell where a response came from.
class CachingTransport {
 public:
  using RequestId = uint64_t;

  // All of them must outlive this.
  CachingTransport(EventLoop& loop, net::Transport& transport, HttpCache& cache);
  ~CachingTransport();
  CachingTransport(const CachingTransport&) = delete;
  CachingTransport& operator=(const CachingTransport&) = delete;

  // Responses are shared only between requests with the same partition, so that
  // sites cannot find out from the time it takes what others have loaded.
  RequestId start(net::Request request, const std::string& partition, ipc::CacheMode mode,
                  net::TransportClient* client);
  void cancel(RequestId id);
  void pause(RequestId id);
  void resume(RequestId id);

 private:
  class Exchange;

  EventLoop& loop_;
  net::Transport& transport_;
  HttpCache& cache_;
  RequestId lastId_ = 0;
  std::map<RequestId, std::shared_ptr<Exchange>> exchanges_;
};

// What a profile knows about the web, and the way to it.
struct Session {
  struct Options {
    std::string dataDirectory;   // for cookies; empty: only in memory
    std::string cacheDirectory;  // likewise
  };
  Session(EventLoop& eventLoop, net::Transport& transport, const Options& options);

  EventLoop& loop;
  net::Transport& transport;
  CookieJar cookies;
  HstsStore hsts;
  HttpCache cache;
  PermissionCache permissions;
  CachingTransport http;
  // Requests that pages have left behind; see Loader::letGo().
  std::unordered_map<uint64_t, std::shared_ptr<void>> abandoned;
  uint64_t lastAbandoned = 0;
};

}  // namespace twb::network
