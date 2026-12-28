#pragma once

#include <memory>
#include <string>

#include "base/unique_fd.h"
#include "browser/bookmarks.h"
#include "browser/history.h"
#include "browser/settings.h"

namespace twb::browser {

// Everything that the browser process keeps about the user, and where. Only one
// browser at a time may use a profile.
class Profile {
 public:
  // With an empty directory, everything is kept in memory only. Returns null and
  // tells the user why if the profile cannot be used.
  static std::unique_ptr<Profile> open(const std::string& directory, const std::string& cacheDirectory);

  // For the user's normal profile, following the XDG base directories. Empty if
  // there is no home directory.
  static std::string defaultDirectory();
  static std::string defaultCacheDirectory();

  History& history() { return history_; }
  Bookmarks& bookmarks() { return bookmarks_; }
  Settings& settings() { return settings_; }

  // With a file for each origin that keeps something. Empty if in memory.
  const std::string& storageDirectory() const { return storageDirectory_; }
  // The registrations of service workers, with the files of their scripts. Empty if in memory.
  const std::string& serviceWorkersDirectory() const { return serviceWorkersDirectory_; }
  // The Cache API: one record log and a file for each body, per origin.
  const std::string& cachesDirectory() const { return cachesDirectory_; }
  // For the network process alone. Empty if in memory.
  const std::string& networkDirectory() const { return networkDirectory_; }
  const std::string& cacheDirectory() const { return cacheDirectory_; }

 private:
  Profile(const std::string& directory, std::string cacheDirectory, UniqueFd lock);

  const UniqueFd lock_;
  const std::string networkDirectory_, storageDirectory_, serviceWorkersDirectory_, cachesDirectory_, cacheDirectory_;
  History history_;
  Bookmarks bookmarks_;
  Settings settings_;
};

}  // namespace twb::browser
