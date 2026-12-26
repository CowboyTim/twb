// The parser follows the URL standard step by step, with its names for states
// and sets, to be easy to compare: https://url.spec.whatwg.org/
//
// It works on bytes instead of code points. That gives the same result, because
// all delimiters are ASCII and everything else is percent-encoded byte by byte.

#include "url/url.h"

#include <unicode/uidna.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <vector>

#include "base/log.h"
#include "base/strings.h"

namespace twb::url {
namespace {

// ---- Characters ----

constexpr bool isAlpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
constexpr bool isDigit(int c) { return c >= '0' && c <= '9'; }
constexpr int hexValue(int c) {
  if (isDigit(c)) return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

using ByteSet = std::array<bool, 256>;

constexpr ByteSet with(ByteSet set, std::string_view more) {
  for (const char c : more) set[static_cast<uint8_t>(c)] = true;
  return set;
}
constexpr ByteSet kC0ControlSet = [] {
  ByteSet set{};
  for (size_t i = 0; i < set.size(); ++i) set[i] = i < 0x20 || i > 0x7e;
  return set;
}();
constexpr ByteSet kFragmentSet = with(kC0ControlSet, " \"<>`");
constexpr ByteSet kQuerySet = with(kC0ControlSet, " \"#<>");
constexpr ByteSet kSpecialQuerySet = with(kQuerySet, "'");
constexpr ByteSet kPathSet = with(kQuerySet, "?^`{}");
constexpr ByteSet kUserinfoSet = with(kPathSet, "/:;=@[\\]|");

constexpr ByteSet kForbiddenHostSet =
    with(ByteSet{}, std::string_view("\0\t\n\r #/:<>?@[\\]^|", 17));
constexpr ByteSet kForbiddenDomainSet = [] {
  ByteSet set = with(kForbiddenHostSet, "%\x7f");
  for (size_t i = 0; i < 0x20; ++i) set[i] = true;
  return set;
}();

bool containsAny(std::string_view s, const ByteSet& set) {
  return std::any_of(s.begin(), s.end(), [&](char c) { return set[static_cast<uint8_t>(c)]; });
}
bool isAscii(std::string_view s) {
  return std::all_of(s.begin(), s.end(), [](char c) { return static_cast<uint8_t>(c) < 0x80; });
}

void percentEncode(std::string& out, char c, const ByteSet& set) {
  const auto b = static_cast<uint8_t>(c);
  if (!set[b]) {
    out += c;
    return;
  }
  constexpr char kHex[] = "0123456789ABCDEF";
  out += '%';
  out += kHex[b >> 4];
  out += kHex[b & 15];
}

std::string percentDecode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && hexValue(s[i + 1]) >= 0 && hexValue(s[i + 2]) >= 0) {
      out += static_cast<char>(hexValue(s[i + 1]) * 16 + hexValue(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

// Replaces invalid UTF-8 by U+FFFD, in the way the Encoding standard divides it.
std::string toValidUtf8(std::string_view s) {
  if (isAscii(s)) return std::string(s);
  std::string out;
  const auto at = [&](size_t i) { return i < s.size() ? static_cast<uint8_t>(s[i]) : 0; };
  for (size_t i = 0; i < s.size();) {
    const uint8_t b = at(i);
    const size_t length = b < 0x80 ? 1 : b >= 0xc2 && b < 0xe0 ? 2 : b >= 0xe0 && b < 0xf0 ? 3
                          : b >= 0xf0 && b < 0xf5 ? 4 : 0;
    // The second byte has a narrower range after some first bytes, which rules
    // out overlong forms, surrogates and values past U+10FFFF.
    uint8_t low = b == 0xe0 ? 0xa0 : b == 0xf0 ? 0x90 : 0x80;
    uint8_t high = b == 0xed ? 0x9f : b == 0xf4 ? 0x8f : 0xbf;
    size_t valid = 1;
    while (valid < length && at(i + valid) >= low && at(i + valid) <= high) {
      ++valid;
      low = 0x80;
      high = 0xbf;
    }
    if (valid == length) {
      out += s.substr(i, length);
    } else {
      out += "\xef\xbf\xbd";
    }
    i += valid;
  }
  return out;
}

// ---- Hosts ----

using Host = std::optional<std::string>;  // nullopt: failure

// "Domain parser" with beStrict false.
Host parseDomain(const std::string& domain) {
  std::string result;
  if (isAscii(domain)) {
    // Even with invalid punycode, as sites depend on it.
    result = toAsciiLower(domain);
  } else {
    static const UIDNA* const idna = [] {
      UErrorCode error = U_ZERO_ERROR;
      const UIDNA* opened = uidna_openUTS46(
          UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ | UIDNA_NONTRANSITIONAL_TO_ASCII, &error);
      TWB_CHECK(U_SUCCESS(error)) << u_errorName(error);
      return opened;
    }();
    // What CheckHyphens and VerifyDnsLength would find; both are off.
    constexpr uint32_t kIgnored = UIDNA_ERROR_EMPTY_LABEL | UIDNA_ERROR_LABEL_TOO_LONG |
                                  UIDNA_ERROR_DOMAIN_NAME_TOO_LONG | UIDNA_ERROR_LEADING_HYPHEN |
                                  UIDNA_ERROR_TRAILING_HYPHEN | UIDNA_ERROR_HYPHEN_3_4;
    if (domain.size() > INT32_MAX / 8) return std::nullopt;
    const auto size = static_cast<int32_t>(domain.size());
    result.resize(domain.size() + 64);
    for (;;) {
      UIDNAInfo info = UIDNA_INFO_INITIALIZER;
      UErrorCode error = U_ZERO_ERROR;
      const int32_t length =
          uidna_nameToASCII_UTF8(idna, domain.data(), size, result.data(),
                                 static_cast<int32_t>(result.size()), &info, &error);
      if (error == U_BUFFER_OVERFLOW_ERROR) {
        result.resize(static_cast<size_t>(length));
        continue;
      }
      if (U_FAILURE(error) || (info.errors & ~kIgnored)) return std::nullopt;
      result.resize(static_cast<size_t>(length));
      break;
    }
  }
  if (result.empty() || !isAscii(result) || containsAny(result, kForbiddenDomainSet)) {
    return std::nullopt;
  }
  return result;
}

std::vector<std::string_view> split(std::string_view s, char separator) {
  std::vector<std::string_view> parts;
  for (;;) {
    const size_t at = s.find(separator);
    parts.push_back(s.substr(0, at));
    if (at == std::string_view::npos) return parts;
    s.remove_prefix(at + 1);
  }
}

// Numbers too large for an address are all returned as 2^32.
std::optional<uint64_t> parseIpv4Number(std::string_view s) {
  if (s.empty()) return std::nullopt;
  int radix = 10;
  if (s.starts_with("0x") || s.starts_with("0X")) {
    s.remove_prefix(2);
    radix = 16;
  } else if (s.size() >= 2 && s[0] == '0') {
    s.remove_prefix(1);
    radix = 8;
  }
  uint64_t value = 0;
  for (const char c : s) {
    const int digit = hexValue(c);
    if (digit < 0 || digit >= radix) return std::nullopt;
    value = std::min(value * static_cast<uint64_t>(radix) + static_cast<uint64_t>(digit),
                     uint64_t{1} << 32);
  }
  return value;
}

bool endsInNumber(std::string_view domain) {
  if (domain.ends_with('.')) domain.remove_suffix(1);
  const std::string_view last = domain.substr(domain.rfind('.') + 1);
  return (!last.empty() && std::all_of(last.begin(), last.end(), isAsciiDigit)) ||
         parseIpv4Number(last).has_value();
}

Host parseIpv4(std::string_view s) {
  if (s.ends_with('.')) s.remove_suffix(1);
  const auto parts = split(s, '.');
  if (parts.size() > 4) return std::nullopt;
  uint64_t address = 0;
  for (size_t i = 0; i < parts.size(); ++i) {
    const auto number = parseIpv4Number(parts[i]);
    if (!number) return std::nullopt;
    if (i + 1 < parts.size()) {
      if (*number > 255) return std::nullopt;
      address += *number << (8 * (3 - i));
    } else {
      // The last part fills all remaining bytes.
      if (*number >= uint64_t{1} << (8 * (5 - parts.size()))) return std::nullopt;
      address += *number;
    }
  }
  std::string out;
  for (int shift = 24; shift >= 0; shift -= 8) {
    out += std::to_string((address >> shift) & 255);
    if (shift) out += '.';
  }
  return out;
}

using Ipv6 = std::array<uint16_t, 8>;

std::string serializeIpv6(const Ipv6& address) {
  // The first longest run of at least two zeros becomes "::".
  size_t runStart = address.size(), runLength = 1;
  for (size_t i = 0; i < address.size();) {
    size_t end = i;
    while (end < address.size() && address[end] == 0) ++end;
    if (end - i > runLength) {
      runStart = i;
      runLength = end - i;
    }
    i = std::max(end, i + 1);
  }
  std::string out = "[";
  for (size_t i = 0; i < address.size(); ++i) {
    if (i == runStart) {
      out += i == 0 ? "::" : ":";
      i += runLength - 1;
      continue;
    }
    char text[4];
    out.append(text, std::to_chars(text, text + sizeof text, address[i], 16).ptr);
    if (i != 7) out += ':';
  }
  return out + ']';
}

Host parseIpv6(std::string_view s) {
  Ipv6 address{};
  size_t piece = 0, p = 0;
  std::optional<size_t> compress;
  const auto at = [&](size_t i) { return i < s.size() ? s[i] : '\0'; };

  if (at(0) == ':') {
    if (at(1) != ':') return std::nullopt;
    p = 2;
    compress = ++piece;
  }
  while (p < s.size()) {
    if (piece == 8) return std::nullopt;
    if (s[p] == ':') {
      if (compress) return std::nullopt;
      ++p;
      compress = ++piece;
      continue;
    }
    int value = 0;
    size_t length = 0;
    for (; length < 4 && hexValue(at(p)) >= 0; ++p, ++length) value = value * 16 + hexValue(s[p]);

    if (at(p) == '.') {  // the rest is an IPv4 address
      if (length == 0 || piece > 6) return std::nullopt;
      p -= length;
      int seen = 0;
      while (p < s.size()) {
        if (seen > 0 && !(s[p] == '.' && seen < 4)) return std::nullopt;
        if (seen > 0) ++p;
        if (!isDigit(at(p))) return std::nullopt;
        int number = -1;
        for (; isDigit(at(p)); ++p) {
          if (number == 0) return std::nullopt;  // leading zero
          number = std::max(number, 0) * 10 + (s[p] - '0');
          if (number > 255) return std::nullopt;
        }
        address[piece] = static_cast<uint16_t>(address[piece] * 256 + number);
        if (++seen == 2 || seen == 4) ++piece;
      }
      if (seen != 4) return std::nullopt;
      break;
    }
    if (p < s.size()) {
      if (s[p] != ':' || ++p == s.size()) return std::nullopt;
    }
    address[piece++] = static_cast<uint16_t>(value);
  }
  if (compress) {
    const auto begin = address.begin() + static_cast<std::ptrdiff_t>(*compress);
    std::rotate(begin, address.begin() + static_cast<std::ptrdiff_t>(piece), address.end());
  } else if (piece != 8) {
    return std::nullopt;
  }
  return serializeIpv6(address);
}

Host parseHost(std::string_view input, bool isOpaque) {
  if (input.starts_with('[')) {
    if (!input.ends_with(']')) return std::nullopt;
    return parseIpv6(input.substr(1, input.size() - 2));
  }
  if (isOpaque) {
    if (containsAny(input, kForbiddenHostSet)) return std::nullopt;
    std::string out;
    for (const char c : input) percentEncode(out, c, kC0ControlSet);
    return out;
  }
  const Host domain = parseDomain(toValidUtf8(percentDecode(input)));
  if (domain && endsInNumber(*domain)) return parseIpv4(*domain);
  return domain;
}

// ---- Schemes and paths ----

struct SpecialScheme {
  std::string_view name;
  uint16_t port;
};
constexpr SpecialScheme kSpecialSchemes[] = {{"ftp", 21},   {"file", 0}, {"http", 80},
                                             {"https", 443}, {"ws", 80},  {"wss", 443}};

const SpecialScheme* findSpecial(std::string_view scheme) {
  for (const SpecialScheme& s : kSpecialSchemes) {
    if (s.name == scheme) return &s;
  }
  return nullptr;
}

bool isWindowsDriveLetter(std::string_view s) {
  return s.size() == 2 && isAlpha(s[0]) && (s[1] == ':' || s[1] == '|');
}
bool startsWithWindowsDriveLetter(std::string_view s) {
  return isWindowsDriveLetter(s.substr(0, 2)) &&
         (s.size() == 2 || std::string_view("/\\?#").find(s[2]) != std::string_view::npos);
}
bool isNormalizedDriveLetter(std::string_view s) { return isWindowsDriveLetter(s) && s[1] == ':'; }

// "." and "%2e" count the same. Returns 0 if the segment has anything else.
int countDots(std::string_view segment) {
  int dots = 0;
  while (!segment.empty()) {
    const bool encoded = equalsIgnoreAsciiCase(segment.substr(0, 3), "%2e");
    if (!encoded && segment[0] != '.') return 0;
    segment.remove_prefix(encoded ? 3 : 1);
    if (++dots > 2) return 0;
  }
  return dots;
}

}  // namespace

// The "basic URL parser" without the parts that serve only scripts and
// encodings other than UTF-8.
class UrlParser {
 public:
  explicit UrlParser(const Url* base) : base_(base) {}

  std::optional<Url> run(std::string_view input) {
    const auto isTrimmed = [](char c) { return static_cast<uint8_t>(c) <= 0x20; };
    while (!input.empty() && isTrimmed(input.front())) input.remove_prefix(1);
    while (!input.empty() && isTrimmed(input.back())) input.remove_suffix(1);
    in_ = toValidUtf8(input);
    std::erase_if(in_, [](char c) { return c == '\t' || c == '\n' || c == '\r'; });

    // The last step sees the end of the input, unless it goes back from there.
    for (pos_ = 0;; ++pos_) {
      if (!step()) return std::nullopt;
      if (pos_ == in_.size()) break;
    }
    if (!opaque_) {
      for (const std::string& segment : path_) url_.path_ += '/' + segment;
    }
    return std::move(url_);
  }

 private:
  enum class State {
    SchemeStart, Scheme, NoScheme, SpecialRelativeOrAuthority, PathOrAuthority, Relative,
    RelativeSlash, SpecialAuthoritySlashes, SpecialAuthorityIgnoreSlashes, Authority, Host, Port,
    File, FileSlash, FileHost, PathStart, Path, OpaquePath, Query, Fragment,
  };
  static constexpr int kEof = -1;

  int at(size_t i) const { return i < in_.size() ? static_cast<uint8_t>(in_[i]) : kEof; }
  std::string_view fromHere() const { return std::string_view(in_).substr(pos_); }
  bool isSpecial() const { return special_ != nullptr; }
  bool isSlash(int c) const { return c == '/' || (isSpecial() && c == '\\'); }
  bool endsAuthority(int c) const { return c == kEof || c == '?' || c == '#' || isSlash(c); }

  void setScheme(const std::string& scheme) {
    url_.scheme_ = scheme;
    special_ = findSpecial(scheme);
  }

  // Goes to a state that looks at the current character again. pos_ wraps
  // around at 0, and the loop's increment undoes that.
  void again(State state) {
    state_ = state;
    --pos_;
  }

  void startQuery() {
    url_.query_.emplace();
    state_ = State::Query;
  }
  void startFragment() {
    url_.fragment_.emplace();
    state_ = State::Fragment;
  }

  void copyBaseAuthority() {
    url_.username_ = base_->username_;
    url_.password_ = base_->password_;
    url_.host_ = base_->host_;
    url_.port_ = base_->port_;
  }
  // The base must not have an opaque path.
  std::vector<std::string> basePath() const {
    std::vector<std::string> out;
    if (base_->path_.empty()) return out;
    for (const std::string_view s : split(std::string_view(base_->path_).substr(1), '/')) {
      out.emplace_back(s);
    }
    return out;
  }
  bool baseIsOpaque() const { return !base_->host_ && !base_->path_.starts_with('/'); }

  void shortenPath() {
    if (path_.empty()) return;
    if (url_.scheme_ == "file" && path_.size() == 1 && isNormalizedDriveLetter(path_[0])) return;
    path_.pop_back();
  }

  // Handles one character. Returns false if the URL is invalid.
  bool step() {
    const int c = at(pos_);
    const char ch = static_cast<char>(c);
    switch (state_) {
      case State::SchemeStart:
        if (isAlpha(c)) {
          buffer_ += asciiLower(ch);
          state_ = State::Scheme;
        } else {
          again(State::NoScheme);
        }
        return true;

      case State::Scheme:
        if (isAlpha(c) || isDigit(c) || c == '+' || c == '-' || c == '.') {
          buffer_ += asciiLower(ch);
          return true;
        }
        if (c != ':') {  // start over
          buffer_.clear();
          state_ = State::NoScheme;
          pos_ = static_cast<size_t>(-1);
          return true;
        }
        setScheme(buffer_);
        buffer_.clear();
        if (url_.scheme_ == "file") {
          state_ = State::File;
        } else if (isSpecial()) {
          state_ = base_ && base_->scheme_ == url_.scheme_ ? State::SpecialRelativeOrAuthority
                                                          : State::SpecialAuthoritySlashes;
        } else if (at(pos_ + 1) == '/') {
          state_ = State::PathOrAuthority;
          ++pos_;
        } else {
          opaque_ = true;
          state_ = State::OpaquePath;
        }
        return true;

      case State::NoScheme:
        if (!base_ || (baseIsOpaque() && c != '#')) return false;
        if (baseIsOpaque()) {
          setScheme(base_->scheme_);
          opaque_ = true;
          url_.path_ = base_->path_;
          url_.query_ = base_->query_;
          startFragment();
        } else {
          again(base_->scheme_ == "file" ? State::File : State::Relative);
        }
        return true;

      case State::SpecialRelativeOrAuthority:
        if (c == '/' && at(pos_ + 1) == '/') {
          state_ = State::SpecialAuthorityIgnoreSlashes;
          ++pos_;
        } else {
          again(State::Relative);
        }
        return true;

      case State::PathOrAuthority:
        if (c == '/') {
          state_ = State::Authority;
        } else {
          again(State::Path);
        }
        return true;

      case State::Relative:
        setScheme(base_->scheme_);
        if (isSlash(c)) {
          state_ = State::RelativeSlash;
          return true;
        }
        copyBaseAuthority();
        relativeToBasePath(c);
        return true;

      case State::RelativeSlash:
        if (isSpecial() && isSlash(c)) {
          state_ = State::SpecialAuthorityIgnoreSlashes;
        } else if (c == '/') {
          state_ = State::Authority;
        } else {
          copyBaseAuthority();
          again(State::Path);
        }
        return true;

      case State::SpecialAuthoritySlashes:
        if (c == '/' && at(pos_ + 1) == '/') {
          state_ = State::SpecialAuthorityIgnoreSlashes;
          ++pos_;
        } else {
          again(State::SpecialAuthorityIgnoreSlashes);
        }
        return true;

      case State::SpecialAuthorityIgnoreSlashes:
        if (c != '/' && c != '\\') again(State::Authority);
        return true;

      case State::Authority:
        if (c == '@') {
          if (atSignSeen_) buffer_.insert(0, "%40");
          atSignSeen_ = true;
          for (const char b : buffer_) {
            if (b == ':' && !passwordTokenSeen_) {
              passwordTokenSeen_ = true;
            } else {
              percentEncode(passwordTokenSeen_ ? url_.password_ : url_.username_, b, kUserinfoSet);
            }
          }
          buffer_.clear();
        } else if (endsAuthority(c)) {
          if (atSignSeen_ && buffer_.empty()) return false;
          pos_ -= buffer_.size() + 1;  // back to the start of the host
          buffer_.clear();
          state_ = State::Host;
        } else {
          buffer_ += ch;
        }
        return true;

      case State::Host:
        if (c == ':' && !insideBrackets_) {
          if (buffer_.empty() || !setHost()) return false;
          state_ = State::Port;
        } else if (endsAuthority(c)) {
          if ((isSpecial() && buffer_.empty()) || !setHost()) return false;
          again(State::PathStart);
        } else {
          if (c == '[') insideBrackets_ = true;
          if (c == ']') insideBrackets_ = false;
          buffer_ += ch;
        }
        return true;

      case State::Port:
        if (isDigit(c)) {
          buffer_ += ch;
          return true;
        }
        if (!endsAuthority(c)) return false;
        if (!buffer_.empty()) {
          uint16_t port = 0;
          if (std::from_chars(buffer_.data(), buffer_.data() + buffer_.size(), port).ec !=
              std::errc()) {
            return false;
          }
          if (!special_ || port != special_->port) url_.port_ = port;
          buffer_.clear();
        }
        again(State::PathStart);
        return true;

      case State::File:
        setScheme("file");
        url_.host_ = "";
        if (isSlash(c)) {
          state_ = State::FileSlash;
        } else if (base_ && base_->scheme_ == "file") {
          url_.host_ = base_->host_;
          relativeToBasePath(c);
        } else {
          again(State::Path);
        }
        return true;

      case State::FileSlash:
        if (isSlash(c)) {
          state_ = State::FileHost;
          return true;
        }
        if (base_ && base_->scheme_ == "file") {
          url_.host_ = base_->host_;
          if (const auto path = basePath(); !startsWithWindowsDriveLetter(fromHere()) &&
                                            !path.empty() && isNormalizedDriveLetter(path[0])) {
            path_.push_back(path[0]);
          }
        }
        again(State::Path);
        return true;

      case State::FileHost:
        if (!endsAuthority(c)) {
          buffer_ += ch;
        } else if (isWindowsDriveLetter(buffer_)) {
          again(State::Path);  // where buffer_ becomes the first segment
        } else {
          if (!buffer_.empty()) {
            if (!setHost()) return false;
            if (url_.host_ == "localhost") url_.host_ = "";
          }
          again(State::PathStart);
        }
        return true;

      case State::PathStart:
        if (isSpecial()) {
          state_ = State::Path;
          if (!isSlash(c)) --pos_;
        } else if (c == '?') {
          startQuery();
        } else if (c == '#') {
          startFragment();
        } else if (c != kEof) {
          state_ = State::Path;
          if (c != '/') --pos_;
        }
        return true;

      case State::Path:
        if (c != '?' && c != '#' && c != kEof && !isSlash(c)) {
          percentEncode(buffer_, ch, kPathSet);
          return true;
        }
        if (const int dots = countDots(buffer_)) {
          if (dots == 2) shortenPath();
          if (!isSlash(c)) path_.emplace_back();
        } else {
          if (url_.scheme_ == "file" && path_.empty() && isWindowsDriveLetter(buffer_)) {
            buffer_[1] = ':';
          }
          path_.push_back(buffer_);
        }
        buffer_.clear();
        if (c == '?') startQuery();
        if (c == '#') startFragment();
        return true;

      case State::OpaquePath:
        if (c == '?') {
          startQuery();
        } else if (c == '#') {
          startFragment();
        } else if (c == ' ') {
          // A space at the end would be lost when parsing the result again.
          const int next = at(pos_ + 1);
          url_.path_ += next == '?' || next == '#' ? "%20" : " ";
        } else if (c != kEof) {
          percentEncode(url_.path_, ch, kC0ControlSet);
        }
        return true;

      case State::Query:
        if (c == '#') {
          startFragment();
        } else if (c != kEof) {
          percentEncode(*url_.query_, ch, isSpecial() ? kSpecialQuerySet : kQuerySet);
        }
        return true;

      case State::Fragment:
        if (c != kEof) percentEncode(*url_.fragment_, ch, kFragmentSet);
        return true;
    }
    return false;
  }

  // Shared by the relative and file states.
  void relativeToBasePath(int c) {
    path_ = basePath();
    url_.query_ = base_->query_;
    if (c == '?') {
      startQuery();
    } else if (c == '#') {
      startFragment();
    } else if (c != kEof) {
      url_.query_.reset();
      if (url_.scheme_ == "file" && startsWithWindowsDriveLetter(fromHere())) {
        path_.clear();
      } else {
        shortenPath();
      }
      again(State::Path);
    }
  }

  bool setHost() {
    url_.host_ = parseHost(buffer_, !isSpecial());
    buffer_.clear();
    return url_.host_.has_value();
  }

  const Url* base_;
  Url url_;
  const SpecialScheme* special_ = nullptr;
  std::string in_, buffer_;
  std::vector<std::string> path_;  // unless opaque_, where url_.path_ is used
  size_t pos_ = 0;
  State state_ = State::SchemeStart;
  bool opaque_ = false;
  bool atSignSeen_ = false, passwordTokenSeen_ = false, insideBrackets_ = false;
};

std::optional<Url> Url::parse(std::string_view input, const Url* base) {
  return UrlParser(base).run(input);
}

std::string Url::href(bool withFragment) const {
  std::string out = scheme_ + ':';
  if (host_) {
    out += "//";
    if (!username_.empty() || !password_.empty()) {
      out += username_;
      if (!password_.empty()) out += ':' + password_;
      out += '@';
    }
    out += *host_;
    if (port_) out += ':' + std::to_string(*port_);
  } else if (path_.starts_with("//")) {
    out += "/.";  // or the path would be taken for a host
  }
  out += path_;
  if (query_) out += '?' + *query_;
  if (withFragment && fragment_) out += '#' + *fragment_;
  return out;
}

std::string Url::path() const { return path_; }

uint16_t Url::effectivePort() const {
  if (port_) return *port_;
  const SpecialScheme* special = findSpecial(scheme_);
  return special ? special->port : 0;
}

std::string Url::origin() const {
  if (scheme_ == "blob") {
    const auto inner = parse(path_);
    return inner && inner->isHttp() ? inner->origin() : "null";
  }
  if (scheme_ == "file" || !findSpecial(scheme_)) return "null";
  return scheme_ + "://" + host() + (port_ ? ':' + std::to_string(*port_) : "");
}

std::string Url::site() const {
  if (scheme_ == "blob") {
    const auto inner = parse(path_);
    return inner && inner->isHttp() ? inner->site() : "null";
  }
  if (scheme_ == "file" || !findSpecial(scheme_)) return "null";
  const std::string domain = registrableDomain(host());
  return scheme_ + "://" + (domain.empty() ? host() : domain);
}

std::optional<ReferrerPolicy> referrerPolicyFrom(std::string_view word) {
  constexpr std::pair<std::string_view, ReferrerPolicy> kNames[] = {
      {"no-referrer", ReferrerPolicy::NoReferrer},
      {"no-referrer-when-downgrade", ReferrerPolicy::NoReferrerWhenDowngrade},
      {"same-origin", ReferrerPolicy::SameOrigin},
      {"origin", ReferrerPolicy::Origin},
      {"strict-origin", ReferrerPolicy::StrictOrigin},
      {"origin-when-cross-origin", ReferrerPolicy::OriginWhenCrossOrigin},
      {"strict-origin-when-cross-origin", ReferrerPolicy::StrictOriginWhenCrossOrigin},
      {"unsafe-url", ReferrerPolicy::UnsafeUrl}};
  for (const auto& [name, policy] : kNames) {
    if (equalsIgnoreAsciiCase(name, word)) return policy;
  }
  return std::nullopt;
}

std::optional<ReferrerPolicy> referrerPolicyFromHeader(std::string_view value) {
  std::optional<ReferrerPolicy> out;
  while (!value.empty()) {
    const size_t end = std::min(value.find(','), value.size());
    if (const auto p = referrerPolicyFrom(trimHttpSpace(value.substr(0, end)))) out = p;
    value.remove_prefix(std::min(end + 1, value.size()));
  }
  return out;
}

std::string referrerFor(const Url& page, const Url& target, ReferrerPolicy policy) {
  if (!page.isHttp()) return "";
  const std::string origin = page.origin();
  // Without user name, password and fragment.
  const auto full = [&] {
    std::string text = origin + page.path() + (page.query() ? "?" + *page.query() : "");
    return text.size() <= 4096 ? text : origin + "/";
  };
  const bool isSame = origin == target.origin();
  const bool isDowngrade = page.scheme() == "https" && target.scheme() == "http";
  switch (policy) {
    case ReferrerPolicy::NoReferrer: return "";
    case ReferrerPolicy::NoReferrerWhenDowngrade: return isDowngrade ? "" : full();
    case ReferrerPolicy::SameOrigin: return isSame ? full() : "";
    case ReferrerPolicy::Origin: return origin + "/";
    case ReferrerPolicy::StrictOrigin: return isDowngrade ? "" : origin + "/";
    case ReferrerPolicy::OriginWhenCrossOrigin: return isSame ? full() : origin + "/";
    case ReferrerPolicy::UnsafeUrl: return full();
    case ReferrerPolicy::Default:
    case ReferrerPolicy::StrictOriginWhenCrossOrigin: break;
  }
  return isDowngrade ? "" : isSame ? full() : origin + "/";
}

bool isBlockedPort(const Url& url) {
  constexpr uint16_t kPorts[] = {
      0,    1,    7,    9,    11,   13,   15,   17,   19,   20,   21,   22,   23,   25,   37,   42,   43,  53,  69,  77,  79,
      87,   95,   101,  102,  103,  104,  109,  110,  111,  113,  115,  117,  119,  123,  135,  137,  139, 143, 161, 179, 389,
      427,  465,  512,  513,  514,  515,  526,  530,  531,  532,  540,  548,  554,  556,  563,  587,  601, 636, 989, 990, 993,
      995,  1719, 1720, 1723, 2049, 3659, 4045, 4190, 5060, 5061, 6000, 6566, 6665, 6666, 6667, 6668, 6669, 6679, 6697, 10080};
  return url.port() && std::binary_search(std::begin(kPorts), std::end(kPorts), *url.port());
}

}  // namespace twb::url
