#pragma once

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "url/url.h"

namespace twb::bindings {

class Context;

// What a page says that the names of modules stand for, as in
// <script type=importmap>.
class ImportMap {
 public:
  // Adds what the text says. What has been said before counts more, and what a name
  // has once stood for it keeps. Throws if the text makes no sense.
  void add(Context& c, const std::string& json, const url::Url& base);

  // The URL that the name stands for in the module at `base`. If there is none, `problem`
  // says why.
  std::optional<std::string> resolve(const std::string& base, const std::string& name, std::string& problem);

  // The hashes that the module at this URL has to match, or nothing.
  std::string integrity(const std::string& url) const;

 private:
  // The longest names are found first. Null: it may not be used.
  using Names = std::map<std::string, std::optional<std::string>, std::greater<>>;
  struct Used {
    std::string base, name;
    bool canBePrefixed = false;  // unless it is a URL without a path in the usual sense
    auto operator<=>(const Used&) const = default;
  };

  Names names_;
  std::map<std::string, Names, std::greater<>> scopes_;
  std::map<std::string, std::string> integrity_;
  std::set<Used> used_;
};

}  // namespace twb::bindings
