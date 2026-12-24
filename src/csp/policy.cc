#include "csp/policy.h"
#include "csp/sandbox.h"

#include <algorithm>

#include "base/strings.h"

namespace twb::csp {
namespace {

constexpr size_t kSampleSize = 40;

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && isSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && isSpace(s.back())) s.remove_suffix(1);
  return s;
}

template <typename F>
void eachPart(std::string_view s, char separator, F f) {
  while (true) {
    const size_t end = s.find(separator);
    f(trimmed(s.substr(0, end)));
    if (end == std::string_view::npos) return;
    s.remove_prefix(end + 1);
  }
}

template <typename F>
void eachWord(std::string_view s, F f) {
  size_t at = 0;
  while (true) {
    while (at < s.size() && isSpace(s[at])) ++at;
    if (at == s.size()) return;
    size_t end = at;
    while (end < s.size() && !isSpace(s[end])) ++end;
    f(s.substr(at, end - at));
    at = end;
  }
}

std::string base64(std::string_view data) {
  constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < data.size(); i += 3) {
    const size_t n = std::min<size_t>(3, data.size() - i);
    uint32_t bits = 0;
    for (size_t k = 0; k < 3; ++k) bits = bits << 8 | (k < n ? static_cast<uint8_t>(data[i + k]) : 0);
    for (size_t k = 0; k < 4; ++k) out += k <= n ? kDigits[bits >> (18 - 6 * k) & 63] : '=';
  }
  return out;
}

bool isBase64Digit(char c) { return isAsciiAlnum(c) || c == '+' || c == '/' || c == '-' || c == '_'; }

// Digits, and at most two equals signs after them.
bool isBase64(std::string_view s) {
  size_t end = s.size();
  while (end > 0 && s.size() - end < 2 && s[end - 1] == '=') --end;
  return end > 0 && std::all_of(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(end), isBase64Digit);
}

std::string percentDecoded(std::string_view s) {
  const auto digit = [](char c) { return isAsciiDigit(c) ? c - '0' : asciiLower(c) >= 'a' && asciiLower(c) <= 'f' ? asciiLower(c) - 'a' + 10 : -1; };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && digit(s[i + 1]) >= 0 && digit(s[i + 2]) >= 0) {
      out += static_cast<char>(digit(s[i + 1]) * 16 + digit(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

bool isScheme(std::string_view s) {
  return !s.empty() && !isAsciiDigit(s[0]) && isAsciiAlnum(s[0]) &&
         std::all_of(s.begin(), s.end(), [](char c) { return isAsciiAlnum(c) || c == '+' || c == '-' || c == '.'; });
}

// The secure variant of a scheme is as good as what the policy names.
bool schemeMatches(std::string_view wanted, std::string_view actual) {
  return wanted == actual || (wanted == "http" && actual == "https") ||
         (wanted == "ws" && (actual == "wss" || actual == "http" || actual == "https")) || (wanted == "wss" && actual == "https");
}

struct HostSource {
  std::string_view scheme, host, port, path;
};

std::optional<HostSource> hostSource(std::string_view s) {
  HostSource h;
  if (const size_t end = s.find("://"); end != std::string_view::npos) {
    h.scheme = s.substr(0, end);
    if (!isScheme(h.scheme)) return std::nullopt;
    s.remove_prefix(end + 3);
  }
  if (const size_t slash = s.find('/'); slash != std::string_view::npos) {
    h.path = s.substr(slash);
    s = s.substr(0, slash);
  }
  if (const size_t colon = s.rfind(':'); colon != std::string_view::npos && !s.ends_with(']')) {
    h.port = s.substr(colon + 1);
    s = s.substr(0, colon);
    if (h.port != "*" && (h.port.empty() || !std::all_of(h.port.begin(), h.port.end(), isAsciiDigit))) return std::nullopt;
    while (h.port.size() > 1 && h.port[0] == '0') h.port.remove_prefix(1);
  }
  if (s.empty()) return std::nullopt;
  h.host = s;
  if (s == "*") return h;
  if (s.starts_with("*.")) s.remove_prefix(2);
  const bool isAddress = s.starts_with('[') && s.ends_with(']');
  const auto isHostCharacter = [&](char c) { return isAsciiAlnum(c) || c == '-' || c == '.' || c == '_' || (isAddress && (c == ':' || c == '[' || c == ']')); };
  if (s.empty() || !std::all_of(s.begin(), s.end(), isHostCharacter)) return std::nullopt;
  return h;
}

uint16_t defaultPort(std::string_view scheme) {
  return scheme == "http" || scheme == "ws" ? 80 : scheme == "https" || scheme == "wss" ? 443 : 0;
}

bool pathMatches(std::string_view wanted, const std::string& actual) {
  if (wanted.empty() || (wanted == "/" && actual.empty())) return true;
  // Slashes that are written with a percent sign separate nothing.
  const bool isPrefix = wanted.ends_with('/');
  size_t w = 0, a = 0;
  while (w < wanted.size()) {
    if (a >= actual.size()) return false;
    const size_t wEnd = std::min(wanted.find('/', w + 1), wanted.size()), aEnd = std::min(actual.find('/', a + 1), actual.size());
    const bool isLast = wEnd == wanted.size();
    if (isPrefix && isLast) return true;  // the slash at the end, which the other one has as well
    if (percentDecoded(wanted.substr(w, wEnd - w)) != percentDecoded(std::string_view(actual).substr(a, aEnd - a))) return false;
    w = wEnd;
    a = aEnd;
  }
  return a == actual.size();
}

bool sourceMatches(const std::string& source, const url::Url& target, const url::Url& self, bool isRedirected) {
  if (source == "*") return target.isHttp() || target.scheme() == "ws" || target.scheme() == "wss" || target.scheme() == self.scheme();
  if (source.ends_with(':')) return schemeMatches(std::string_view(source).substr(0, source.size() - 1), target.scheme());
  const auto h = hostSource(source);
  if (!h || !target.hasHost()) return false;
  if (!schemeMatches(h->scheme.empty() ? std::string_view(self.scheme()) : h->scheme, target.scheme())) return false;
  const std::string host = target.host();
  if (h->host.starts_with("*.")) {
    if (!host.ends_with(h->host.substr(1))) return false;
  } else if (h->host != "*" && h->host != host) {
    return false;
  }
  const uint16_t port = target.effectivePort();
  if (h->port.empty()) {
    if (port != defaultPort(target.scheme())) return false;
  } else if (h->port != "*") {
    const std::string number = std::to_string(port);
    if (h->port != number && !(h->port == "80" && port == 443)) return false;
  }
  return isRedirected || pathMatches(h->path, target.path());
}

// Which lists to look at, the first that is there counts.
std::vector<std::string_view> fallbacks(std::string_view name) {
  if (name == "script-src-elem" || name == "script-src-attr") return {name, "script-src", "default-src"};
  if (name == "style-src-elem" || name == "style-src-attr") return {name, "style-src", "default-src"};
  if (name == "worker-src") return {name, "child-src", "script-src", "default-src"};
  if (name == "frame-src") return {name, "child-src", "default-src"};
  if (name == "base-uri" || name == "form-action" || name == "frame-ancestors") return {name};
  return {name, "default-src"};
}

bool isScript(Inline what) { return what != Inline::Style && what != Inline::StyleAttribute; }

bool allowsInlineIn(const SourceList& list, Inline what, std::string_view source, const Credentials& credentials) {
  const bool isElement = what == Inline::Script || what == Inline::Style;
  // Old browsers go by 'unsafe-inline', and new ones by what is more exact.
  if (list.isInlineAllowed && list.nonces.empty() && list.hashes.empty() && !(list.isStrictDynamic && isScript(what))) return true;
  if (isElement && list.hasNonce(credentials.nonce)) return true;
  if (list.hashes.empty() || (!isElement && !list.hasUnsafeHashes)) return false;
  std::optional<std::string> known[3];
  return std::any_of(list.hashes.begin(), list.hashes.end(), [&](const Hash& h) {
    auto& value = known[static_cast<size_t>(h.kind)];
    if (!value) value = base64(sha2(h.kind, source));
    return *value == h.value;
  });
}

bool allowsLoadIn(const SourceList& list, Load what, const url::Url& target, const url::Url& self, const Credentials& credentials,
                  bool isRedirected) {
  if ((what == Load::Script || what == Load::Style) && list.hasNonce(credentials.nonce)) return true;
  if (what == Load::Script) {
    // One that has to be what the policy knows may come from anywhere.
    const Integrity integrity(credentials.integrity);
    if (!integrity.isEmpty() && std::all_of(integrity.hashes().begin(), integrity.hashes().end(), [&](const Hash& h) {
          return std::find(list.hashes.begin(), list.hashes.end(), h) != list.hashes.end();
        })) {
      return true;
    }
  }
  if ((what == Load::Script || what == Load::Worker) && list.isStrictDynamic) return !credentials.isParserInserted;
  return list.matches(target, self, isRedirected);
}

void report(std::vector<Violation>* out, const std::vector<Policy>& all, const Policy& p, std::string_view directive, const SourceList* list, std::string blocked,
            std::string_view sample) {
  if (!out) return;
  Violation v{.directive = std::string(directive), .blocked = std::move(blocked), .policy = p.text(),
              .index = static_cast<size_t>(&p - all.data()), .isReportOnly = p.isReportOnly()};
  if (list && list->isSampleWanted) v.sample = cleanText(sample, kSampleSize);
  if (const Directive* d = p.find("report-uri")) {
    eachWord(d->value, [&](std::string_view word) { v.reportTo.emplace_back(word); });
  }
  out->push_back(std::move(v));
}

bool requiresTrustedTypesIn(const Policy& p) {
  const Directive* d = p.find("require-trusted-types-for");
  bool isRequired = false;
  if (d) eachWord(d->value, [&](std::string_view word) { isRequired |= equalsIgnoreAsciiCase(word, "'script'"); });
  return isRequired;
}

// The name of a policy as the directive lists it.
bool isTypePolicyName(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return isAsciiAlnum(c) || std::string_view("-#=_/@.%").find(c) != std::string_view::npos; });
}

// A URL as a report may show it.
std::string shown(const url::Url& u, bool isRedirected) {
  if (!u.isHttp()) return u.scheme();
  return isRedirected ? u.origin() : u.href(false);
}

}  // namespace

std::optional<Hash> Hash::parse(std::string_view text) {
  const size_t dash = text.find('-');
  if (dash == std::string_view::npos) return std::nullopt;
  Hash h;
  const std::string name = toAsciiLower(text.substr(0, dash));
  if (name == "sha256") {
    h.kind = Sha2::Sha256;
  } else if (name == "sha384") {
    h.kind = Sha2::Sha384;
  } else if (name == "sha512") {
    h.kind = Sha2::Sha512;
  } else {
    return std::nullopt;
  }
  h.value = text.substr(dash + 1);
  if (!isBase64(h.value)) return std::nullopt;
  std::replace(h.value.begin(), h.value.end(), '-', '+');
  std::replace(h.value.begin(), h.value.end(), '_', '/');
  return h;
}

Integrity::Integrity(std::string_view text) {
  eachWord(text, [&](std::string_view word) {
    // What comes after a question mark is for options, of which there are none.
    if (auto h = Hash::parse(word.substr(0, word.find('?')))) hashes_.push_back(std::move(*h));
  });
  Sha2 strongest = Sha2::Sha256;
  for (const Hash& h : hashes_) strongest = std::max(strongest, h.kind);
  std::erase_if(hashes_, [&](const Hash& h) { return h.kind != strongest; });
}

bool Integrity::matches(std::string_view data) const {
  if (hashes_.empty()) return true;
  const std::string value = base64(sha2(hashes_[0].kind, data));
  return std::any_of(hashes_.begin(), hashes_.end(), [&](const Hash& h) { return h.value == value; });
}

std::string_view directiveOf(Load what) {
  switch (what) {
    case Load::Connect: return "connect-src";
    case Load::Font: return "font-src";
    case Load::Image: return "img-src";
    case Load::Manifest: return "manifest-src";
    case Load::Media: return "media-src";
    case Load::Object: return "object-src";
    case Load::Script: return "script-src-elem";
    case Load::Style: return "style-src-elem";
    case Load::Worker: return "worker-src";
    case Load::Frame: return "frame-src";
  }
  return {};
}

std::string_view directiveOf(Inline what) {
  switch (what) {
    case Inline::Script:
    case Inline::Navigation: return "script-src-elem";
    case Inline::ScriptAttribute: return "script-src-attr";
    case Inline::Style: return "style-src-elem";
    case Inline::StyleAttribute: return "style-src-attr";
  }
  return {};
}

SourceList SourceList::parse(std::string_view text) {
  SourceList list;
  eachWord(text, [&](std::string_view word) {
    if (word.size() > 1 && word.front() == '\'' && word.back() == '\'') {
      const std::string_view inside = word.substr(1, word.size() - 2);
      const std::string name = toAsciiLower(inside);
      if (name == "self") {
        list.hasSelf = true;
      } else if (name == "unsafe-inline") {
        list.isInlineAllowed = true;
      } else if (name == "unsafe-eval") {
        list.isEvalAllowed = true;
      } else if (name == "trusted-types-eval") {
        list.isTrustedEvalAllowed = true;
      } else if (name == "strict-dynamic") {
        list.isStrictDynamic = true;
      } else if (name == "unsafe-hashes") {
        list.hasUnsafeHashes = true;
      } else if (name == "report-sample") {
        list.isSampleWanted = true;
      } else if (name.starts_with("nonce-")) {
        if (isBase64(inside.substr(6))) list.nonces.emplace_back(inside.substr(6));
      } else if (auto hash = Hash::parse(inside)) {
        list.hashes.push_back(std::move(*hash));
      }
      return;  // 'none' and what is not known allow nothing
    }
    if (word == "*") return void(list.urls.emplace_back(word));
    if (word.ends_with(':') && isScheme(word.substr(0, word.size() - 1))) return void(list.urls.push_back(toAsciiLower(word)));
    const auto h = hostSource(word);
    if (!h) return;
    list.urls.push_back(toAsciiLower(word.substr(0, word.size() - h->path.size())) + std::string(h->path));
  });
  return list;
}

bool SourceList::hasNonce(std::string_view nonce) const {
  return !nonce.empty() && std::find(nonces.begin(), nonces.end(), nonce) != nonces.end();
}

bool SourceList::matches(const url::Url& target, const url::Url& self, bool isRedirected) const {
  // A blob: URL has the origin of the page, but could be made from anything.
  if (hasSelf && target.scheme() != "blob") {
    if (target.origin() != "null" && target.origin() == self.origin()) return true;
    const bool isStandardPort = target.effectivePort() == defaultPort(target.scheme()) && self.effectivePort() == defaultPort(self.scheme());
    if (self.hasHost() && target.host() == self.host() && (target.effectivePort() == self.effectivePort() || isStandardPort) &&
        (target.scheme() == "https" || target.scheme() == "wss" || (self.scheme() == "http" && target.scheme() == "ws"))) {
      return true;
    }
  }
  return std::any_of(urls.begin(), urls.end(), [&](const std::string& s) { return sourceMatches(s, target, self, isRedirected); });
}

std::optional<Policy> Policy::parse(std::string_view text, bool isReportOnly) {
  Policy p;
  p.text_ = trimmed(text);
  p.isReportOnly_ = isReportOnly;
  eachPart(text, ';', [&](std::string_view part) {
    size_t end = 0;
    while (end < part.size() && !isSpace(part[end])) ++end;
    if (end == 0) return;
    Directive d{.name = toAsciiLower(part.substr(0, end)), .value = std::string(trimmed(part.substr(end))), .sources = {}};
    if (p.find(d.name)) return;  // only the first counts
    d.sources = SourceList::parse(d.value);
    p.directives_.push_back(std::move(d));
  });
  if (p.directives_.empty()) return std::nullopt;
  return p;
}

const Directive* Policy::find(std::string_view name) const {
  for (const Directive& d : directives_) {
    if (d.name == name) return &d;
  }
  return nullptr;
}

const Directive* Policy::sourcesFor(std::string_view name) const {
  for (const std::string_view n : fallbacks(name)) {
    if (const Directive* d = find(n)) return d;
  }
  return nullptr;
}

void Policy::limitToMeta() {
  std::erase_if(directives_, [](const Directive& d) { return d.name == "report-uri" || d.name == "frame-ancestors" || d.name == "sandbox"; });
}

void Policies::addHeader(std::string_view value, bool isReportOnly) {
  eachPart(value, ',', [&](std::string_view part) {
    if (auto p = Policy::parse(part, isReportOnly); p && policies_.size() < kMaxPolicies) {
      policies_.push_back(std::move(*p));
      hasHeader_ = true;
    }
  });
}

void Policies::addMeta(std::string_view content) {
  auto p = Policy::parse(content, false);
  if (!p) return;
  p->limitToMeta();
  if (!p->isEmpty() && policies_.size() < kMaxPolicies) policies_.push_back(std::move(*p));
}

uint32_t Policies::sandbox() const {
  uint32_t flags = 0;
  for (const Policy& p : policies_) {
    const Directive* d = p.isReportOnly() ? nullptr : p.find("sandbox");
    if (d) flags |= parseSandbox(d->value);
  }
  return flags;
}

bool Policies::has(std::string_view directive) const {
  return std::any_of(policies_.begin(), policies_.end(), [&](const Policy& p) { return !p.isReportOnly() && p.find(directive); });
}

bool Policies::allowsLoad(Load what, const url::Url& target, const url::Url& self, const Credentials& credentials,
                          std::vector<Violation>* violations, bool isRedirected) const {
  bool isAllowed = true;
  for (const Policy& p : policies_) {
    const Directive* d = p.sourcesFor(directiveOf(what));
    if (!d || allowsLoadIn(d->sources, what, target, self, credentials, isRedirected)) continue;
    isAllowed &= p.isReportOnly();
    report(violations, policies_, p, directiveOf(what), nullptr, shown(target, isRedirected || (what == Load::Frame && target.origin() != self.origin())), "");
  }
  return isAllowed;
}

bool Policies::allowsInline(Inline what, std::string_view source, const Credentials& credentials,
                            std::vector<Violation>* violations) const {
  bool isAllowed = true;
  for (const Policy& p : policies_) {
    const Directive* d = p.sourcesFor(directiveOf(what));
    if (!d || allowsInlineIn(d->sources, what, source, credentials)) continue;
    isAllowed &= p.isReportOnly();
    report(violations, policies_, p, directiveOf(what), &d->sources, "inline", source);
  }
  return isAllowed;
}

bool Policies::allowsEval(std::string_view source, std::vector<Violation>* violations) const {
  bool isAllowed = true;
  const bool isTrusted = std::any_of(policies_.begin(), policies_.end(), [](const Policy& p) { return !p.isReportOnly() && requiresTrustedTypesIn(p); });
  for (const Policy& p : policies_) {
    const Directive* d = p.sourcesFor("script-src");
    if (!d || d->sources.isEvalAllowed || (d->sources.isTrustedEvalAllowed && isTrusted)) continue;
    isAllowed &= p.isReportOnly();
    report(violations, policies_, p, "script-src", &d->sources, "eval", source);
  }
  return isAllowed;
}

bool Policies::requiresTrustedTypes() const { return std::any_of(policies_.begin(), policies_.end(), requiresTrustedTypesIn); }

bool Policies::allowsUntrusted(std::string_view sink, std::string_view source, std::vector<Violation>* violations) const {
  // Those from new Function() all start in the same way.
  if (sink == "Function") {
    for (const std::string_view start : {"function anonymous", "async function anonymous", "function* anonymous", "async function* anonymous"}) {
      if (!source.starts_with(start)) continue;
      source.remove_prefix(start.size());
      break;
    }
  }
  bool isAllowed = true;
  for (const Policy& p : policies_) {
    if (!requiresTrustedTypesIn(p)) continue;
    isAllowed &= p.isReportOnly();
    report(violations, policies_, p, "require-trusted-types-for", nullptr, "trusted-types-sink", "");
    if (violations) violations->back().sample = std::string(sink) + "|" + cleanText(source, kSampleSize);
  }
  return isAllowed;
}

bool Policies::allowsTrustedTypePolicy(std::string_view name, bool isKnown, std::vector<Violation>* violations) const {
  bool isAllowed = true;
  for (const Policy& p : policies_) {
    const Directive* d = p.find("trusted-types");
    if (!d) continue;
    bool isListed = false, canRepeat = false;
    eachWord(d->value, [&](std::string_view word) {
      isListed |= word == "*" || (word == name && isTypePolicyName(word));
      canRepeat |= equalsIgnoreAsciiCase(word, "'allow-duplicates'");
    });
    if (isListed && (!isKnown || canRepeat)) continue;
    isAllowed &= p.isReportOnly();
    report(violations, policies_, p, "trusted-types", nullptr, "trusted-types-policy", "");
    if (violations) violations->back().sample = cleanText(name, kSampleSize);
  }
  return isAllowed;
}

bool Policies::allowsTarget(std::string_view directive, const url::Url& target, const url::Url& self,
                            std::vector<Violation>* violations, bool isRedirected) const {
  bool isAllowed = true;
  for (const Policy& p : policies_) {
    const Directive* d = p.sourcesFor(directive);
    if (!d || d->sources.matches(target, self, isRedirected)) continue;
    isAllowed &= p.isReportOnly();
    report(violations, policies_, p, directive, nullptr, shown(target, isRedirected), "");
  }
  return isAllowed;
}

Violation Policies::violationOf(size_t index, Load what, const url::Url& target) const {
  std::vector<Violation> out;
  if (index < policies_.size()) report(&out, policies_, policies_[index], directiveOf(what), nullptr, shown(target, false), "");
  return out.empty() ? Violation{} : std::move(out[0]);
}

bool Policies::upgradesRequests() const {
  return std::any_of(policies_.begin(), policies_.end(), [](const Policy& p) { return !p.isReportOnly() && p.find("upgrade-insecure-requests"); });
}

}  // namespace twb::csp
