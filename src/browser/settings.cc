#include "browser/settings.h"

#include <cstdio>

#include "base/log.h"
#include "storage/file.h"

namespace twb::browser {

using storage::Json;

Settings::Settings(std::string path) : path_(std::move(path)) {
  const auto text = path_.empty() ? std::nullopt : storage::readFile(path_);
  if (!text) return;
  const auto json = Json::parse(*text);
  if (!json || !json->asObject()) {
    TWB_LOG(Error) << path_ << " cannot be read; keeping it as .unknown";
    ::rename(path_.c_str(), (path_ + ".unknown").c_str());
    return;
  }
  for (const auto& [name, value] : *json->asObject()) {
    // What cannot be used keeps its default.
    if (const std::string* s = value.asString()) apply(name, *s);
  }
  all_ = *json->asObject();
}

bool Settings::apply(std::string_view name, std::string_view value) {
  const bool isYes = value == "yes";
  const bool isYesOrNo = isYes || value == "no";
  if (name == "searchEngine") {
    for (const SearchEngine& e : kSearchEngines) {
      if (value != e.id) continue;
      searchEngine_ = &e;
      return true;
    }
  } else if (name == "allowThirdPartyCookies" && isYesOrNo) {
    thirdPartyCookies_ = isYes;
    return true;
  } else if (name == "runScripts" && isYesOrNo) {
    runsScripts_ = isYes;
    return true;
  } else if (name == "keepHistory" && isYesOrNo) {
    keepsHistory_ = isYes;
    return true;
  } else if (name == "showBookmarksBar" && isYesOrNo) {
    showsBookmarksBar_ = isYes;
    return true;
  } else if (name == "suggestPages" && isYesOrNo) {
    suggestsPages_ = isYes;
    return true;
  }
  return false;
}

bool Settings::set(std::string_view name, std::string_view value) {
  if (!apply(name, value)) return false;
  const auto put = [&](const std::string& key, Json v) {
    for (auto& [k, old] : all_) {
      if (k == key) return void(old = std::move(v));
    }
    all_.emplace_back(key, std::move(v));
  };
  put("version", 1);
  put(std::string(name), std::string(value));
  if (!path_.empty()) storage::replaceFile(path_, Json(all_).toString(true));
  return true;
}

}  // namespace twb::browser
