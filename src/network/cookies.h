#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "network/http_date.h"
#include "storage/record_log.h"
#include "url/url.h"

namespace twb::network {

enum class SameSite : uint8_t { None, Lax, Strict, kLast = Strict };

struct Cookie {
  std::string name, value;
  std::string domain;  // without a leading dot
  std::string path;
  // The site of the page it was set under, for cookies with "Partitioned".
  std::string partition;
  Time created = 0, lastUsed = 0;
  Time expires = 0;  // 0: at the end of the session
  bool hostOnly = true;
  bool secure = false;
  bool httpOnly = false;
  SameSite sameSite = SameSite::Lax;
  template <typename V> void visit(V& v) {
    v(name, value, domain, path, partition, created, lastUsed, expires, hostOnly, secure, httpOnly, sameSite);
  }
};

// Where a request comes from, which decides what cookies it may use.
struct CookieContext {
  std::string topSite;  // Url::site() of the page in the tab
  // Another site than that of the URL caused the request.
  bool isCrossSite = false;
  // It loads the page itself, so the URL's own site is about to be the top one.
  bool isNavigation = false;
  // It may change something, as a POST does.
  bool isUnsafe = false;
  // For document.cookie, which does not know of cookies with "HttpOnly".
  bool isScript = false;
};

// Keeps cookies as described in RFC 6265bis, with partitioned cookies (CHIPS).
class CookieJar {
 public:
  // Cookies are kept in this file, or only in memory if the path is empty.
  explicit CookieJar(const std::string& path = "");

  void setThirdPartyAllowed(bool allowed) { thirdPartyAllowed_ = allowed; }

  // Takes the value of one Set-Cookie header. Cookies that are not allowed are
  // ignored. Returns whether it was taken.
  bool set(const url::Url& url, std::string_view header, const CookieContext& context,
           Time now = currentTime());
  // The value for a request's Cookie header; may be empty.
  std::string header(const url::Url& url, const CookieContext& context, Time now = currentTime());

  void clear();
  size_t size() const { return count_; }

 private:
  using Bucket = std::vector<Cookie>;

  bool isUsable(const url::Url& url, const CookieContext& context, const std::string& partition,
                SameSite sameSite) const;
  void remove(Bucket& bucket, size_t index);
  void removeExpired(Bucket& bucket, Time now);
  void limit(Bucket& bucket, Time now);
  void save(const Cookie& c);

  // By registrable domain, or host if there is none.
  std::unordered_map<std::string, Bucket> buckets_;
  size_t count_ = 0;
  bool thirdPartyAllowed_ = false;
  std::unique_ptr<storage::RecordLog> log_;
};

// URLs whose traffic cannot be read on the way, so that secure cookies are safe.
bool isTrustworthy(const url::Url& url);

}  // namespace twb::network
