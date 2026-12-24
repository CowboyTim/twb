#include "csp/policy.h"

#include <cstdint>

#include "base/log.h"

// The first line is a URL, the second one an `integrity` attribute, and the rest
// is the value of a header.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  std::string_view input(reinterpret_cast<const char*>(data), size);
  const auto line = [&] {
    const size_t end = std::min(input.find('\n'), input.size());
    const std::string_view l = input.substr(0, end);
    input.remove_prefix(std::min(end + 1, input.size()));
    return l;
  };
  const auto target = url::Url::parse(line());
  const std::string_view integrity = line();
  const auto self = url::Url::parse("https://example.com/");
  csp::Integrity(integrity).matches(input);

  csp::Policies header, meta;
  header.addHeader(input, false);
  meta.addMeta(input);
  std::vector<csp::Violation> violations;
  const csp::Credentials credentials{.nonce = "abc", .integrity = std::string(integrity)};
  for (const csp::Policies* p : {&header, &meta}) {
    violations.clear();
    // Whatever is blocked has to be explained, and nothing else.
    const auto check = [&](bool isAllowed) { TWB_CHECK(isAllowed == violations.empty()); };
    if (target) {
      for (int i = 0; i <= static_cast<int>(csp::Load::kLast); ++i) {
        violations.clear();
        check(p->allowsLoad(static_cast<csp::Load>(i), *target, *self, credentials, &violations));
        // Paths do not count after redirects, so nothing more is forbidden.
        TWB_CHECK(!violations.empty() || p->allowsLoad(static_cast<csp::Load>(i), *target, *self, credentials, nullptr, true));
      }
      violations.clear();
      check(p->allowsTarget("form-action", *target, *self, &violations));
    }
    violations.clear();
    check(p->allowsInline(csp::Inline::Script, input, credentials, &violations));
    violations.clear();
    check(p->allowsInline(csp::Inline::StyleAttribute, input, credentials, &violations));
    violations.clear();
    check(p->allowsEval(input, &violations));
    violations.clear();
    check(p->allowsUntrusted("Function", input, &violations));
    TWB_CHECK(violations.empty() != p->requiresTrustedTypes());
    violations.clear();
    check(p->allowsTrustedTypePolicy(integrity, false, &violations));
    // A second one of a name is never easier to make.
    TWB_CHECK(p->allowsTrustedTypePolicy(integrity, false, nullptr) || !p->allowsTrustedTypePolicy(integrity, true, nullptr));
  }
  return 0;
}
