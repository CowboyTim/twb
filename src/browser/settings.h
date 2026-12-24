#pragma once

#include <string>
#include <string_view>

#include "storage/json.h"

namespace twb::browser {

struct SearchEngine {
  const char* id;
  const char* name;
  const char* prefix;  // of the URL that searches for the words after it
};
inline constexpr SearchEngine kSearchEngines[] = {
    {"none", "Do not search", ""},
    {"duckduckgo", "DuckDuckGo", "https://duckduckgo.com/?q="},
    {"google", "Google", "https://www.google.com/search?q="},
    {"bing", "Bing", "https://www.bing.com/search?q="},
    {"wikipedia", "Wikipedia", "https://en.wikipedia.org/w/index.php?search="},
};

class Settings {
 public:
  // Kept in this file, or only in memory if the path is empty.
  explicit Settings(std::string path);

  const SearchEngine& searchEngine() const { return *searchEngine_; }
  bool allowsThirdPartyCookies() const { return thirdPartyCookies_; }
  bool runsScripts() const { return runsScripts_; }  // those of web pages
  bool keepsHistory() const { return keepsHistory_; }
  // Whether the address bar lists pages that match what is typed.
  bool suggestsPages() const { return suggestsPages_; }
  bool showsBookmarksBar() const { return showsBookmarksBar_; }

  // Changes one by its name in the file. Returns false if there is no such
  // setting or value.
  bool set(std::string_view name, std::string_view value);

 private:
  bool apply(std::string_view name, std::string_view value);

  const std::string path_;
  // Everything in the file, also what this version does not know.
  storage::Json::Object all_;
  const SearchEngine* searchEngine_ = &kSearchEngines[0];
  bool thirdPartyCookies_ = false;
  bool runsScripts_ = true;
  bool keepsHistory_ = true;
  bool showsBookmarksBar_ = true;
  bool suggestsPages_ = true;
};

}  // namespace twb::browser
