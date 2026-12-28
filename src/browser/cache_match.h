#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ipc/cache_messages.h"

namespace twb::browser {

// Request Matches Cached Item of the standard, with the options of a CacheQuery. An entry is only ever put with the
// method GET, so the method of the entry is not compared.
bool cacheMatches(const ipc::CachedHead& entry, const ipc::CacheQuery& query);

// The query that a request makes with no options. It finds what a put of that request replaces.
ipc::CacheQuery cacheQueryOf(const ipc::CachedHead& head);

// The names in the Vary of an entry, in lower case. False if it is `*`, which matches nothing.
bool parseVary(std::string_view vary, std::vector<std::string>& names);

// The URL without its fragment, and without its query if `dropQuery`.
std::string cacheUrlKey(std::string_view url, bool dropQuery);

}  // namespace twb::browser
