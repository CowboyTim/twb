#include "files/user_dirs.h"

#include <algorithm>

namespace twb::files {

std::string downloadDirectoryIn(std::string_view file, const std::string& home) {
  std::string out;
  while (!file.empty()) {
    std::string_view line = file.substr(0, file.find('\n'));
    file.remove_prefix(std::min(line.size() + 1, file.size()));
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    constexpr std::string_view kName = "XDG_DOWNLOAD_DIR=\"";
    if (!line.starts_with(kName)) continue;
    line.remove_prefix(kName.size());
    std::string value;
    if (line.starts_with("$HOME") && (line.substr(5).starts_with('/') || line.substr(5).starts_with('"'))) {
      value = home;
      line.remove_prefix(5);
    }
    for (size_t i = 0; i < line.size() && line[i] != '"'; ++i) {
      if (line[i] == '\\' && i + 1 < line.size()) ++i;
      value += line[i];
    }
    while (value.size() > 1 && value.ends_with('/')) value.pop_back();
    if (value.starts_with('/')) out = value;
  }
  return out == home ? "" : out;
}

}  // namespace twb::files
