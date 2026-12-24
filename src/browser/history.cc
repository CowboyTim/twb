#include "browser/history.h"

#include <algorithm>
#include <optional>

#include "base/strings.h"
#include "ipc/serialize.h"

namespace twb::browser {
namespace {

constexpr size_t kMaxUrl = 8192;

std::vector<std::string> wordsOf(std::string_view query) {
  std::vector<std::string> out;
  const std::string lower = toAsciiLower(query);
  for (size_t at = 0; at < lower.size();) {
    const size_t begin = lower.find_first_not_of(' ', at);
    if (begin == std::string::npos) break;
    at = std::min(lower.find(' ', begin), lower.size());
    out.push_back(lower.substr(begin, at - begin));
  }
  return out;
}

bool hasAll(const std::vector<std::string>& words, std::string_view url, std::string_view title) {
  const std::string u = toAsciiLower(url), t = toAsciiLower(title);
  return std::all_of(words.begin(), words.end(), [&](const std::string& w) {
    return u.find(w) != std::string::npos || t.find(w) != std::string::npos;
  });
}

// Without what people leave out when they type.
std::string_view shortened(std::string_view url) {
  if (const size_t slashes = url.find("://"); slashes != std::string_view::npos) url.remove_prefix(slashes + 3);
  if (url.starts_with("www.")) url.remove_prefix(4);
  return url;
}

}  // namespace

bool matchesWords(std::string_view query, std::string_view url, std::string_view title) {
  return hasAll(wordsOf(query), url, title);
}

History::History(const std::string& path, int64_t now) {
  if (path.empty()) return;
  log_ = storage::RecordLog::open(
      path,
      [&](std::string_view url, std::optional<std::string_view> value) {
        items_.erase(std::string(url));
        if (!value) return;
        auto v = ipc::decode<Visited>({reinterpret_cast<const uint8_t*>(value->data()), value->size()});
        if (v) items_.emplace(url, std::move(*v));
      },
      [this](const storage::RecordLog::Put& put) {
        for (const auto& [url, v] : items_) {
          const auto bytes = ipc::encode(v);
          put(url, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        }
      });
  limit(now);
}

void History::save(const std::string& url, const Visited& v) {
  if (!log_) return;
  const auto bytes = ipc::encode(v);
  log_->put(url, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

void History::add(const std::string& url, const std::string& title, bool typed, int64_t now) {
  if (url.size() > kMaxUrl) return;
  Visited& v = items_[url];
  if (!title.empty()) v.title = title;
  v.last = now;
  ++v.count;
  if (typed) ++v.typed;
  save(url, v);
  if (items_.size() > kMaxItems) limit(now);
}

void History::setTitle(const std::string& url, const std::string& title) {
  const auto it = items_.find(url);
  if (it == items_.end() || it->second.title == title) return;
  it->second.title = title;
  save(url, it->second);
}

void History::remove(const std::string& url) {
  if (items_.erase(url) && log_) log_->compact();  // leaves nothing of it in the file
}

void History::clear() {
  items_.clear();
  if (log_) log_->compact();
}

void History::limit(int64_t now) {
  const size_t before = items_.size();
  std::erase_if(items_, [&](const auto& i) { return i.second.last < now - kMaxAge; });
  if (items_.size() > kMaxItems) {
    std::vector<int64_t> times;
    for (const auto& [url, v] : items_) times.push_back(v.last);
    // Some room, so as not to do this again for the next page.
    const auto oldest = times.begin() + static_cast<std::ptrdiff_t>(times.size() - kMaxItems * 9 / 10);
    std::nth_element(times.begin(), oldest, times.end());
    std::erase_if(items_, [&](const auto& i) { return i.second.last < *oldest; });
  }
  if (items_.size() != before && log_) log_->compact();
}

std::vector<HistoryItem> History::find(std::string_view query, size_t skip, size_t count) const {
  const auto words = wordsOf(query);
  std::vector<const std::pair<const std::string, Visited>*> found;
  for (const auto& i : items_) {
    if (words.empty() || hasAll(words, i.first, i.second.title)) found.push_back(&i);
  }
  std::sort(found.begin(), found.end(), [](const auto* a, const auto* b) {
    return a->second.last != b->second.last ? a->second.last > b->second.last : a->first < b->first;
  });
  std::vector<HistoryItem> out;
  for (size_t i = skip; i < found.size() && out.size() < count; ++i) out.push_back({found[i]->first, found[i]->second});
  return out;
}

std::vector<HistoryItem> History::suggest(std::string_view typed, size_t count, int64_t now) const {
  const auto words = wordsOf(typed);
  const std::string start(shortened(toAsciiLower(typed)));
  if (words.empty()) return {};
  std::vector<std::pair<double, const std::pair<const std::string, Visited>*>> found;
  for (const auto& i : items_) {
    const Visited& v = i.second;
    if (!hasAll(words, i.first, v.title)) continue;
    const double age = static_cast<double>(std::max<int64_t>(0, now - v.last)) / 86400;
    double score = (v.count + 4.0 * v.typed) / (1 + age / 7);
    if (!start.empty() && toAsciiLower(shortened(i.first)).starts_with(start)) score = score * 10 + 10;
    found.emplace_back(score, &i);
  }
  const auto better = [](const auto& a, const auto& b) {
    if (a.first != b.first) return a.first > b.first;
    return a.second->first.size() != b.second->first.size() ? a.second->first.size() < b.second->first.size()
                                                            : a.second->first < b.second->first;
  };
  count = std::min(count, found.size());
  std::partial_sort(found.begin(), found.begin() + static_cast<std::ptrdiff_t>(count), found.end(), better);
  std::vector<HistoryItem> out;
  for (size_t i = 0; i < count; ++i) out.push_back({found[i].second->first, found[i].second->second});
  return out;
}

}  // namespace twb::browser
