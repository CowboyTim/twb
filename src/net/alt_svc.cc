#include "net/alt_svc.h"

#include <algorithm>
#include <charconv>

#include "base/strings.h"

namespace twb::net {
namespace {

constexpr size_t kMaxEntries = 4096;
constexpr std::chrono::seconds kMaxAge = std::chrono::hours(24 * 30);
constexpr std::chrono::minutes kBrokenFor{5};

class Parser {
 public:
  explicit Parser(std::string_view in) : in_(in) {}

  bool done() const { return pos_ == in_.size(); }
  void skipSpace() {
    while (!done() && (in_[pos_] == ' ' || in_[pos_] == '\t')) ++pos_;
  }
  bool consume(char c) {
    if (done() || in_[pos_] != c) return false;
    ++pos_;
    return true;
  }
  std::string_view token() {
    const size_t start = pos_;
    while (!done() && isHttpToken(in_.substr(pos_, 1))) ++pos_;
    return in_.substr(start, pos_ - start);
  }
  std::optional<std::string> quoted() {
    if (!consume('"')) return std::nullopt;
    std::string out;
    while (!done()) {
      char c = in_[pos_++];
      if (c == '"') return out;
      if (c == '\\') {
        if (done()) break;
        c = in_[pos_++];
      }
      out.push_back(c);
    }
    return std::nullopt;
  }

 private:
  std::string_view in_;
  size_t pos_ = 0;
};

template <typename T>
bool parseNumber(std::string_view s, T& out) {
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc() && end == s.data() + s.size() && !s.empty();
}

}  // namespace

std::optional<AltSvcHeader> parseAltSvc(std::string_view value) {
  AltSvcHeader result;
  if (trimHttpSpace(value) == "clear") {
    result.clear = true;
    return result;
  }
  Parser p(value);
  do {
    p.skipSpace();
    AltService service;
    service.protocol = p.token();
    if (service.protocol.empty() || !p.consume('=')) return std::nullopt;
    const auto authority = p.quoted();
    if (!authority) return std::nullopt;
    const size_t colon = authority->rfind(':');
    if (colon == std::string::npos) return std::nullopt;
    service.host = authority->substr(0, colon);
    if (!parseNumber(std::string_view(*authority).substr(colon + 1), service.port) ||
        service.port == 0) {
      return std::nullopt;
    }
    p.skipSpace();
    while (p.consume(';')) {
      p.skipSpace();
      const std::string name = toAsciiLower(p.token());
      if (name.empty() || !p.consume('=')) return std::nullopt;
      std::string arg(p.token());
      if (arg.empty()) {
        auto quoted = p.quoted();
        if (!quoted) return std::nullopt;
        arg = std::move(*quoted);
      }
      if (name == "ma") {
        uint32_t seconds;
        if (!parseNumber(arg, seconds)) return std::nullopt;
        service.maxAge = std::chrono::seconds(seconds);
      }
      p.skipSpace();
    }
    result.services.push_back(std::move(service));
  } while (p.consume(','));
  if (!p.done()) return std::nullopt;
  return result;
}

void AltSvcCache::update(const std::string& origin, uint16_t originPort,
                         std::string_view headerValue, Clock::time_point now) {
  const auto header = parseAltSvc(headerValue);
  if (!header) return;
  // A valid header replaces whatever was known before.
  const auto usable = std::find_if(
      header->services.begin(), header->services.end(), [&](const AltService& s) {
        return s.protocol == "h3" && s.host.empty() && s.port == originPort;
      });
  if (header->clear || usable == header->services.end() || usable->maxAge.count() == 0) {
    entries_.erase(origin);
    return;
  }
  if (entries_.size() >= kMaxEntries && !entries_.contains(origin)) {
    entries_.erase(std::min_element(entries_.begin(), entries_.end(), [](auto& a, auto& b) {
      return a.second.expires < b.second.expires;
    }));
  }
  entries_[origin].expires = now + std::min<std::chrono::seconds>(usable->maxAge, kMaxAge);
}

void AltSvcCache::markBroken(const std::string& origin, Clock::time_point now) {
  if (const auto it = entries_.find(origin); it != entries_.end()) {
    it->second.brokenUntil = now + kBrokenFor;
  }
}

bool AltSvcCache::supportsHttp3(const std::string& origin, Clock::time_point now) const {
  const auto it = entries_.find(origin);
  return it != entries_.end() && now < it->second.expires && now >= it->second.brokenUntil;
}

}  // namespace twb::net
