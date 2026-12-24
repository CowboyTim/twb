#include "network/cookies.h"

#include <algorithm>
#include <charconv>
#include <optional>

#include "base/strings.h"
#include "ipc/serialize.h"

namespace twb::network {
namespace {

constexpr size_t kMaxCookie = 4096;  // name and value
constexpr size_t kMaxAttribute = 1024;
constexpr size_t kMaxPerDomain = 180;
constexpr size_t kKeptPerDomain = 150;
constexpr size_t kMaxTotal = 5000;
constexpr Time kMaxAge = Time{400} * 86400;
constexpr Time kSaveUseAfter = 86400;

std::string bucketOf(const std::string& host) {
  std::string domain = url::registrableDomain(host);
  return domain.empty() ? host : domain;
}

bool isAddress(const std::string& host) {
  return host.starts_with('[') || (!host.empty() && isAsciiDigit(host.back()));
}

bool domainMatches(const std::string& host, const std::string& domain) {
  return host == domain || (host.size() > domain.size() && host.ends_with(domain) &&
                            host[host.size() - domain.size() - 1] == '.' && !isAddress(host));
}

bool pathMatches(const std::string& path, const std::string& cookiePath) {
  return path == cookiePath || (path.starts_with(cookiePath) &&
                                (cookiePath.ends_with('/') || path[cookiePath.size()] == '/'));
}

std::string defaultPath(const url::Url& url) {
  const std::string path = url.path();
  const size_t slash = path.rfind('/');
  return slash == std::string::npos || slash == 0 ? "/" : path.substr(0, slash);
}

bool hasPrefix(std::string_view name, std::string_view prefix) {
  return equalsIgnoreAsciiCase(name.substr(0, prefix.size()), prefix);
}

bool isSame(const Cookie& a, const Cookie& b) {
  return a.name == b.name && a.domain == b.domain && a.hostOnly == b.hostOnly && a.path == b.path &&
         a.partition == b.partition;
}

// Neither the names nor the other parts can have line breaks.
std::string keyOf(const Cookie& c) {
  return c.partition + '\n' + (c.hostOnly ? "" : ".") + c.domain + '\n' + c.path + '\n' + c.name;
}

struct Attributes {
  std::optional<Time> maxAge, expires;
  std::string domain, path;
  bool secure = false, httpOnly = false, partitioned = false;
  SameSite sameSite = SameSite::Lax;
};

Attributes parseAttributes(std::string_view rest, Time now) {
  Attributes out;
  while (!rest.empty()) {
    rest.remove_prefix(1);  // the semicolon
    const size_t end = std::min(rest.find(';'), rest.size());
    const std::string_view part = rest.substr(0, end);
    rest.remove_prefix(end);
    const size_t equals = part.find('=');
    const std::string name = toAsciiLower(trimHttpSpace(part.substr(0, equals)));
    const std::string_view value =
        equals == std::string_view::npos ? std::string_view() : trimHttpSpace(part.substr(equals + 1));
    if (value.size() > kMaxAttribute) continue;
    if (name == "expires") {
      if (const auto t = parseHttpDate(value)) out.expires = t;
    } else if (name == "max-age") {
      Time age = 0;
      const auto [last, error] = std::from_chars(value.data(), value.data() + value.size(), age);
      if (value.empty() || last != value.data() + value.size()) continue;
      const bool negative = value[0] == '-';
      if (error == std::errc::result_out_of_range) age = kMaxAge;
      out.maxAge = negative || age <= 0 ? 0 : now + std::min(age, kMaxAge);
    } else if (name == "domain") {
      out.domain = toAsciiLower(value.starts_with('.') ? value.substr(1) : value);
    } else if (name == "path") {
      out.path = value.starts_with('/') ? value : "";
    } else if (name == "secure") {
      out.secure = true;
    } else if (name == "httponly") {
      out.httpOnly = true;
    } else if (name == "partitioned") {
      out.partitioned = true;
    } else if (name == "samesite") {
      out.sameSite = equalsIgnoreAsciiCase(value, "none")     ? SameSite::None
                     : equalsIgnoreAsciiCase(value, "strict") ? SameSite::Strict
                                                              : SameSite::Lax;
    }
  }
  return out;
}

}  // namespace

bool isTrustworthy(const url::Url& url) {
  if (url.scheme() == "https") return true;
  const std::string host = url.host();
  return host == "localhost" || host.ends_with(".localhost") || host == "[::1]" ||
         (host.starts_with("127.") && isAddress(host));
}

CookieJar::CookieJar(const std::string& path) {
  if (path.empty()) return;
  const Time now = currentTime();
  std::unordered_map<std::string, Cookie> loaded;
  log_ = storage::RecordLog::open(
      path,
      [&](std::string_view key, std::optional<std::string_view> value) {
        const std::string k(key);
        loaded.erase(k);
        if (!value) return;
        auto c = ipc::decode<Cookie>({reinterpret_cast<const uint8_t*>(value->data()), value->size()});
        if (c && c->expires > now) loaded.emplace(k, std::move(*c));
      },
      [this](const storage::RecordLog::Put& put) {
        for (const auto& [name, bucket] : buckets_) {
          for (const Cookie& c : bucket) {
            if (c.expires == 0) continue;
            const auto bytes = ipc::encode(c);
            put(keyOf(c), {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
          }
        }
      });
  for (auto& [key, c] : loaded) buckets_[bucketOf(c.domain)].push_back(std::move(c));
  count_ = loaded.size();
}

bool CookieJar::isUsable(const url::Url& url, const CookieContext& context, const std::string& partition,
                         SameSite sameSite) const {
  const bool isThirdParty = !context.isNavigation && url.site() != context.topSite;
  // The page itself is its own top site, whoever led to it.
  const std::string& ownPartition = context.isNavigation ? url.site() : context.topSite;
  if (!partition.empty()) {
    if (partition != ownPartition) return false;
  } else if (isThirdParty && !thirdPartyAllowed_) {
    return false;
  }
  if (!context.isCrossSite) return true;
  return sameSite == SameSite::None || (sameSite == SameSite::Lax && context.isNavigation && !context.isUnsafe);
}

bool CookieJar::set(const url::Url& url, std::string_view header, const CookieContext& context, Time now) {
  for (const char ch : header) {
    if ((static_cast<uint8_t>(ch) < 0x20 && ch != '\t') || ch == 0x7F) return false;
  }
  const size_t end = std::min(header.find(';'), header.size());
  std::string_view pair = header.substr(0, end);
  const size_t equals = pair.find('=');
  Cookie c;
  if (equals != std::string_view::npos) c.name = trimHttpSpace(pair.substr(0, equals));
  c.value = trimHttpSpace(equals == std::string_view::npos ? pair : pair.substr(equals + 1));
  if (c.name.empty() && c.value.empty()) return false;
  if (c.name.size() + c.value.size() > kMaxCookie) return false;

  Attributes a = parseAttributes(header.substr(end), now);
  const std::string host = url.host();
  // A cookie for all of ".com" would be shared by unrelated sites.
  if (!a.domain.empty() && url::registrableDomain(a.domain).empty()) {
    if (a.domain != host) return false;
    a.domain.clear();
  }
  if (!a.domain.empty() && !domainMatches(host, a.domain)) return false;
  if (a.httpOnly && context.isScript) return false;
  c.hostOnly = a.domain.empty();
  c.domain = c.hostOnly ? host : a.domain;
  c.path = a.path.empty() ? defaultPath(url) : a.path;
  c.secure = a.secure;
  c.httpOnly = a.httpOnly;
  c.sameSite = a.sameSite;
  c.created = c.lastUsed = now;
  if (a.partitioned) c.partition = context.isNavigation ? url.site() : context.topSite;
  const auto expires = a.maxAge ? a.maxAge : a.expires;
  const bool isExpired = expires && *expires <= now;
  if (expires) c.expires = std::min(*expires, now + kMaxAge);

  if (c.secure && !isTrustworthy(url)) return false;
  if (c.sameSite == SameSite::None && !c.secure) return false;
  if (a.partitioned && !c.secure) return false;
  // A page may set strict cookies for itself, even if another site led to it.
  CookieContext setting = context;
  if (context.isNavigation) setting.isCrossSite = false;
  if (!isUsable(url, setting, c.partition, c.sameSite)) return false;
  if (hasPrefix(c.name, "__Secure-") && !c.secure) return false;
  if (hasPrefix(c.name, "__Host-") && !(c.secure && c.hostOnly && a.path == "/")) return false;
  // Servers could not tell this from a cookie with such a name.
  if (c.name.empty() && (hasPrefix(c.value, "__Secure-") || hasPrefix(c.value, "__Host-"))) return false;

  Bucket& bucket = buckets_[bucketOf(host)];
  if (!c.secure && !isTrustworthy(url)) {
    // An insecure page must not shadow a secure one's cookie.
    for (const Cookie& old : bucket) {
      if (old.secure && old.name == c.name && old.partition == c.partition &&
          (domainMatches(old.domain, c.domain) || domainMatches(c.domain, old.domain)) &&
          pathMatches(c.path, old.path)) {
        return false;
      }
    }
  }
  for (size_t i = 0; i < bucket.size(); ++i) {
    if (!isSame(bucket[i], c)) continue;
    if (bucket[i].httpOnly && context.isScript) return false;
    c.created = bucket[i].created;
    if (isExpired || c.expires == 0) {
      remove(bucket, i);
    } else {
      bucket.erase(bucket.begin() + static_cast<std::ptrdiff_t>(i));
      --count_;
    }
    break;
  }
  if (isExpired) return true;
  save(c);
  bucket.push_back(std::move(c));
  ++count_;
  limit(bucket, now);
  return true;
}

std::string CookieJar::header(const url::Url& url, const CookieContext& context, Time now) {
  const std::string host = url.host();
  const auto found = buckets_.find(bucketOf(host));
  if (found == buckets_.end()) return "";
  Bucket& bucket = found->second;
  removeExpired(bucket, now);
  const std::string path = url.path();
  const bool trustworthy = isTrustworthy(url);
  std::vector<Cookie*> usable;
  for (Cookie& c : bucket) {
    if ((c.hostOnly ? host == c.domain : domainMatches(host, c.domain)) && pathMatches(path, c.path) &&
        (!c.secure || trustworthy) && !(c.httpOnly && context.isScript) && isUsable(url, context, c.partition, c.sameSite)) {
      usable.push_back(&c);
    }
  }
  std::stable_sort(usable.begin(), usable.end(), [](const Cookie* a, const Cookie* b) {
    return a->path.size() != b->path.size() ? a->path.size() > b->path.size() : a->created < b->created;
  });
  std::string out;
  for (Cookie* c : usable) {
    if (!out.empty()) out += "; ";
    if (!c->name.empty()) out += c->name + "=";
    out += c->value;
    // Only matters for which cookies go first when there are too many.
    const bool isStale = now - c->lastUsed > kSaveUseAfter;
    c->lastUsed = now;
    if (isStale) save(*c);
  }
  return out;
}

void CookieJar::save(const Cookie& c) {
  if (!log_ || c.expires == 0) return;
  const auto bytes = ipc::encode(c);
  log_->put(keyOf(c), {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

void CookieJar::remove(Bucket& bucket, size_t index) {
  const Cookie c = std::move(bucket[index]);
  bucket.erase(bucket.begin() + static_cast<std::ptrdiff_t>(index));
  --count_;
  if (log_ && c.expires != 0) log_->erase(keyOf(c));
}

void CookieJar::removeExpired(Bucket& bucket, Time now) {
  for (size_t i = bucket.size(); i-- > 0;) {
    if (bucket[i].expires != 0 && bucket[i].expires <= now) remove(bucket, i);
  }
}

void CookieJar::limit(Bucket& bucket, Time now) {
  const auto dropOldest = [this](Bucket& from) {
    const auto oldest = std::min_element(from.begin(), from.end(), [](const Cookie& a, const Cookie& b) {
      return a.lastUsed < b.lastUsed;
    });
    remove(from, static_cast<size_t>(oldest - from.begin()));
  };
  if (bucket.size() > kMaxPerDomain) {
    removeExpired(bucket, now);
    while (bucket.size() > kKeptPerDomain) dropOldest(bucket);
  }
  if (count_ <= kMaxTotal) return;
  std::vector<std::pair<Time, std::string>> order;  // buckets by their latest use
  for (auto& [name, b] : buckets_) {
    removeExpired(b, now);
    Time latest = 0;
    for (const Cookie& c : b) latest = std::max(latest, c.lastUsed);
    if (&b != &bucket) order.emplace_back(latest, name);
  }
  std::sort(order.begin(), order.end());
  for (const auto& [latest, name] : order) {
    if (count_ <= kMaxTotal * 9 / 10) break;
    Bucket& b = buckets_[name];
    while (!b.empty()) remove(b, b.size() - 1);
    buckets_.erase(name);
  }
}

void CookieJar::clear() {
  buckets_.clear();
  count_ = 0;
  if (log_) log_->compact();
}

}  // namespace twb::network
