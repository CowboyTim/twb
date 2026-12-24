#pragma once

#include <cstdint>
#include <string_view>

namespace twb::csp {

// What a document may not do, by the `sandbox` attribute of its frame or that
// directive of its policy.
enum Sandbox : uint32_t {
  kNoScripts = 1,
  kNoOrigin = 2,  // it is of an origin of its own, which nothing else has
  kNoForms = 4,
  kNoPopups = 8,
  kNoTopNavigation = 16,
  kNoTopNavigationByUser = 32,
  kNoModals = 64,
  kNoDownloads = 128,
  kSandboxed = 256,  // also with everything allowed
  kNoEscape = 512,  // what it opens in a tab stays as limited as itself
  kNothing = 0,
  kEverything = 1023,
};

// For a list of what is allowed, such as "allow-scripts allow-forms".
uint32_t parseSandbox(std::string_view allowed);

}  // namespace twb::csp
