#include "browser/cache_match.h"

#include <optional>

namespace twb::browser {
namespace {

char lowerChar(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

std::string lowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = lowerChar(c);
  return out;
}

// Header names are compared without case.
bool sameName(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (lowerChar(a[i]) != lowerChar(b[i])) return false;
  }
  return true;
}

// The values of the headers with this name, in order, with commas between them. Nothing if there is no such header,
// which is not the same as an empty value.
std::optional<std::string> headerValue(const std::vector<ipc::CachedHeader>& headers, std::string_view name) {
  std::optional<std::string> value;
  for (const ipc::CachedHeader& h : headers) {
    if (!sameName(h.name, name)) continue;
    if (!value) {
      value = h.value;
    } else {
      value->append(", ");
      value->append(h.value);
    }
  }
  return value;
}

std::string_view trimSpaces(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

}  // namespace

bool cacheMatches(const ipc::CachedHead& entry, const ipc::CacheQuery& query) {
  // Only GET looks for an entry, unless the query ignores the method.
  if (!query.ignoresMethod && query.method != "GET") return false;
  if (cacheUrlKey(entry.url, query.ignoresSearch) != cacheUrlKey(query.url, query.ignoresSearch)) return false;
  if (query.ignoresVary) return true;
  std::vector<std::string> names;
  if (!parseVary(entry.vary, names)) return false;
  for (const std::string& name : names) {
    if (headerValue(entry.headers, name) != headerValue(query.headers, name)) return false;
  }
  return true;
}

ipc::CacheQuery cacheQueryOf(const ipc::CachedHead& head) {
  ipc::CacheQuery query;
  query.url = head.url;
  query.method = head.method;
  query.headers = head.headers;
  return query;
}

bool parseVary(std::string_view vary, std::vector<std::string>& names) {
  names.clear();
  size_t start = 0;
  while (start <= vary.size()) {
    size_t comma = vary.find(',', start);
    if (comma == std::string_view::npos) comma = vary.size();
    const std::string_view item = trimSpaces(vary.substr(start, comma - start));
    if (item == "*") return false;
    if (!item.empty()) names.push_back(lowerAscii(item));
    start = comma + 1;
  }
  return true;
}

std::string cacheUrlKey(std::string_view url, bool dropQuery) {
  if (const size_t hash = url.find('#'); hash != std::string_view::npos) url = url.substr(0, hash);
  if (dropQuery) {
    if (const size_t question = url.find('?'); question != std::string_view::npos) url = url.substr(0, question);
  }
  return std::string(url);
}

}  // namespace twb::browser
