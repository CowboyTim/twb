#include "browser/profile.h"

#include <cstdlib>
#include <ctime>
#include <iostream>

#include "storage/file.h"

namespace twb::browser {
namespace {

std::string fromEnvironment(const char* variable, const char* inHome) {
  // Relative paths are to be ignored, says the specification.
  if (const char* v = std::getenv(variable); v && v[0] == '/') return std::string(v) + "/twb";
  if (const char* home = std::getenv("HOME"); home && home[0] == '/') return std::string(home) + inHome + "/twb";
  return "";
}

std::string within(const std::string& directory, const char* name) {
  return directory.empty() ? "" : directory + "/" + name;
}

}  // namespace

std::string Profile::defaultDirectory() { return fromEnvironment("XDG_DATA_HOME", "/.local/share"); }
std::string Profile::defaultCacheDirectory() { return fromEnvironment("XDG_CACHE_HOME", "/.cache"); }

std::unique_ptr<Profile> Profile::open(const std::string& directory, const std::string& cacheDirectory) {
  UniqueFd lock;
  if (!directory.empty()) {
    if (!storage::makeDirectory(directory) || !storage::makeDirectory(within(directory, "network")) ||
        !storage::makeDirectory(within(directory, "storage")) ||
        !storage::makeDirectory(within(directory, "serviceworkers")) || !storage::makeDirectory(within(directory, "caches")) ||
        !storage::makeDirectory(cacheDirectory)) {
      std::cerr << "twb: cannot use the profile directory " << directory << '\n';
      return nullptr;
    }
    lock = storage::lockFile(within(directory, "lock"));
    if (!lock) {
      std::cerr << "twb: already running with the profile " << directory
                << "\nClose it first, or use another one with --profile DIR.\n";
      return nullptr;
    }
  }
  return std::unique_ptr<Profile>(new Profile(directory, cacheDirectory, std::move(lock)));
}

Profile::Profile(const std::string& directory, std::string cacheDirectory, UniqueFd lock)
    : lock_(std::move(lock)),
      networkDirectory_(within(directory, "network")),
      storageDirectory_(within(directory, "storage")),
      serviceWorkersDirectory_(within(directory, "serviceworkers")),
      cachesDirectory_(within(directory, "caches")),
      cacheDirectory_(std::move(cacheDirectory)),
      history_(within(directory, "history"), std::time(nullptr)),
      bookmarks_(within(directory, "bookmarks.json")),
      settings_(within(directory, "settings.json")) {}

}  // namespace twb::browser
