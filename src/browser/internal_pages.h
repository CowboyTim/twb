#pragma once

#include <optional>
#include <string>

#include "browser/address.h"
#include "browser/bookmarks.h"
#include "browser/history.h"
#include "browser/settings.h"

namespace twb::browser {

struct PageSources {
  const History& history;
  const Bookmarks& bookmarks;
  const Settings& settings;
  bool incognito = false;
};

// The HTML of a page of the browser itself: "newtab", "history", "bookmarks" or
// "settings". It is shown by a renderer like any other page. What can be done
// there are links to "twb:do" URLs, which only these pages may follow. Returns
// nullopt if there is no such page.
std::optional<std::string> internalPage(const InternalUrl& url, const PageSources& sources, int64_t now);

}  // namespace twb::browser
