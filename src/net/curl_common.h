#pragma once

#include <curl/curl.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/event_loop.h"
#include "base/log.h"
#include "net/transport.h"

// What the users of libcurl in this directory have in common.

namespace twb::net {

struct CurlFree {
  void operator()(char* p) const { curl_free(p); }
  void operator()(CURLU* p) const { curl_url_cleanup(p); }
  void operator()(CURL* p) const { curl_easy_cleanup(p); }
  void operator()(curl_slist* p) const { curl_slist_free_all(p); }
};
template <typename T>
using CurlPtr = std::unique_ptr<T, CurlFree>;

template <typename T>
void setopt(CURL* easy, CURLoption option, T value) {
  const CURLcode rc = curl_easy_setopt(easy, option, value);
  TWB_CHECK(rc == CURLE_OK) << "curl option " << option << ": " << curl_easy_strerror(rc);
}

NetError mapError(CURLcode code);

// A curl_multi whose sockets and timers are those of an event loop.
class CurlMulti {
 public:
  using Results = std::vector<std::pair<CURL*, CURLcode>>;

  // `onDone` gets the transfers that have ended, and may do anything but destroy
  // this. The loop must outlive this.
  CurlMulti(EventLoop& loop, std::function<void(const Results&)> onDone);
  ~CurlMulti();  // all handles must have been removed
  CurlMulti(const CurlMulti&) = delete;
  CurlMulti& operator=(const CurlMulti&) = delete;

  CURLM* get() const { return multi_; }
  void reapFinished();

 private:
  static int onSocket(CURL*, curl_socket_t fd, int what, void* user, void*);
  static int onTimer(CURLM*, long ms, void* user);
  void drive(curl_socket_t fd, int mask);

  EventLoop& loop_;
  std::function<void(const Results&)> onDone_;
  CURLM* multi_ = nullptr;
  EventLoop::TimerId timer_ = 0;
};

std::unique_ptr<Stream> connectWithCurl(EventLoop& loop, const TransportConfig& config, const std::string& origin, StreamClient* client);

}  // namespace twb::net
