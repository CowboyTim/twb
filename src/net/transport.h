#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/content.h"
#include "base/event_loop.h"

namespace twb::net {

enum class HttpVersion { Unknown, Http1_0, Http1_1, Http2, Http3 };

enum class VersionPolicy {
  Auto,       // HTTP/2 or 1.1, and HTTP/3 where the origin has advertised it
  Http1Only,
  Http2,      // or HTTP/1.1, if the server lacks HTTP/2 or such a connection is open
  Http3Only,  // no fallback
};

enum class NetError {
  Ok,
  InvalidRequest,
  UnsupportedScheme,
  NameNotResolved,
  ConnectionFailed,
  CertificateInvalid,
  TlsFailed,
  Timeout,
  Truncated,  // the connection ended before the response did
  Protocol,   // malformed or reset response
  Internal,
};

struct Header {
  std::string name;
  std::string value;
};

struct Request {
  std::string method = "GET";
  std::string url;
  std::vector<Header> headers;
  Content body;
  VersionPolicy version = VersionPolicy::Auto;
};

struct ResponseHead {
  int status = 0;
  HttpVersion version = HttpVersion::Unknown;
  std::vector<Header> headers;  // in order, duplicates kept
  std::string reason = {};  // the text after the status; HTTP/2 and later have none

  // First header with this name (case-insensitive), or null.
  const std::string* find(std::string_view name) const;
};

const char* toString(HttpVersion v);
const char* toString(NetError e);

// Receives one response. onSent may tell before it how much of the body is on its way. onHead comes at most once, then any onData, then
// exactly one onDone, unless the request is cancelled. After cancel() returns
// there are no more calls. Calling any Transport method from here is allowed,
// except destroying the Transport.
class TransportClient {
 public:
  virtual ~TransportClient() = default;
  virtual void onSent(uint64_t /*bytes*/) {}
  virtual void onHead(const ResponseHead& head) = 0;
  // Content-Encoding has already been decoded.
  virtual void onData(std::span<const uint8_t> data) = 0;
  virtual void onDone(NetError error, std::string_view detail) = 0;
};

// Bytes both ways, once connected. Destroying it ends the connection, which is
// allowed from inside of the client's functions.
class Stream {
 public:
  virtual ~Stream() = default;
  // Goes out in order, as soon as there is room.
  virtual void write(std::string bytes) = 0;
  // As for a Transport.
  virtual void pause() = 0;
  virtual void resume() = 0;
};

// onClosed comes last and at most once. An orderly end is NetError::Ok.
class StreamClient {
 public:
  virtual ~StreamClient() = default;
  virtual void onConnected() = 0;
  virtual void onBytes(std::span<const uint8_t> bytes) = 0;
  virtual void onWritten(size_t bytes) = 0;
  virtual void onClosed(NetError error, std::string_view detail) = 0;
};

// Moves single HTTP exchanges over the wire. It has no opinion on redirects,
// cookies, caching or origins; those belong to the layers above.
class Transport {
 public:
  using RequestId = uint64_t;

  virtual ~Transport() = default;

  // The client must outlive the request. It is never called from inside start().
  virtual RequestId start(Request request, TransportClient* client) = 0;
  virtual void cancel(RequestId id) = 0;
  // Stops and restarts onData, letting the peer's flow control take effect. A
  // small amount of data already in progress may still arrive after pause().
  virtual void pause(RequestId id) = 0;
  virtual void resume(RequestId id) = 0;

  // A connection of its own for something other than HTTP, with TLS if the origin is
  // one of https. The client must outlive it, and is never called from inside of this.
  virtual std::unique_ptr<Stream> connect(const std::string& origin, StreamClient* client) = 0;
};

struct TransportConfig {
  std::string caFile;  // empty: the system's certificate bundle
  std::string userAgent = "TWB/0.1";
  std::chrono::milliseconds connectTimeout{30000};
  // Longest time without receiving anything. Paused requests are exempt.
  // Whole seconds, rounded up. curl averages over a few seconds, so expect it to
  // take about 6 s longer.
  std::chrono::milliseconds idleTimeout{60000};
};

// Uses libcurl. All calls and callbacks happen on the loop's thread, and the
// loop must outlive the transport.
std::unique_ptr<Transport> createCurlTransport(EventLoop& loop, TransportConfig config);

}  // namespace twb::net
