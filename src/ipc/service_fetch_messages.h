#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include "ipc/bytes.h"
#include "ipc/network_messages.h"
#include "ipc/request_body.h"

// The `fetch` events of service workers. A page process asks the browser process, which knows the worker in charge and
// starts it if need be; the worker host answers, and the browser passes the answer on without reading the heads and
// bodies. The browser asks by itself for the pages of tabs.
//
// The order of an answer: one ServiceFetchAnswer; if that is a Response, any ServiceFetchData, then one ServiceFetchEnd.
namespace twb::ipc {

inline constexpr size_t kMaxServiceFetchUrl = 16 * 1024;
inline constexpr size_t kMaxServiceFetchHead = 512 * 1024;  // of an encoded head
inline constexpr size_t kMaxServiceFetchPiece = 1024 * 1024;
inline constexpr uint32_t kServiceFetchWindow = 16;  // pieces that may be on their way without a ...Used
inline constexpr uint32_t kMaxServiceFetches = 1000;  // open at once, of one process

enum class ServiceFetchMode : uint8_t { NoCors, Cors, SameOrigin, Navigate, kLast = Navigate };

// The request as the event shows it, besides its address and body. Encoded in the messages.
struct ServiceFetchHead {
  std::string method = "GET";
  std::vector<HttpHeader> headers;
  ServiceFetchMode mode = ServiceFetchMode::NoCors;
  Credentials credentials = Credentials::Include;
  RedirectMode redirect = RedirectMode::Follow;
  CacheMode cacheMode = CacheMode::Normal;
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  std::string referrer;     // an address, or empty for none
  std::string destination;  // as Request.destination
  std::string integrity;
  bool isKeptAlive = false, isReload = false, isHistory = false;
  template <typename V> void visit(V& v) {
    v(method, headers, mode, credentials, redirect, cacheMode, referrerPolicy, referrer, destination, integrity, isKeptAlive, isReload, isHistory);
  }
};

enum class ServiceResponseType : uint8_t { Default, Basic, Cors, Opaque, OpaqueRedirect, kLast = OpaqueRedirect };

// What respondWith() was given. Encoded in the messages. All of it is here, also of an opaque response: the receiver
// keeps from scripts what they may not see.
struct ServiceResponseHead {
  ServiceResponseType type = ServiceResponseType::Default;
  std::string url;  // of the response; empty for one that a script has made
  uint16_t status = 200;
  std::string statusText;
  std::vector<HttpHeader> headers;
  bool isRedirected = false;
  std::string location;  // absolute, where an OpaqueRedirect leads
  template <typename V> void visit(V& v) { v(type, url, status, statusText, headers, isRedirected, location); }
};

enum class ServiceFetchResult : uint8_t {
  Network,   // the worker leaves it alone, or there is none: the sender loads it as usual
  Response,  // the head comes along
  Error,     // a network error
  kLast = Error
};

// ---- Page process to browser ----

// `request` is a number of the process, not used by any open fetch of it. With a frame, this is the page of that new
// document, and the browser finds the worker by the address; otherwise it is the one in charge of `document`.
struct StartServiceFetch {
  uint32_t document = 0, request = 0;
  uint32_t frame = 0;  // the number that the new document will have, or 0
  std::string url;     // with its fragment, which scripts of service workers may see
  Bytes head;          // an encoded ServiceFetchHead
  std::vector<RequestBody> body;  // at most one
  template <typename V> void visit(V& v) { v(document, request, frame, url, head, body); }
};
// Nothing more is wanted. Messages on their way may still come.
struct CancelServiceFetch {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};
// One ServiceFetchData has been used.
struct ServiceFetchUsed {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};

// ---- Worker host to browser, and browser to page process ----
//
// `number` is the event from a worker, and the request to a page.

struct ServiceFetchAnswer {
  uint32_t number = 0;
  ServiceFetchResult result = ServiceFetchResult::Network;
  Bytes head;  // for Response: an encoded ServiceResponseHead
  template <typename V> void visit(V& v) { v(number, result, head); }
};
struct ServiceFetchData {
  uint32_t number = 0;
  Bytes data;
  template <typename V> void visit(V& v) { v(number, data); }
};
struct ServiceFetchEnd {
  uint32_t number = 0;
  bool isOk = true;  // false: the body broke off
  template <typename V> void visit(V& v) { v(number, isOk); }
};

// ---- Browser to worker host ----

// Over with a ServiceWorkerEventDone, which comes after the end of the answer and of all that the event waits for.
struct ServiceWorkerFetch {
  uint32_t event = 0;
  std::string url;
  Bytes head;  // an encoded ServiceFetchHead
  std::vector<RequestBody> body;  // at most one
  std::string client, resultingClient, replacedClient;  // ids, or empty
  template <typename V> void visit(V& v) { v(event, url, head, body, client, resultingClient, replacedClient); }
};
// Nobody wants the answer any more. The event goes on to its ServiceWorkerEventDone.
struct StopServiceFetch {
  uint32_t event = 0;
  template <typename V> void visit(V& v) { v(event); }
};
struct ServicePieceUsed {
  uint32_t event = 0;
  template <typename V> void visit(V& v) { v(event); }
};

template <typename T>
concept ServiceFetchRequest = std::is_same_v<T, StartServiceFetch> || std::is_same_v<T, CancelServiceFetch> || std::is_same_v<T, ServiceFetchUsed> ||
                              std::is_same_v<T, ServiceFetchAnswer> || std::is_same_v<T, ServiceFetchData> || std::is_same_v<T, ServiceFetchEnd>;
template <typename T>
concept ServiceFetchNotice = std::is_same_v<T, ServiceFetchAnswer> || std::is_same_v<T, ServiceFetchData> || std::is_same_v<T, ServiceFetchEnd> ||
                             std::is_same_v<T, ServiceWorkerFetch> || std::is_same_v<T, StopServiceFetch> || std::is_same_v<T, ServicePieceUsed>;

}  // namespace twb::ipc
