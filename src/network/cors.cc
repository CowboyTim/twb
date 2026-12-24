#include "network/cors.h"

#include <algorithm>
#include <charconv>

#include "base/strings.h"

namespace twb::network {
namespace {

constexpr size_t kMaxPermissions = 1000;
constexpr Time kDefaultAge = 5, kMaxAge = 7200;
constexpr size_t kMaxSafeValue = 128, kMaxSafeValues = 1024;

std::vector<std::string> itemsOf(const std::optional<std::string>& list) {
  std::vector<std::string> out;
  std::string_view rest = list ? std::string_view(*list) : std::string_view();
  while (!rest.empty()) {
    const size_t end = std::min(rest.find(','), rest.size());
    if (const auto item = trimHttpSpace(rest.substr(0, end)); !item.empty()) out.emplace_back(item);
    rest.remove_prefix(std::min(end + 1, rest.size()));
  }
  return out;
}

bool hasUnsafeByte(std::string_view s) {
  return std::any_of(s.begin(), s.end(), [](char c) {
    const auto b = static_cast<uint8_t>(c);
    return (b < 0x20 && b != '\t') || b == 0x7F || std::string_view("\"():<>?@[\\]{}").find(c) != std::string_view::npos;
  });
}

bool isSimpleRange(std::string_view s) {
  if (!s.starts_with("bytes=")) return false;
  s.remove_prefix(6);
  const auto digits = [&] {
    const size_t n = std::min(s.find_first_not_of("0123456789"), s.size());
    s.remove_prefix(n);
    return n > 0;
  };
  if (!digits() || !s.starts_with('-')) return false;
  s.remove_prefix(1);
  return s.empty() || (digits() && s.empty());
}

}  // namespace

bool isSafelistedMethod(std::string_view m) { return m == "GET" || m == "HEAD" || m == "POST"; }

bool isSafelistedHeader(const net::Header& h) {
  if (h.value.size() > kMaxSafeValue) return false;
  const std::string name = toAsciiLower(h.name);
  if (name == "accept") return !hasUnsafeByte(h.value);
  if (name == "accept-language" || name == "content-language") {
    return std::all_of(h.value.begin(), h.value.end(),
                       [](char c) { return isAsciiAlnum(c) || std::string_view(" *,-.;=").find(c) != std::string_view::npos; });
  }
  if (name == "content-type") {
    if (hasUnsafeByte(h.value)) return false;
    const std::string type = toAsciiLower(trimHttpSpace(std::string_view(h.value).substr(0, h.value.find(';'))));
    return type == "application/x-www-form-urlencoded" || type == "multipart/form-data" || type == "text/plain";
  }
  return name == "range" && isSimpleRange(h.value);
}

std::vector<std::string> unsafeHeaderNames(const std::vector<net::Header>& headers) {
  std::set<std::string> unsafe, safe;
  size_t size = 0;
  for (const net::Header& h : headers) {
    const std::string name = toAsciiLower(h.name);
    if (isSafelistedHeader(h)) {
      safe.insert(name);
      size += h.value.size();
    } else {
      unsafe.insert(name);
    }
  }
  if (size > kMaxSafeValues) unsafe.merge(safe);
  return {unsafe.begin(), unsafe.end()};
}

std::optional<std::string> joinedHeader(const net::ResponseHead& head, std::string_view name) {
  std::optional<std::string> out;
  for (const net::Header& h : head.headers) {
    if (equalsIgnoreAsciiCase(h.name, name)) out = out ? *out + ", " + h.value : h.value;
  }
  return out;
}

std::optional<std::string> corsProblem(const net::ResponseHead& head, const std::string& origin, bool withCredentials) {
  const auto allowed = joinedHeader(head, "Access-Control-Allow-Origin");
  if (!allowed) return "the server has not allowed it with Access-Control-Allow-Origin";
  if (*allowed == "*" && !withCredentials) return std::nullopt;
  if (*allowed != origin) return "the server allows it only for '" + allowed->substr(0, 200) + "'";
  if (withCredentials && joinedHeader(head, "Access-Control-Allow-Credentials") != "true") {
    return "the server has not allowed it with cookies";
  }
  return std::nullopt;
}

ExposedHeaders::ExposedHeaders(const net::ResponseHead& head, bool withCredentials)
    : names_{"cache-control", "content-language", "content-length", "content-type", "expires", "last-modified", "pragma"} {
  for (const std::string& item : itemsOf(joinedHeader(head, "Access-Control-Expose-Headers"))) {
    if (item == "*" && !withCredentials) isAll_ = true;
    names_.insert(toAsciiLower(item));
  }
}
bool ExposedHeaders::contains(std::string_view name) const { return isAll_ || names_.contains(toAsciiLower(name)); }

bool isForOthers(const net::ResponseHead& head, Relation relation) {
  const auto policy = joinedHeader(head, "Cross-Origin-Resource-Policy");
  if (!policy || relation == Relation::SameOrigin) return true;
  return *policy == "same-site" ? relation == Relation::SameSite : *policy != "same-origin";
}

Permission Permission::from(const net::ResponseHead& head, bool withCredentials, Time now) {
  Permission p;
  for (std::string& m : itemsOf(joinedHeader(head, "Access-Control-Allow-Methods"))) {
    if (m == "*" && !withCredentials) p.isAnyMethod = true;
    p.methods.insert(std::move(m));
  }
  for (const std::string& h : itemsOf(joinedHeader(head, "Access-Control-Allow-Headers"))) {
    if (h == "*" && !withCredentials) p.isAnyHeader = true;
    p.headers.insert(toAsciiLower(h));
  }
  Time age = kDefaultAge;
  if (const auto text = joinedHeader(head, "Access-Control-Max-Age")) {
    Time given = 0;
    const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), given);
    if (end == text->data() + text->size() && error == std::errc()) age = std::clamp<Time>(given, 0, kMaxAge);
  }
  p.expires = now + age;
  return p;
}

std::optional<std::string> Permission::problemWith(const std::string& method, const std::vector<std::string>& wanted) const {
  if (!isSafelistedMethod(method) && !isAnyMethod && !methods.contains(method)) return "the server does not allow the method " + method;
  for (const std::string& h : wanted) {
    // This one has to be named, as it is a secret.
    if (!headers.contains(h) && (!isAnyHeader || h == "authorization")) return "the server does not allow the header " + h;
  }
  return std::nullopt;
}

const Permission* PermissionCache::find(const std::string& key, Time now) {
  const auto it = entries_.find(key);
  if (it == entries_.end()) return nullptr;
  if (it->second.expires > now) return &it->second;
  entries_.erase(it);
  return nullptr;
}

void PermissionCache::store(const std::string& key, Permission p) {
  if (entries_.size() >= kMaxPermissions) entries_.clear();
  entries_.insert_or_assign(key, std::move(p));
}

}  // namespace twb::network
