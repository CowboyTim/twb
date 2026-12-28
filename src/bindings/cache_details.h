#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ipc/bytes.h"
#include "ipc/cache_messages.h"

// What the browser does not need of a cached entry, kept as CachedHead::details: the parts of the Response and of the
// Request that a page can see. The browser keeps the bytes as they are, between versions of TWB, so the format starts
// with a version. Decoding reads it as hostile input: anything wrong gives nothing.
namespace twb::bindings {

// Version 1 has the fields of CacheDetails; version 2 adds those of HiddenDetails, and then the destination and the
// navigation flags of the Request, after them.
inline constexpr uint8_t kCacheDetailsVersion = 2;

// What an opaque response hides from its script, and what a cached one must keep for the page that matches it: its real
// address, status, headers and redirect target, which the script never sees (see OpaqueHold in objects.h). Only there
// if `isHeld`; a record of version 1 has none.
struct HiddenDetails {
  bool isHeld = false;
  std::string url, statusText, location;
  uint32_t status = 0;
  bool redirected = false;
  std::vector<ipc::CachedHeader> headers;

  template <typename V>
  void visit(V& v) {
    v(isHeld, url, statusText, location, status, redirected, headers);
  }
};

struct CacheDetails {
  // The Response:
  std::string type = "default", url, statusText;
  uint32_t status = 200;
  bool redirected = false;
  std::vector<ipc::CachedHeader> headers;  // the ones the response has, in order, names in lower case
  // The Request, as far as it can be seen again:
  std::string mode = "cors", credentials = "same-origin", cache = "default", redirect = "follow";
  std::string referrer = "about:client", referrerPolicy, integrity;
  bool keepalive = false;
  // Only with version 2; see HiddenDetails. Not visited with the rest.
  HiddenDetails hidden;
  // Only with version 2: what the Request had as a fetch event's request, which a script sees again in cache.keys(). A
  // record of version 1 has the defaults.
  std::string destination;
  bool isReload = false, isHistory = false;

  template <typename V>
  void visit(V& v) {
    v(type, url, statusText, status, redirected, headers, mode, credentials, cache, redirect, referrer, referrerPolicy, integrity,
      keepalive);
  }
};

// The encoded form, for CachedHead::details. Empty if it is larger than the limit that the messages allow.
std::string encodeCacheDetails(const CacheDetails& details);
// Nothing if the bytes are not a valid record of this version, or are longer than a head may be.
std::optional<CacheDetails> decodeCacheDetails(std::string_view bytes);

// The encoded CacheQuery of a match, as CacheCall::query carries it. Empty if it is too large.
std::string encodeCacheQuery(const ipc::CacheQuery& query);
// The same, read from a message of the renderer; nothing if it is not valid.
std::optional<ipc::CacheQuery> decodeCacheQuery(std::string_view bytes);

}  // namespace twb::bindings
