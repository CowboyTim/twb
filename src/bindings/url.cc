#include <algorithm>
#include <array>

#include "base/strings.h"
#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;
using url::Url;

namespace {

std::string escaped(std::string_view s, std::string_view which) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const char ch : s) {
    const auto b = static_cast<uint8_t>(ch);
    if (which.find(ch) == std::string_view::npos) {
      out += ch;
    } else {
      out += {'%', kHex[b >> 4], kHex[b & 15]};
    }
  }
  return out;
}

int hexDigit(char ch) {
  const char l = asciiLower(ch);
  return isAsciiDigit(ch) ? ch - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
}

bool isSpecial(std::string_view scheme) {
  return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" || scheme == "ftp" || scheme == "file";
}

// The whole URL in pieces, to be put together and parsed again.
struct Pieces {
  explicit Pieces(const Url& u)
      : scheme(u.scheme()), username(u.username()), password(u.password()), host(u.host()), path(u.path()), hasHost(u.hasHost()),
        port(u.port() ? std::to_string(*u.port()) : ""), query(u.query()), fragment(u.fragment()) {}
  std::string text() const {
    std::string out = scheme + ":";
    if (hasHost) {
      out += "//" + username + (password.empty() ? "" : ":" + password) + (username.empty() && password.empty() ? "" : "@") + host;
      if (!port.empty()) out += ":" + port;
    } else if (path.starts_with("//")) {
      out += "/.";
    }
    return out + path + (query ? "?" + *query : "") + (fragment ? "#" + *fragment : "");
  }
  std::string scheme, username, password, host, path;
  bool hasHost;
  std::string port;
  std::optional<std::string> query, fragment;
};

}  // namespace

std::string urlPart(const Url& u, UrlPart part) {
  const std::string port = u.port() ? std::to_string(*u.port()) : "";
  switch (part) {
    case UrlPart::Protocol: return u.scheme() + ":";
    case UrlPart::Username: return u.username();
    case UrlPart::Password: return u.password();
    case UrlPart::Host: return u.host() + (port.empty() ? "" : ":" + port);
    case UrlPart::Hostname: return u.host();
    case UrlPart::Port: return port;
    case UrlPart::Pathname: return u.path();
    case UrlPart::Search: return u.query() && !u.query()->empty() ? "?" + *u.query() : "";
    case UrlPart::Hash: return u.fragment() && !u.fragment()->empty() ? "#" + *u.fragment() : "";
  }
  return "";
}

void setUrlPart(Url& u, UrlPart part, const std::string& given) {
  std::string value;
  for (const char ch : given) {
    if (ch != '\t' && ch != '\n' && ch != '\r') value += ch;
  }
  Pieces p(u);
  const bool isOpaque = !u.hasHost() && !u.path().starts_with('/');
  const bool cannotHaveUser = !u.hasHost() || u.host().empty() || u.scheme() == "file";
  switch (part) {
    case UrlPart::Protocol: {
      const std::string scheme = toAsciiLower(value.substr(0, value.find(':')));
      const bool isValid = !scheme.empty() && scheme[0] >= 'a' && scheme[0] <= 'z' &&
                           std::all_of(scheme.begin(), scheme.end(), [](char ch) { return isAsciiAlnum(ch) || ch == '+' || ch == '-' || ch == '.'; });
      if (!isValid || isSpecial(scheme) != isSpecial(u.scheme())) return;
      if (scheme == "file" && (!p.username.empty() || !p.password.empty() || !p.port.empty())) return;
      if (u.scheme() == "file" && p.host.empty()) return;
      p.scheme = scheme;
      break;
    }
    case UrlPart::Username:
    case UrlPart::Password:
      if (cannotHaveUser) return;
      (part == UrlPart::Username ? p.username : p.password) = escaped(value, " \"#<>?`{}/:;=@[\\]^|");
      break;
    case UrlPart::Host:
    case UrlPart::Hostname: {
      if (isOpaque) return;
      std::string host = value.substr(0, value.find_first_of(isSpecial(u.scheme()) ? "/?#\\" : "/?#"));
      const size_t bracket = host.find(']');
      const size_t colon = host.find(':', bracket == std::string::npos ? 0 : bracket);
      if (host.find('@') != std::string::npos) return;
      if (colon != std::string::npos) {
        if (part == UrlPart::Hostname || colon == 0) return;
        const std::string port = host.substr(colon + 1);
        const auto digits = static_cast<size_t>(std::find_if_not(port.begin(), port.end(), isAsciiDigit) - port.begin());
        if (digits > 0) p.port = port.substr(0, digits);
        host.resize(colon);
      }
      if (host.empty() && (isSpecial(u.scheme()) || !p.username.empty() || !p.password.empty() || !p.port.empty())) return;
      p.host = host;
      p.hasHost = true;
      break;
    }
    case UrlPart::Port: {
      if (cannotHaveUser) return;
      const auto digits = static_cast<size_t>(std::find_if_not(value.begin(), value.end(), isAsciiDigit) - value.begin());
      if (digits == 0 && !value.empty()) return;
      p.port = value.substr(0, digits);
      break;
    }
    case UrlPart::Pathname:
      if (isOpaque) return;
      p.path = escaped(value, "?# ");
      if (!p.path.starts_with('/') && !(isSpecial(u.scheme()) && p.path.starts_with('\\'))) p.path.insert(0, "/");
      break;
    case UrlPart::Search:
      p.query = value.empty() ? std::nullopt : std::optional(escaped(value.substr(value[0] == '?' ? 1 : 0), "# "));
      break;
    case UrlPart::Hash:
      p.fragment = value.empty() ? std::nullopt : std::optional(escaped(value.substr(value[0] == '#' ? 1 : 0), " "));
      break;
  }
  if (auto changed = Url::parse(p.text())) u = std::move(*changed);
}

// ---- URL ----

namespace {

std::optional<Url> parsed(const std::string& text, const std::optional<std::string>& base) {
  if (!base) return Url::parse(text);
  const auto b = Url::parse(*base);
  return b ? Url::parse(text, &*b) : std::nullopt;
}

// After the URL has changed, and the other way round.
void updateParams(UrlObject& u) {
  if (u.params) u.params->pairs = parsePairs(u.url.query().value_or(""));
}
void updateOwner(URLSearchParams& p) {
  if (p.owner) setUrlPart(p.owner->url, UrlPart::Search, serializePairs(p.pairs));
}

}  // namespace

UrlObject* URL_new(Context& c, const std::string& url, const std::optional<std::string>& base) {
  auto u = parsed(url, base);
  if (!u) return typeError(c, "'" + url + "' is no valid URL"), nullptr;
  return c.make<UrlObject>(Id::URL, std::move(*u));
}
UrlObject* URL_parse(Context& c, const std::string& url, const std::optional<std::string>& base) {
  auto u = parsed(url, base);
  return u ? c.make<UrlObject>(Id::URL, std::move(*u)) : nullptr;
}
bool URL_canParse(Context&, const std::string& url, const std::optional<std::string>& base) { return parsed(url, base).has_value(); }
std::string URL_createObjectURL(Context& c, Value object) {
  const auto* const blob = objectOf<Blob>(c, object, Id::Blob);
  if (!blob) return typeError(c, "only a Blob can have a URL"), "";
  const std::string url = "blob:" + c.origin() + "/" + randomUuid();
  c.world().blobs->add(url, {blob->type, blob->content}, &c);
  return url;
}
std::optional<std::pair<std::string, std::shared_ptr<const std::string>>> Context::blobAt(const std::string& url) {
  const auto blob = world_.blobs->find(url);
  auto bytes = blob ? blob->content.all(kMaxBody) : nullptr;
  return bytes ? std::optional(std::pair(blob->type, std::move(bytes))) : std::nullopt;
}
void URL_revokeObjectURL(Context& c, const std::string& url) { c.world().blobs->remove(url); }
std::string URL_href(Context&, UrlObject& self) { return self.url.href(); }
void URL_set_href(Context& c, UrlObject& self, const std::string& value) {
  auto u = Url::parse(value);
  if (!u) return typeError(c, "'" + value + "' is no valid URL");
  self.url = std::move(*u);
  updateParams(self);
}
std::string URL_origin(Context&, UrlObject& self) { return self.url.origin(); }
#define TWB_URL_PART(name, part)                                                                       \
  std::string URL_##name(Context&, UrlObject& self) { return urlPart(self.url, UrlPart::part); }       \
  void URL_set_##name(Context&, UrlObject& self, const std::string& value) {                           \
    setUrlPart(self.url, UrlPart::part, value);                                                        \
    if (UrlPart::part == UrlPart::Search) updateParams(self);                                          \
  }
TWB_URL_PART(protocol, Protocol)
TWB_URL_PART(username, Username)
TWB_URL_PART(password, Password)
TWB_URL_PART(host, Host)
TWB_URL_PART(hostname, Hostname)
TWB_URL_PART(port, Port)
TWB_URL_PART(pathname, Pathname)
TWB_URL_PART(search, Search)
TWB_URL_PART(hash, Hash)
#undef TWB_URL_PART
URLSearchParams* URL_searchParams(Context& c, UrlObject& self) {
  if (!self.params) {
    self.params = c.make<URLSearchParams>(Id::URLSearchParams);
    self.params->owner = &self;
    updateParams(self);
  }
  return self.params;
}
std::string URL_toJSON(Context&, UrlObject& self) { return self.url.href(); }

// ---- URLSearchParams ----

void URLSearchParams::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(owner);
}

Pairs parsePairs(std::string_view query) {
  Pairs out;
  const auto decode = [](std::string_view s) {
    std::string text;
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '%' && i + 2 < s.size() && hexDigit(s[i + 1]) >= 0 && hexDigit(s[i + 2]) >= 0) {
        text += static_cast<char>(hexDigit(s[i + 1]) * 16 + hexDigit(s[i + 2]));
        i += 2;
      } else {
        text += s[i] == '+' ? ' ' : s[i];
      }
    }
    return text;
  };
  for (size_t at = 0; at <= query.size();) {
    const size_t end = std::min(query.find('&', at), query.size());
    const std::string_view piece = query.substr(at, end - at);
    at = end + 1;
    if (piece.empty()) continue;
    const size_t equals = piece.find('=');
    out.emplace_back(decode(piece.substr(0, equals)), equals == std::string_view::npos ? "" : decode(piece.substr(equals + 1)));
  }
  return out;
}

std::string serializePairs(const Pairs& pairs) {
  constexpr char kHex[] = "0123456789ABCDEF";
  const auto encode = [&](const std::string& s, std::string& out) {
    for (const char ch : s) {
      const auto b = static_cast<uint8_t>(ch);
      if (isAsciiAlnum(ch) || ch == '*' || ch == '-' || ch == '.' || ch == '_') {
        out += ch;
      } else if (ch == ' ') {
        out += '+';
      } else {
        out += {'%', kHex[b >> 4], kHex[b & 15]};
      }
    }
  };
  std::string out;
  for (const auto& [name, value] : pairs) {
    if (!out.empty()) out += '&';
    encode(name, out);
    out += '=';
    encode(value, out);
  }
  return out;
}

URLSearchParams* URLSearchParams_new(Context& c, Value init) {
  VM& vm = c.vm();
  auto* p = c.make<URLSearchParams>(Id::URLSearchParams);
  if (!init.isObject()) {
    if (init.isUndefined()) return p;
    TRY(const std::string s, toText(vm, init));
    p->pairs = parsePairs(s.starts_with('?') ? std::string_view(s).substr(1) : s);
    return p;
  }
  TRY(const Value method, getMethod(vm, init, vm.symbols.iterator));
  if (!method.isUndefined()) {
    iterate(vm, init, [&](Value pair) {
      std::vector<std::string> both;
      iterate(vm, pair, [&](Value v) {
        both.push_back(toText(vm, v));
        return !vm.hasException();
      });
      if (!vm.hasException() && both.size() != 2) vm.throwTypeError("each entry must have a name and a value");
      if (vm.hasException()) return false;
      p->pairs.emplace_back(both[0], both[1]);
      return true;
    });
    return vm.hasException() ? nullptr : p;
  }
  ValueList keys(vm);
  TRY_VOID(init.asObject()->ownKeys(vm, keys));
  for (const Value key : keys) {
    if (!key.isString()) continue;
    PropertyDescriptor d;
    TRY(const PropertyKey k, toPropertyKey(vm, key));
    TRY(const bool isThere, init.asObject()->getOwnProperty(vm, k, d));
    if (!isThere || !d.enumerable) continue;
    TRY(const Value v, init.asObject()->get(vm, k));
    TRY(const std::string value, toText(vm, v));
    p->pairs.emplace_back(key.asString()->toUtf8(), value);
  }
  return p;
}
uint32_t URLSearchParams_size(Context&, URLSearchParams& self) { return static_cast<uint32_t>(self.pairs.size()); }
void URLSearchParams_append(Context&, URLSearchParams& self, const std::string& name, const std::string& value) {
  self.pairs.emplace_back(name, value);
  updateOwner(self);
}
void URLSearchParams_delete(Context&, URLSearchParams& self, const std::string& name, const std::optional<std::string>& value) {
  std::erase_if(self.pairs, [&](const auto& p) { return p.first == name && (!value || p.second == *value); });
  updateOwner(self);
}
std::optional<std::string> URLSearchParams_get(Context&, URLSearchParams& self, const std::string& name) {
  for (const auto& [n, v] : self.pairs) {
    if (n == name) return v;
  }
  return std::nullopt;
}
Value URLSearchParams_getAll(Context& c, URLSearchParams& self, const std::string& name) {
  std::vector<std::string> all;
  for (const auto& [n, v] : self.pairs) {
    if (n == name) all.push_back(v);
  }
  return toArray(c, all);
}
bool URLSearchParams_has(Context&, URLSearchParams& self, const std::string& name, const std::optional<std::string>& value) {
  return std::any_of(self.pairs.begin(), self.pairs.end(), [&](const auto& p) { return p.first == name && (!value || p.second == *value); });
}
void URLSearchParams_set(Context&, URLSearchParams& self, const std::string& name, const std::string& value) {
  bool isFirst = true;
  std::erase_if(self.pairs, [&](auto& p) {
    if (p.first != name) return false;
    if (!std::exchange(isFirst, false)) return true;
    p.second = value;
    return false;
  });
  if (isFirst) self.pairs.emplace_back(name, value);
  updateOwner(self);
}
void URLSearchParams_sort(Context&, URLSearchParams& self) {
  // By UTF-16 code units, which only differs from UTF-8 beyond U+FFFF.
  std::stable_sort(self.pairs.begin(), self.pairs.end(), [](const auto& a, const auto& b) { return fromUtf8(a.first) < fromUtf8(b.first); });
  updateOwner(self);
}
std::string URLSearchParams_toString(Context&, URLSearchParams& self) { return serializePairs(self.pairs); }
void URLSearchParams_pairs(Context& c, URLSearchParams& self, ValueList& keys, ValueList& values) {
  for (const auto& [n, v] : self.pairs) {
    keys.push(c.vm().string(n));
    values.push(c.vm().string(v));
  }
}

}  // namespace twb::bindings
