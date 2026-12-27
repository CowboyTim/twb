#pragma once

#include <string>
#include <string_view>

namespace twb::files {

// What a user-dirs.dirs file says about downloads; empty if nothing, or if that is the home itself.
std::string downloadDirectoryIn(std::string_view file, const std::string& home);

}  // namespace twb::files
