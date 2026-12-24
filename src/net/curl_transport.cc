#include <curl/curl.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <unordered_map>

#include "base/log.h"
#include "base/strings.h"
#include "net/alt_svc.h"
#include "net/transport.h"

namespace twb::net {
namespace {

struct CurlFree {
  void operator()(char* p) const { curl_free(p); }
  void operator()(CURLU* p) const { curl_url_cleanup(p); }
  void operator()(CURL* p) const { curl_easy_cleanup(p); }
  void operator()(curl_slist* p) const { curl_slist_free_all(p); }
};
template <typename T>
using CurlPtr = std::unique_ptr<T, CurlFree>;

void globalInit() {
  static const bool once = [] {
    TWB_CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    const auto* info = curl_version_info(CURLVERSION_NOW);
    TWB_CHECK((info->features & CURL_VERSION_HTTP2) && (info->features & CURL_VERSION_HTTP3))
        << "libcurl lacks HTTP/2 or HTTP/3: " << curl_version();
    return true;
  }();
  (void)once;
}

std::string systemCaFile() {
  for (const char* path : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                           "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem"}) {
    if (::access(path, R_OK) == 0) return path;
  }
  TWB_LOG(Error) << "no system certificate bundle found; HTTPS will fail";
  return "/nonexistent";
}

struct Origin {
  bool https = false;
  uint16_t port = 0;
  std::string key;
};

// Uses curl's own URL parser, so that the origin is the one curl connects to.
NetError parseOrigin(const std::string& url, Origin& out) {
  CurlPtr<CURLU> u(curl_url());
  if (!u || curl_url_set(u.get(), CURLUPART_URL, url.c_str(), CURLU_NON_SUPPORT_SCHEME)) {
    return NetError::InvalidRequest;
  }
  const auto get = [&](CURLUPart part, unsigned flags) {
    char* raw = nullptr;
    curl_url_get(u.get(), part, &raw, flags);
    CurlPtr<char> owned(raw);
    return std::string(raw ? raw : "");
  };
  const std::string scheme = get(CURLUPART_SCHEME, 0);
  if (scheme != "http" && scheme != "https") return NetError::UnsupportedScheme;
  const std::string port = get(CURLUPART_PORT, CURLU_DEFAULT_PORT);
  std::from_chars(port.data(), port.data() + port.size(), out.port);
  out.https = scheme == "https";
  out.key = scheme + "://" + toAsciiLower(get(CURLUPART_HOST, 0)) + ":" + port;
  return NetError::Ok;
}

bool isValid(const Request& r) {
  // NUL would silently shorten the URL; CR and LF would inject headers.
  constexpr std::string_view kForbidden("\0\r\n", 3);
  return isHttpToken(r.method) && !equalsIgnoreAsciiCase(r.method, "CONNECT") &&
         r.url.find_first_of(kForbidden) == std::string::npos &&
         std::all_of(r.headers.begin(), r.headers.end(), [&](const Header& h) {
           return isHttpToken(h.name) && h.value.find_first_of(kForbidden) == std::string::npos;
         });
}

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

HttpVersion mapVersion(CURL* easy) {
  long v = 0;
  curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &v);
  switch (v) {
    case CURL_HTTP_VERSION_1_0:
      return HttpVersion::Http1_0;
    case CURL_HTTP_VERSION_1_1:
      return HttpVersion::Http1_1;
    case CURL_HTTP_VERSION_2_0:
      return HttpVersion::Http2;
    case CURL_HTTP_VERSION_3:
      return HttpVersion::Http3;
    default:
      return HttpVersion::Unknown;
  }
}

template <typename T>
void setopt(CURL* easy, CURLoption option, T value) {
  const CURLcode rc = curl_easy_setopt(easy, option, value);
  TWB_CHECK(rc == CURLE_OK) << "curl option " << option << ": " << curl_easy_strerror(rc);
}

class CurlTransport final : public Transport {
 public:
  CurlTransport(EventLoop& loop, TransportConfig config)
      : loop_(loop), config_(std::move(config)) {
    globalInit();
    if (config_.caFile.empty()) config_.caFile = systemCaFile();
    multi_ = curl_multi_init();
    TWB_CHECK(multi_);
    curl_multi_setopt(multi_, CURLMOPT_SOCKETFUNCTION, &CurlTransport::onSocket);
    curl_multi_setopt(multi_, CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(multi_, CURLMOPT_TIMERFUNCTION, &CurlTransport::onTimer);
    curl_multi_setopt(multi_, CURLMOPT_TIMERDATA, this);
    // Same limits as other browsers, so servers see familiar behaviour.
    curl_multi_setopt(multi_, CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
    curl_multi_setopt(multi_, CURLMOPT_MAX_TOTAL_CONNECTIONS, 256L);
  }

  ~CurlTransport() override {
    for (auto& [id, t] : transfers_) {
      t->client = nullptr;
      if (t->added) curl_multi_remove_handle(multi_, t->easy.get());
    }
    transfers_.clear();
    curl_multi_cleanup(multi_);
    loop_.cancelTimer(timer_);
  }

  RequestId start(Request request, TransportClient* client) override {
    const RequestId id = nextId_++;
    auto t = std::make_unique<Transfer>();
    t->owner = this;
    t->id = id;
    t->client = client;
    t->request = std::move(request);
    transfers_.emplace(id, std::move(t));
    // curl forbids adding handles from inside its callbacks.
    defer([this, id] { begin(id); });
    return id;
  }

  void cancel(RequestId id) override {
    Transfer* t = find(id);
    if (!t) return;
    t->client = nullptr;
    defer([this, id] { remove(id); });
  }

  void pause(RequestId id) override {
    if (Transfer* t = find(id)) t->paused = true;  // applied on the next onWrite
  }

  void resume(RequestId id) override {
    Transfer* t = find(id);
    if (!t || !t->paused) return;
    t->paused = false;
    defer([this, id] {
      Transfer* r = find(id);
      if (!r || !r->curlPaused || r->paused) return;
      r->curlPaused = false;
      curl_easy_pause(r->easy.get(), CURLPAUSE_CONT);
      reapFinished();
    });
  }

 private:
  struct Transfer {
    CurlTransport* owner = nullptr;
    RequestId id = 0;
    TransportClient* client = nullptr;  // null once cancelled
    Request request;
    Origin origin;
    CurlPtr<curl_slist> headers;
    CurlPtr<CURL> easy;
    ResponseHead head;
    char error[CURL_ERROR_SIZE] = {};
    bool added = false;
    bool triedHttp3 = false;
    bool headSent = false;
    bool paused = false;      // what the client asked for
    bool curlPaused = false;  // what curl has been told
  };

  Transfer* find(RequestId id) {
    const auto it = transfers_.find(id);
    return it == transfers_.end() ? nullptr : it->second.get();
  }

  // Posts a task that is dropped if this transport is gone by then.
  void defer(EventLoop::Task task) {
    loop_.post([alive = std::weak_ptr<int>(alive_), task = std::move(task)] {
      if (!alive.expired()) task();
    });
  }

  void begin(RequestId id) {
    Transfer* t = find(id);
    if (!t || !t->client) return;
    NetError error = isValid(t->request) ? NetError::Ok : NetError::InvalidRequest;
    if (error == NetError::Ok) error = parseOrigin(t->request.url, t->origin);
    if (error != NetError::Ok) return finish(id, error, toString(error));

    t->easy.reset(curl_easy_init());
    TWB_CHECK(t->easy);
    configure(*t);
    const CURLMcode rc = curl_multi_add_handle(multi_, t->easy.get());
    TWB_CHECK(rc == CURLM_OK) << curl_multi_strerror(rc);
    t->added = true;
  }

  void configure(Transfer& t) {
    CURL* e = t.easy.get();
    const Request& r = t.request;
    setopt(e, CURLOPT_URL, r.url.c_str());
    // Callers have normalised the URL already, by the rules of the web.
    setopt(e, CURLOPT_PATH_AS_IS, 1L);
    setopt(e, CURLOPT_PROTOCOLS_STR, "http,https");
    setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
    setopt(e, CURLOPT_NOSIGNAL, 1L);
    setopt(e, CURLOPT_PRIVATE, &t);
    setopt(e, CURLOPT_ERRORBUFFER, t.error);
    setopt(e, CURLOPT_CAINFO, config_.caFile.c_str());
    setopt(e, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    setopt(e, CURLOPT_USERAGENT, config_.userAgent.c_str());
    setopt(e, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(config_.connectTimeout.count()));
    setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);
    setopt(e, CURLOPT_LOW_SPEED_TIME,
           static_cast<long>(std::chrono::ceil<std::chrono::seconds>(config_.idleTimeout).count()));
    // Wait for a connection being set up if it might be shared.
    setopt(e, CURLOPT_PIPEWAIT, 1L);
    // Proxies on plain HTTP have been known to damage newer encodings.
    setopt(e, CURLOPT_ACCEPT_ENCODING, t.origin.https ? "" : "gzip, deflate");
    setopt(e, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    setopt(e, CURLOPT_HEADERFUNCTION, &CurlTransport::onHeader);
    setopt(e, CURLOPT_HEADERDATA, &t);
    setopt(e, CURLOPT_WRITEFUNCTION, &CurlTransport::onWrite);
    setopt(e, CURLOPT_WRITEDATA, &t);

    long version = CURL_HTTP_VERSION_2TLS;
    switch (r.version) {
      case VersionPolicy::Auto:
        if (t.origin.https && altSvc_.supportsHttp3(t.origin.key, AltSvcCache::Clock::now())) {
          t.triedHttp3 = true;
          version = CURL_HTTP_VERSION_3;  // races HTTP/3 against a TCP fallback
        }
        break;
      case VersionPolicy::Http1Only:
        version = CURL_HTTP_VERSION_1_1;
        break;
      case VersionPolicy::Http2:
        break;
      case VersionPolicy::Http3Only:
        version = CURL_HTTP_VERSION_3ONLY;
        break;
    }
    setopt(e, CURLOPT_HTTP_VERSION, version);

    if (r.method == "HEAD") {
      setopt(e, CURLOPT_NOBODY, 1L);
    } else {
      if (!r.body.empty() || r.method == "POST") {
        setopt(e, CURLOPT_POST, 1L);
        setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(r.body.size()));
        setopt(e, CURLOPT_POSTFIELDS, r.body.data());  // not copied; t owns it
      }
      setopt(e, CURLOPT_CUSTOMREQUEST, r.method.c_str());
    }

    bool hasContentType = false;
    const auto append = [&](const std::string& line) {
      curl_slist* list = curl_slist_append(t.headers.get(), line.c_str());
      TWB_CHECK(list);
      if (!t.headers) t.headers.reset(list);
    };
    for (const Header& h : r.headers) {
      hasContentType |= equalsIgnoreAsciiCase(h.name, "Content-Type");
      // curl's syntax for a header with an empty value is "Name;".
      append(trimHttpSpace(h.value).empty() ? h.name + ";" : h.name + ": " + h.value);
    }
    // "Name:" removes a header that curl would otherwise add on its own.
    if (!hasContentType) append("Content-Type:");
    append("Expect:");
    setopt(e, CURLOPT_HTTPHEADER, t.headers.get());
  }

  static size_t onHeader(char* data, size_t, size_t size, void* user) {
    auto& t = *static_cast<Transfer*>(user);
    if (!t.client) return CURL_WRITEFUNC_ERROR;
    if (t.headSent) return size;  // trailers
    std::string_view line(data, size);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);

    if (line.starts_with("HTTP/")) {
      t.head = {};
      // "HTTP/1.1 404 Not Found"
      const size_t code = line.find(' ');
      const size_t reason = code == std::string_view::npos ? code : line.find(' ', code + 1);
      if (reason != std::string_view::npos) t.head.reason = trimHttpSpace(line.substr(reason));
      return size;
    }
    if (!line.empty()) {
      const size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        t.head.headers.push_back({std::string(line.substr(0, colon)),
                                  std::string(trimHttpSpace(line.substr(colon + 1)))});
      }
      return size;
    }
    long status = 0;
    curl_easy_getinfo(t.easy.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200) return size;  // interim response, the real one follows
    t.head.status = static_cast<int>(status);
    t.head.version = mapVersion(t.easy.get());
    t.owner->noteAltSvc(t);
    t.headSent = true;
    t.client->onHead(t.head);
    return t.client ? size : static_cast<size_t>(CURL_WRITEFUNC_ERROR);
  }

  static size_t onWrite(char* data, size_t, size_t size, void* user) {
    auto& t = *static_cast<Transfer*>(user);
    if (!t.client) return CURL_WRITEFUNC_ERROR;
    if (t.paused) {
      t.curlPaused = true;
      return CURL_WRITEFUNC_PAUSE;  // curl hands over the same data again later
    }
    t.client->onData({reinterpret_cast<const uint8_t*>(data), size});
    return t.client ? size : static_cast<size_t>(CURL_WRITEFUNC_ERROR);
  }

  void noteAltSvc(const Transfer& t) {
    if (!t.origin.https) return;
    const auto now = AltSvcCache::Clock::now();
    if (const std::string* value = t.head.find("alt-svc")) {
      altSvc_.update(t.origin.key, t.origin.port, *value, now);
    }
    long newConnections = 0;
    curl_easy_getinfo(t.easy.get(), CURLINFO_NUM_CONNECTS, &newConnections);
    // On a reused connection HTTP/3 was never attempted.
    if (t.triedHttp3 && newConnections > 0 && t.head.version != HttpVersion::Http3) {
      altSvc_.markBroken(t.origin.key, now);
    }
  }

  static int onSocket(CURL*, curl_socket_t fd, int what, void* user, void*) {
    auto& self = *static_cast<CurlTransport*>(user);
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

  static int onTimer(CURLM*, long ms, void* user) {
    auto& self = *static_cast<CurlTransport*>(user);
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

  void drive(curl_socket_t fd, int mask) {
    int running = 0;
    const CURLMcode rc = curl_multi_socket_action(multi_, fd, mask, &running);
    TWB_CHECK(rc == CURLM_OK) << curl_multi_strerror(rc);
    reapFinished();
  }

  void reapFinished() {
    // Collected first: finish() runs client code and frees handles.
    std::vector<std::pair<RequestId, CURLcode>> done;
    int left = 0;
    while (CURLMsg* msg = curl_multi_info_read(multi_, &left)) {
      if (msg->msg != CURLMSG_DONE) continue;
      Transfer* t = nullptr;
      curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &t);
      done.emplace_back(t->id, msg->data.result);
    }
    for (const auto& [id, code] : done) {
      const Transfer* t = find(id);
      if (!t) continue;
      if (code == CURLE_OK && !t->headSent) {
        // curl accepts a connection that closes in the middle of the head.
        finish(id, NetError::Truncated, "connection closed before the response head ended");
        continue;
      }
      const std::string detail =
          code == CURLE_OK ? "" : t->error[0] ? t->error : curl_easy_strerror(code);
      finish(id, mapError(code), detail);
    }
  }

  void finish(RequestId id, NetError error, std::string_view detail) {
    TransportClient* client = find(id)->client;
    remove(id);
    if (client) client->onDone(error, detail);
  }

  void remove(RequestId id) {
    const auto it = transfers_.find(id);
    if (it == transfers_.end()) return;
    if (it->second->added) curl_multi_remove_handle(multi_, it->second->easy.get());
    transfers_.erase(it);
  }

  EventLoop& loop_;
  TransportConfig config_;
  CURLM* multi_ = nullptr;
  EventLoop::TimerId timer_ = 0;
  RequestId nextId_ = 1;
  std::unordered_map<RequestId, std::unique_ptr<Transfer>> transfers_;
  AltSvcCache altSvc_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace

const std::string* ResponseHead::find(std::string_view name) const {
  const auto it = std::find_if(headers.begin(), headers.end(), [&](const Header& h) {
    return equalsIgnoreAsciiCase(h.name, name);
  });
  return it == headers.end() ? nullptr : &it->value;
}

const char* toString(HttpVersion v) {
  switch (v) {
    case HttpVersion::Unknown: return "HTTP/?";
    case HttpVersion::Http1_0: return "HTTP/1.0";
    case HttpVersion::Http1_1: return "HTTP/1.1";
    case HttpVersion::Http2: return "HTTP/2";
    case HttpVersion::Http3: return "HTTP/3";
  }
  return "?";
}

const char* toString(NetError e) {
  switch (e) {
    case NetError::Ok: return "ok";
    case NetError::InvalidRequest: return "invalid request";
    case NetError::UnsupportedScheme: return "unsupported scheme";
    case NetError::NameNotResolved: return "name not resolved";
    case NetError::ConnectionFailed: return "connection failed";
    case NetError::CertificateInvalid: return "certificate invalid";
    case NetError::TlsFailed: return "TLS failed";
    case NetError::Timeout: return "timeout";
    case NetError::Truncated: return "response truncated";
    case NetError::Protocol: return "protocol error";
    case NetError::Internal: return "internal error";
  }
  return "?";
}

std::unique_ptr<Transport> createCurlTransport(EventLoop& loop, TransportConfig config) {
  return std::make_unique<CurlTransport>(loop, std::move(config));
}

}  // namespace twb::net
