#include "bindings/cache_details.h"

#include <span>

#include "ipc/serialize.h"

namespace twb::bindings {

namespace {

std::string bytesOf(const std::vector<uint8_t>& v) {
  return std::string(reinterpret_cast<const char*>(v.data()), v.size());
}

}  // namespace

std::string encodeCacheDetails(const CacheDetails& details) {
  ipc::Writer w;
  uint8_t version = kCacheDetailsVersion;
  CacheDetails copy = details;
  w(version, copy, copy.hidden, copy.destination, copy.isReload, copy.isHistory);
  if (w.bytes.size() > ipc::kMaxCacheHead) return {};
  return bytesOf(w.bytes);
}

std::optional<CacheDetails> decodeCacheDetails(std::string_view bytes) {
  if (bytes.size() > ipc::kMaxCacheHead) return std::nullopt;
  const auto* data = reinterpret_cast<const uint8_t*>(bytes.data());
  ipc::Reader r(std::span<const uint8_t>(data, bytes.size()));
  uint8_t version = 0;
  CacheDetails details;
  r(version);
  // Records of version 1 are read as they were written, with nothing hidden.
  if (version == 1) {
    r(details);
  } else if (version == kCacheDetailsVersion) {
    r(details, details.hidden, details.destination, details.isReload, details.isHistory);
  } else {
    return std::nullopt;
  }
  if (!r.finished()) return std::nullopt;
  // A status is between 0 and 999 in what the page can make; anything else is damage.
  if (details.status > 999 || details.hidden.status > 999) return std::nullopt;
  return details;
}

std::string encodeCacheQuery(const ipc::CacheQuery& query) {
  ipc::Writer w;
  ipc::CacheQuery copy = query;
  w(copy);
  if (w.bytes.size() > ipc::kMaxCacheHead) return {};
  return bytesOf(w.bytes);
}

std::optional<ipc::CacheQuery> decodeCacheQuery(std::string_view bytes) {
  if (bytes.size() > ipc::kMaxCacheHead) return std::nullopt;
  const auto* data = reinterpret_cast<const uint8_t*>(bytes.data());
  ipc::Reader r(std::span<const uint8_t>(data, bytes.size()));
  ipc::CacheQuery query;
  r(query);
  if (!r.finished()) return std::nullopt;
  return query;
}

}  // namespace twb::bindings
