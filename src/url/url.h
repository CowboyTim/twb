#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace twb::url {

// A parsed URL as defined by the WHATWG URL standard. Every part of TWB that
// makes a decision based on a URL uses this class, so that they all agree on
// what it means.
class Url {
 public:
  // Returns nullopt for invalid URLs.
  static std::optional<Url> parse(std::string_view input, const Url* base = nullptr);

  // The complete, normalised URL.
  std::string href(bool withFragment = true) const;

  const std::string& scheme() const { return scheme_; }  // lower case, no colon
  const std::string& username() const { return username_; }
  const std::string& password() const { return password_; }
  bool hasHost() const { return host_.has_value(); }
  // Serialised: punycode, or IPv6 in brackets. Empty if there is none.
  std::string host() const { return host_.value_or(""); }
  std::optional<uint16_t> port() const { return port_; }  // only if not the default
  uint16_t effectivePort() const;                         // 0 if the scheme has none
  std::string path() const;
  const std::optional<std::string>& query() const { return query_; }        // no '?'
  const std::optional<std::string>& fragment() const { return fragment_; }  // no '#'

  bool isHttp() const { return scheme_ == "http" || scheme_ == "https"; }

  // "scheme://host:port" with the default port left out, or "null" for
  // schemes that have opaque origins.
  std::string origin() const;
  // Scheme and registrable domain ("https://example.co.uk"), by the Public
  // Suffix List. IP addresses and public suffixes stand for themselves. Two
  // pages with different sites must not share a process. "null" as in origin().
  std::string site() const;

 private:
  friend class UrlParser;
  std::string scheme_, username_, password_;
  std::optional<std::string> host_;
  std::optional<uint16_t> port_;
  std::string path_;
  std::optional<std::string> query_, fragment_;
};

// Whether its port is known to be for something else, such as mail, which could be fooled
// by a request.
bool isBlockedPort(const Url& url);

// The part of a host name that one party can register ("example.co.uk"). Empty
// if the host is an IP address or itself a public suffix.
std::string registrableDomain(std::string_view host);

// How much requests say about the page that they come from.
enum class ReferrerPolicy : uint8_t {
  Default,  // strict-origin-when-cross-origin
  NoReferrer,
  NoReferrerWhenDowngrade,
  SameOrigin,
  Origin,
  StrictOrigin,
  OriginWhenCrossOrigin,
  StrictOriginWhenCrossOrigin,
  UnsafeUrl,
  kLast = UnsafeUrl
};
// Nullopt if there is no such policy, also for the empty word.
std::optional<ReferrerPolicy> referrerPolicyFrom(std::string_view word);
// The last one in the value of a header that is known.
std::optional<ReferrerPolicy> referrerPolicyFromHeader(std::string_view value);

// What a request to the target says about the page. Empty for nothing.
std::string referrerFor(const Url& page, const Url& target, ReferrerPolicy policy = ReferrerPolicy::Default);

}  // namespace twb::url
