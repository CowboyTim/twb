#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include "ipc/bytes.h"

// The Cache API (`caches`), between the browser process and renderers. The browser holds the caches of each origin,
// and decides what matches. What it needs for that it reads from an entry; the rest of an entry is only kept.
//
// Every call names the origin of the document or worker that makes it, which the browser checks: a page may be of
// any secure origin of the site of its tab, a worker host only of its own.
namespace twb::ipc {

using CacheId = uint32_t;  // of one cache; never used again in a session. Zero is none

inline constexpr size_t kMaxCacheName = 64 * 1024;             // bytes of UTF-16
inline constexpr size_t kMaxCacheHead = size_t{1} << 20;       // bytes of an encoded CachedHead or CacheQuery
inline constexpr size_t kMaxCacheBody = size_t{128} << 20;
inline constexpr size_t kMaxCachePut = 1000;                   // entries that go in together
inline constexpr size_t kMaxCacheList = size_t{16} << 20;      // bytes of an encoded list of names
inline constexpr size_t kMaxCacheOrigin = 1024;
inline constexpr size_t kCacheBatch = 16;                      // results that come without being asked for

struct CachedHeader {
  std::string name, value;  // the name in lower case
  template <typename V> void visit(V& v) { v(name, value); }
};
// What is asked for. `ignoresMethod` and the others are those of CacheQueryOptions.
struct CacheQuery {
  std::string url, method;  // without a fragment
  std::vector<CachedHeader> headers;
  bool ignoresSearch = false, ignoresMethod = false, ignoresVary = false;
  template <typename V> void visit(V& v) { v(url, method, headers, ignoresSearch, ignoresMethod, ignoresVary); }
};
// An entry, without its body. The browser matches by the fields of the request and by `vary`.
struct CachedHead {
  // The request:
  std::string url, method;  // the URL as the request has it, but without a fragment
  std::vector<CachedHeader> headers;
  std::string vary;  // the values of the header Vary of the response, with commas between them. Never `*`
  // Everything else about the request and the response, encoded by the renderer. The browser does not look into it.
  std::string details;
  template <typename V> void visit(V& v) { v(url, method, headers, vary, details); }
};

// ---- Renderer to browser ----
//
// `request` is a number of the process, which comes back in one CacheAnswer.

enum class CacheOp : uint8_t {
  Open,    // the cache with this name, which is made if there is none
  Has,     // whether there is one
  Delete,  // it is gone from the names. Who has it open can still use it
  Names,   // of all caches, in the order they were made
  Match,   // the first entry that matches: in `cache`; or if that is zero, in the one with this name, or in all in order
  MatchAll,  // the entries of `cache` that match, or all without a query
  Keys,      // the same, but only the heads
  Remove,    // removes the entries of `cache` that match
  kLast = Remove
};
struct CacheCall {
  uint32_t request = 0;
  std::string origin;
  CacheOp op = CacheOp::Open;
  CacheId cache = 0;
  std::vector<Bytes> name;   // at most one, as UTF-16
  std::vector<Bytes> query;  // at most one encoded CacheQuery
  template <typename V> void visit(V& v) { v(request, origin, op, cache, name, query); }
};
// One of `count` entries that go into the cache together, or not at all: as many of these messages come with the same
// request, one after the other. Each replaces what its request matches. Leads to one CacheAnswer after the last.
struct CachePut {
  uint32_t request = 0;
  std::string origin;
  CacheId cache = 0;
  uint32_t count = 1;
  Bytes head;  // an encoded CachedHead
  std::vector<Bytes> body;  // none if the response has no body, which is not the same as an empty one
  template <typename V> void visit(V& v) { v(request, origin, cache, count, head, body); }
};
// The renderer has taken kCacheBatch results of this request, and wants more.
struct MoreCached {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};
// The process has no object of this cache any more. Each Open that succeeded counts as one.
struct ReleaseCache {
  CacheId cache = 0;
  template <typename V> void visit(V& v) { v(cache); }
};

// ---- Browser to renderer ----

// A result of Match, MatchAll or Keys. They come in order, before the CacheAnswer. After every kCacheBatch of them the
// browser waits for a MoreCached, as each may hold a file descriptor.
struct CacheFound {
  uint32_t request = 0;
  Bytes head;               // an encoded CachedHead
  std::vector<Bytes> body;  // none for Keys, or if the response has none
  template <typename V> void visit(V& v) { v(request, head, body); }
};
enum class CacheError : uint8_t {
  None,
  Quota,    // QuotaExceededError
  Gone,     // the storage was cleared: UnknownError
  Failed,   // it cannot be read or written: UnknownError
  Invalid,  // two entries of one CachePut match each other: InvalidStateError
  kLast = Invalid
};
struct CacheAnswer {
  uint32_t request = 0;
  CacheError error = CacheError::None;
  bool value = false;  // of Has, Delete and Remove: whether there was one
  CacheId cache = 0;   // of Open
  Bytes names;         // of Names: an encoded std::vector<std::string>, each as UTF-16
  template <typename V> void visit(V& v) { v(request, error, value, cache, names); }
};

template <typename T>
concept CacheRequest = std::is_same_v<T, CacheCall> || std::is_same_v<T, CachePut> || std::is_same_v<T, MoreCached> || std::is_same_v<T, ReleaseCache>;
template <typename T>
concept CacheNotice = std::is_same_v<T, CacheFound> || std::is_same_v<T, CacheAnswer>;

}  // namespace twb::ipc
