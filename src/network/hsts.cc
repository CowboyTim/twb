#include "network/hsts.h"

#include <algorithm>
#include <charconv>
#include <optional>

#include "base/strings.h"
#include "ipc/serialize.h"

namespace twb::network {
namespace {

constexpr Time kMaxAge = Time{2} * 365 * 86400;
constexpr size_t kMaxHosts = 20000;

bool isAddress(const std::string& host) {
  return host.empty() || host.starts_with('[') || isAsciiDigit(host.back());
}

}  // namespace

HstsStore::HstsStore(const std::string& path) {
  if (path.empty()) return;
  const Time now = currentTime();
  const auto save = [this](const storage::RecordLog::Put& put) {
    for (const auto& [host, entry] : hosts_) {
      const auto bytes = ipc::encode(entry);
      put(host, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    }
  };
  log_ = storage::RecordLog::open(
      path,
      [&](std::string_view host, std::optional<std::string_view> value) {
        hosts_.erase(std::string(host));
        if (!value) return;
        const auto e = ipc::decode<Entry>({reinterpret_cast<const uint8_t*>(value->data()), value->size()});
        if (e && e->expires > now) hosts_.emplace(host, *e);
      },
      save);
}

void HstsStore::update(const url::Url& url, std::string_view header, Time now) {
  const std::string host = url.host();
  if (url.scheme() != "https" || isAddress(host)) return;
  std::optional<Time> maxAge;
  Entry e;
  while (!header.empty()) {
    const size_t end = std::min(header.find(';'), header.size());
    const std::string_view part = header.substr(0, end);
    header.remove_prefix(std::min(end + 1, header.size()));
    const size_t equals = part.find('=');
    const std::string_view name = trimHttpSpace(part.substr(0, equals));
    if (equalsIgnoreAsciiCase(name, "includesubdomains")) e.subdomains = true;
    if (!equalsIgnoreAsciiCase(name, "max-age") || equals == std::string_view::npos) continue;
    std::string_view value = trimHttpSpace(part.substr(equals + 1));
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
      value = value.substr(1, value.size() - 2);
    }
    uint64_t n = 0;
    const auto [last, error] = std::from_chars(value.data(), value.data() + value.size(), n);
    if (value.empty() || last != value.data() + value.size() || maxAge) return;  // malformed
    const bool isHuge = error == std::errc::result_out_of_range || n > static_cast<uint64_t>(kMaxAge);
    maxAge = isHuge ? kMaxAge : static_cast<Time>(n);
  }
  if (!maxAge) return;
  if (*maxAge == 0) {
    if (hosts_.erase(host) && log_) log_->erase(host);
    return;
  }
  e.expires = now + *maxAge;
  const auto known = hosts_.find(host);
  // Every response repeats the header. Saves it once a day at most.
  if (known != hosts_.end() && known->second.subdomains == e.subdomains &&
      std::abs(known->second.expires - e.expires) < 86400) {
    return;
  }
  if (known == hosts_.end() && hosts_.size() >= kMaxHosts) {
    const auto soonest = std::min_element(hosts_.begin(), hosts_.end(), [](const auto& a, const auto& b) {
      return a.second.expires < b.second.expires;
    });
    if (log_) log_->erase(soonest->first);
    hosts_.erase(soonest);
  }
  hosts_[host] = e;
  if (log_) {
    const auto bytes = ipc::encode(e);
    log_->put(host, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  }
}

bool HstsStore::mustUpgrade(const url::Url& url, Time now) const {
  if (url.scheme() != "http" || hosts_.empty()) return false;
  const std::string host = url.host();
  if (isAddress(host)) return false;
  for (size_t at = 0; at != std::string::npos;) {
    const auto e = hosts_.find(host.substr(at));
    if (e != hosts_.end() && e->second.expires > now && (at == 0 || e->second.subdomains)) return true;
    at = host.find('.', at);
    if (at != std::string::npos) ++at;
  }
  return false;
}

void HstsStore::clear() {
  hosts_.clear();
  if (log_) log_->compact();
}

}  // namespace twb::network
