#pragma once

#include <string>
#include <string_view>

namespace twb::files {

// A name for a new file in a directory: never a path, hidden, or misleading, and not too long.
std::string safeFileName(std::string_view name);

// For something from this address. `given` is what the server or page wants, if anything.
std::string downloadName(const std::string& given, const std::string& url, const std::string& mimeType);

// "a.tar.gz" becomes "a (1).tar.gz". The name itself for 0.
std::string numbered(const std::string& name, int number);

// By the ending of the name; empty if unknown.
std::string typeOfFile(std::string_view name);

}  // namespace twb::files
