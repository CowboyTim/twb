#include "csp/sandbox.h"

#include <string>

#include "base/strings.h"

namespace twb::csp {

uint32_t parseSandbox(std::string_view allowed) {
  uint32_t flags = kEverything;
  constexpr std::string_view kSpace = " \t\n\f\r";
  while (true) {
    const size_t from = allowed.find_first_not_of(kSpace);
    if (from == std::string_view::npos) return flags;
    allowed.remove_prefix(from);
    const std::string word = toAsciiLower(allowed.substr(0, allowed.find_first_of(kSpace)));
    allowed.remove_prefix(word.size());
    constexpr struct {
      const char* name;
      uint32_t flags;
    } kWords[] = {{"allow-scripts", kNoScripts},
                  {"allow-same-origin", kNoOrigin},
                  {"allow-forms", kNoForms},
                  {"allow-popups", kNoPopups},
                  {"allow-popups-to-escape-sandbox", kNoEscape},
                  {"allow-top-navigation", kNoTopNavigation | kNoTopNavigationByUser},
                  {"allow-top-navigation-by-user-activation", kNoTopNavigationByUser},
                  {"allow-modals", kNoModals},
                  {"allow-downloads", kNoDownloads}};
    for (const auto& w : kWords) {
      if (word == w.name) flags &= ~w.flags;
    }
  }
}

}  // namespace twb::csp
