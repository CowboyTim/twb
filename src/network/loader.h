#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/event_loop.h"
#include "net/transport.h"
#include "url/url.h"

namespace twb::network {

// Longer URLs fail. They would not fit in a message.
inline constexpr size_t kMaxUrlLength = 32 * 1024;

enum class LoadKind { Navigation, Image, Stylesheet };

struct Response {
  std::string url;
  int status = 0;
  std::string mimeType;
  std::string charset;
};

// Loads one resource: follows redirects, chooses request headers, determines
// the type, and withholds what the page may not have.
class Loader final : private net::TransportClient {
 public:
  // onResponse comes at most once, then any onBody, then one onEnd. The loader
  // may be destroyed from inside onEnd, but not from the others.
  class Delegate {
   public:
    virtual ~Delegate() = default;
    virtual void onResponse(const Response& response) = 0;
    virtual void onBody(std::span<const uint8_t> data) = 0;
    // `error` is empty if the response is complete.
    virtual void onEnd(const std::string& error, const std::string& detail) = 0;
  };

  // `page` is the document that wants this; none for navigations. The delegate
  // is never called from inside the constructor.
  Loader(EventLoop& loop, net::Transport& transport, LoadKind kind, url::Url url,
         std::optional<url::Url> page, Delegate* delegate);
  ~Loader() override;
  Loader(const Loader&) = delete;
  Loader& operator=(const Loader&) = delete;

  const url::Url& url() const { return url_; }  // the latest, after redirects
  const Response& response() const { return response_; }

  // A navigation stops after onResponse, until this gives it a new delegate for
  // the rest: the body so far, and if it has ended already, that.
  void release(Delegate* delegate);

  void pause() { transport_.pause(request_); }
  void resume() { transport_.resume(request_); }

 private:
  enum class Phase {
    Head,
    Sniffing,  // the type depends on the start of the body, kept in buffer_
    Held,      // waits for release(), with the body going to buffer_
    Body,
  };

  void onHead(const net::ResponseHead& head) override;
  void onData(std::span<const uint8_t> data) override;
  void onDone(net::NetError error, std::string_view detail) override;

  void send();
  std::vector<net::Header> requestHeaders() const;
  void followRedirect(std::string_view location);
  void sniff();
  bool decideType();
  void respond();
  void fail(const std::string& error, const std::string& detail);

  EventLoop& loop_;
  net::Transport& transport_;
  const LoadKind kind_;
  url::Url url_;
  const std::optional<url::Url> page_;
  Delegate* delegate_;

  net::Transport::RequestId request_ = 0;
  int redirects_ = 0;
  // How far the sites of all requests so far are from the page's.
  enum class Distance { SameOrigin, SameSite, CrossSite } distance_ = Distance::SameOrigin;

  Phase phase_ = Phase::Head;
  bool noSniff_ = false;
  Response response_;
  std::vector<uint8_t> buffer_;
  EventLoop::TimerId sniffTimer_ = 0;
  struct End {
    std::string error, detail;
  };
  std::optional<End> end_;  // while held
};

}  // namespace twb::network
