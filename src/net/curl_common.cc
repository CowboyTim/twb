#include "net/curl_common.h"

#include <sys/epoll.h>

#include <utility>
#include <vector>

namespace twb::net {

NetError mapError(CURLcode code) {
  switch (code) {
    case CURLE_OK:
      return NetError::Ok;
    case CURLE_URL_MALFORMAT:
      return NetError::InvalidRequest;
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
      return NetError::NameNotResolved;
    case CURLE_COULDNT_CONNECT:
    case CURLE_QUIC_CONNECT_ERROR:
      return NetError::ConnectionFailed;
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
      return NetError::CertificateInvalid;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CIPHER:
      return NetError::TlsFailed;
    case CURLE_OPERATION_TIMEDOUT:
      return NetError::Timeout;
    case CURLE_PARTIAL_FILE:
      return NetError::Truncated;
    case CURLE_UNSUPPORTED_PROTOCOL:  // an HTTP/0.9 reply; begin() checked the scheme
    case CURLE_GOT_NOTHING:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_WEIRD_SERVER_REPLY:
    case CURLE_BAD_CONTENT_ENCODING:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_HTTP3:
      return NetError::Protocol;
    default:
      return NetError::Internal;
  }
}

CurlMulti::CurlMulti(EventLoop& loop, std::function<void(const Results&)> onDone) : loop_(loop), onDone_(std::move(onDone)), multi_(curl_multi_init()) {
  TWB_CHECK(multi_);
  curl_multi_setopt(multi_, CURLMOPT_SOCKETFUNCTION, &CurlMulti::onSocket);
  curl_multi_setopt(multi_, CURLMOPT_SOCKETDATA, this);
  curl_multi_setopt(multi_, CURLMOPT_TIMERFUNCTION, &CurlMulti::onTimer);
  curl_multi_setopt(multi_, CURLMOPT_TIMERDATA, this);
}

CurlMulti::~CurlMulti() {
  curl_multi_cleanup(multi_);
  loop_.cancelTimer(timer_);
}

int CurlMulti::onSocket(CURL*, curl_socket_t fd, int what, void* user, void*) {
  auto& self = *static_cast<CurlMulti*>(user);
  if (what == CURL_POLL_REMOVE) {
    self.loop_.unwatch(fd);
    return 0;
  }
  uint32_t events = 0;
  if (what & CURL_POLL_IN) events |= EPOLLIN;
  if (what & CURL_POLL_OUT) events |= EPOLLOUT;
  self.loop_.watch(fd, events, [&self, fd](uint32_t got) {
    int mask = 0;
    if (got & EPOLLIN) mask |= CURL_CSELECT_IN;
    if (got & EPOLLOUT) mask |= CURL_CSELECT_OUT;
    if (got & (EPOLLERR | EPOLLHUP)) mask |= CURL_CSELECT_ERR;
    self.drive(fd, mask);
  });
  return 0;
}

int CurlMulti::onTimer(CURLM*, long ms, void* user) {
  auto& self = *static_cast<CurlMulti*>(user);
  self.loop_.cancelTimer(self.timer_);
  self.timer_ = 0;
  if (ms >= 0) {
    self.timer_ = self.loop_.addTimer(std::chrono::milliseconds(ms), [&self] {
      self.timer_ = 0;
      self.drive(CURL_SOCKET_TIMEOUT, 0);
    });
  }
  return 0;
}

void CurlMulti::drive(curl_socket_t fd, int mask) {
  int running = 0;
  const CURLMcode rc = curl_multi_socket_action(multi_, fd, mask, &running);
  TWB_CHECK(rc == CURLM_OK) << curl_multi_strerror(rc);
  reapFinished();
}

void CurlMulti::reapFinished() {
  // Collected first, as the owner may free handles.
  Results done;
  int left = 0;
  while (CURLMsg* msg = curl_multi_info_read(multi_, &left)) {
    if (msg->msg == CURLMSG_DONE) done.emplace_back(msg->easy_handle, msg->data.result);
  }
  if (!done.empty()) onDone_(done);
}

}  // namespace twb::net
