#include "browser/address.h"

#include <algorithm>

#include "base/strings.h"

namespace twb::browser {
namespace {

std::string_view trimmed(std::string_view s) {
  constexpr std::string_view kSpace = " \t\r\n\f";
  const size_t first = s.find_first_not_of(kSpace);
  return first == std::string_view::npos ? "" : s.substr(first, s.find_last_not_of(kSpace) - first + 1);
}

bool isLocal(const url::Url& url) {
  const std::string host = url.host();
  return host == "localhost" || host.ends_with(".localhost") || host.starts_with("127.") || host == "[::1]";
}

std::string percentDecode(std::string_view s) {
  const auto digit = [](char c) {
    const char l = asciiLower(c);
    return isAsciiDigit(c) ? c - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
  };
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

}  // namespace

std::string percentEncode(std::string_view text) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const char c : text) {
    if (isAsciiAlnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      out += {'%', kHex[static_cast<uint8_t>(c) >> 4], kHex[c & 15]};
    }
  }
  return out;
}

Address interpretAddress(std::string_view input, const std::string& searchPrefix) {
  const std::string typed(trimmed(input));
  const auto open = [](const url::Url& u, bool isGuess = false) {
    return Address{Address::Kind::Open, u.href(), isGuess};
  };
  const auto search = [&] {
    return Address{Address::Kind::Open, searchPrefix + percentEncode(typed), false};
  };
  const Address unsupported{Address::Kind::Unsupported, typed, false};
  if (typed.empty()) return unsupported;

  const bool hasSpace = typed.find_first_of(" \t") != std::string::npos;
  const auto whole = url::Url::parse(typed);
  if (whole && whole->isHttp() && (!hasSpace || typed.find("://") != std::string::npos)) return open(*whole);
  if (whole && whole->scheme() == "twb") {
    // Parameters may cause something to happen, so they are not for typing.
    return open(*url::Url::parse("twb:" + whole->path()));
  }

  // "localhost:8080" only seems to have a scheme.
  const size_t colon = typed.find(':');
  const bool hasPort = colon != std::string::npos && colon + 1 < typed.size() && isAsciiDigit(typed[colon + 1]);
  const bool hasScheme = colon != std::string::npos && !hasPort && typed.find_first_of("./? ") > colon;
  if (hasScheme && !hasSpace) return unsupported;

  // A user name in front is more likely part of an e-mail address.
  const auto guess = hasSpace ? std::nullopt : url::Url::parse("https://" + typed);
  if (guess && !guess->host().empty()) {
    const std::string host = guess->host();
    const bool looksLikeOne = hasPort || typed.find('/') != std::string::npos || host.starts_with('[') ||
                              isLocal(*guess) || (typed.find('.') != std::string::npos && !typed.ends_with('.'));
    if ((looksLikeOne && guess->username().empty()) || searchPrefix.empty()) {
      if (isLocal(*guess)) return open(*url::Url::parse("http://" + typed));
      return open(*guess, true);
    }
  }
  return searchPrefix.empty() ? unsupported : search();
}

std::string InternalUrl::get(const std::string& name) const {
  const auto it = parameters.find(name);
  return it == parameters.end() ? "" : it->second;
}

std::optional<InternalUrl> parseInternal(const url::Url& url) {
  if (url.scheme() != "twb") return std::nullopt;
  InternalUrl out;
  out.page = url.path();
  std::string_view query = url.query() ? std::string_view(*url.query()) : "";
  while (!query.empty()) {
    const std::string_view part = query.substr(0, query.find('&'));
    query.remove_prefix(std::min(part.size() + 1, query.size()));
    const size_t equals = std::min(part.find('='), part.size());
    out.parameters[percentDecode(part.substr(0, equals))] =
        percentDecode(part.substr(std::min(equals + 1, part.size())));
  }
  return out;
}

}  // namespace twb::browser
