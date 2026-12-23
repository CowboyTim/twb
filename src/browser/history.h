#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "storage/record_log.h"

namespace twb::browser {

struct Visited {
  std::string title;
  int64_t last = 0;  // seconds since 1970
  uint32_t count = 0;
  uint32_t typed = 0;  // how often the user entered the address
  template <typename V> void visit(V& v) { v(title, last, count, typed); }
};

struct HistoryItem {
  std::string url;
  Visited visited;
};

// The pages that the user has been to, one entry for each URL.
class History {
 public:
  static constexpr int64_t kMaxAge = 180 * 86400;
  static constexpr size_t kMaxItems = 50'000;

  // Kept in this file, or only in memory if the path is empty.
  explicit History(const std::string& path, int64_t now);

  void add(const std::string& url, const std::string& title, bool typed, int64_t now);
  void setTitle(const std::string& url, const std::string& title);
  void remove(const std::string& url);
  void clear();
  size_t size() const { return items_.size(); }

  // Those with every word of the query in the URL or title, the last visited first.
  std::vector<HistoryItem> find(std::string_view query, size_t skip, size_t count) const;
  // Likely ends of what the user is typing, the best first.
  std::vector<HistoryItem> suggest(std::string_view typed, size_t count, int64_t now) const;

 private:
  void save(const std::string& url, const Visited& v);
  void limit(int64_t now);

  std::unordered_map<std::string, Visited> items_;
  std::unique_ptr<storage::RecordLog> log_;
};

// Whether every word of the query is in one of the texts, whatever its case.
bool matchesWords(std::string_view query, std::string_view url, std::string_view title);

}  // namespace twb::browser
