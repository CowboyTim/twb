#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#include "network/http_date.h"
#include "storage/record_log.h"
#include "url/url.h"

namespace twb::network {

// Remembers which hosts may only be reached over HTTPS (RFC 6797).
class HstsStore {
 public:
  // Kept in this file, or only in memory if the path is empty.
  explicit HstsStore(const std::string& path = "");

  // Takes a Strict-Transport-Security header. Call this only for responses that
  // came over HTTPS.
  void update(const url::Url& url, std::string_view header, Time now = currentTime());
  bool mustUpgrade(const url::Url& url, Time now = currentTime()) const;
  void clear();

 private:
  struct Entry {
    Time expires = 0;
    bool subdomains = false;
    template <typename V> void visit(V& v) { v(expires, subdomains); }
  };

  std::unordered_map<std::string, Entry> hosts_;
  std::unique_ptr<storage::RecordLog> log_;
};

}  // namespace twb::network
