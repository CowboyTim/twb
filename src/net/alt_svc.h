#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace twb::net {

struct AltService {
  std::string protocol;  // ALPN id, e.g. "h3"
  std::string host;      // empty means the origin's own host
  uint16_t port = 0;
  std::chrono::seconds maxAge{86400};
};

struct AltSvcHeader {
  bool clear = false;
  std::vector<AltService> services;
};

// Parses an Alt-Svc field value (RFC 7838). Returns nullopt if it is malformed.
std::optional<AltSvcHeader> parseAltSvc(std::string_view value);

// Remembers which origins offer HTTP/3.
//
// Only an alternative on the origin's own host and port counts. Others are
// ignored: they are rare, and would send traffic to a different endpoint.
class AltSvcCache {
 public:
  using Clock = std::chrono::steady_clock;

  // Call only for responses that arrived over verified TLS.
  void update(const std::string& origin, uint16_t originPort, std::string_view headerValue,
              Clock::time_point now);
  // HTTP/3 to this origin failed; avoids it for a while.
  void markBroken(const std::string& origin, Clock::time_point now);
  bool supportsHttp3(const std::string& origin, Clock::time_point now) const;

 private:
  struct Entry {
    Clock::time_point expires{};
    Clock::time_point brokenUntil{};
  };
  std::unordered_map<std::string, Entry> entries_;
};

}  // namespace twb::net
