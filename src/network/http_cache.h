#pragma once

#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "net/transport.h"
#include "network/http_date.h"
#include "storage/record_log.h"

namespace twb::network {

struct CacheHeader {
  std::string name, value;
  template <typename V> void visit(V& v) { v(name, value); }
};

// A stored response, without its body.
struct CacheEntry {
  int32_t status = 0;
  std::vector<CacheHeader> headers;
  std::vector<CacheHeader> varying;  // the request headers named by Vary, as they were
  Time requested = 0, received = 0;
  Time lastUsed = 0;
  uint64_t bodyId = 0;
  uint64_t bodySize = 0;
  uint32_t bodyCrc = 0;
  template <typename V> void visit(V& v) {
    v(status, headers, varying, requested, received, lastUsed, bodyId, bodySize, bodyCrc);
  }
};

// Keeps responses, dropping those not used for longest when there are too many.
// The rules on when to use them are below. What was read before is kept in
// memory by the system, so there is no other cache on top of the files.
class HttpCache {
 public:
  using Body = std::shared_ptr<const std::vector<uint8_t>>;

  static constexpr size_t kMaxBody = 16u << 20;

  // Kept in this directory, which must exist, or in memory if it is empty.
  HttpCache(std::string directory, uint64_t maxBytes);

  // The entry stays valid until the next change to the cache.
  const CacheEntry* find(const std::string& key) const;
  // Null if it was lost or damaged; the entry is gone then.
  Body body(const std::string& key);
  void store(const std::string& key, CacheEntry entry, std::vector<uint8_t> body);
  // Replaces the headers and times.
  void update(const std::string& key, CacheEntry entry);
  void touch(const std::string& key, Time now);
  void remove(const std::string& key);
  void clear();
  uint64_t totalBytes() const { return total_; }

 private:
  struct Item {
    CacheEntry entry;
    Body body;  // if there is no directory
    std::list<std::string>::iterator position;
  };

  std::string pathOf(uint64_t id) const;
  void save(const std::string& key, const CacheEntry& e);
  void shrink();
  static uint64_t costOf(const std::string& key, const CacheEntry& e);

  const std::string directory_;
  const uint64_t maxBytes_;
  uint64_t total_ = 0;
  uint64_t nextBody_ = 1;
  std::unordered_map<std::string, Item> items_;
  std::list<std::string> order_;  // the one used last comes last
  std::unique_ptr<storage::RecordLog> index_;
};

// ---- The rules of RFC 9111, for a cache that serves one user ----

// Whether to keep the response to a GET request.
bool isStorable(const net::ResponseHead& head);
CacheEntry makeEntry(const net::Request& request, const net::ResponseHead& head, Time requested, Time received);
// Whether a request like this one would have got this response.
bool matchesVary(const CacheEntry& entry, const net::Request& request);
bool isFresh(const CacheEntry& entry, Time now);
// Adds the headers that ask whether the entry is still right. Returns false if
// it has nothing to ask with.
bool addValidators(const CacheEntry& entry, net::Request& request);
// Applies a 304 response to the entry it confirms.
void refresh(CacheEntry& entry, const net::ResponseHead& notModified, Time requested, Time received);

}  // namespace twb::network
