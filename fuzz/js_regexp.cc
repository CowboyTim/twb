#include <algorithm>
#include <cstdint>

#include "base/log.h"
#include "js/regexp.h"
#include "js/string.h"

// The flags, the pattern and the text to search, each on a line.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::js;
  std::string_view input(reinterpret_cast<const char*>(data), size);
  const auto line = [&] {
    const size_t end = std::min(input.find('\n'), input.size());
    const std::string_view l = input.substr(0, end);
    input.remove_prefix(std::min(end + 1, input.size()));
    return l;
  };
  uint8_t flags = 0;
  if (!regexp::parseFlags(Chars(line()), flags)) return 0;
  const std::u16string pattern = fromUtf8(line()), text = fromUtf8(input);
  std::string problem;
  const auto compiled = regexp::compile(Chars(std::u16string_view(pattern)), flags, problem);
  TWB_CHECK(compiled || !problem.empty());
  if (!compiled) return 0;

  const auto run = [&](Chars s, std::vector<int32_t>& captures) {
    int steps = 0;
    return regexp::run(*compiled, s, 0, flags & regexp::kSticky, captures, [&] { return ++steps < 20; });
  };
  std::vector<int32_t> wide, narrow;
  const auto result = run(Chars(std::u16string_view(text)), wide);
  if (result == regexp::Result::Match) {
    TWB_CHECK(wide.size() == 2 * regexp::groupCount(*compiled));
    for (const int32_t c : wide) TWB_CHECK(c >= -1 && c <= static_cast<int32_t>(text.size()));
    TWB_CHECK(wide[0] >= 0 && wide[0] <= wide[1]);
  }
  // Text with one byte for each character has code of its own.
  if (std::any_of(text.begin(), text.end(), [](char16_t c) { return c > 0xFF; })) return 0;
  const std::string bytes(text.begin(), text.end());
  const auto other = run(Chars(std::string_view(bytes)), narrow);
  TWB_CHECK(result != regexp::Result::Match || other != result || wide == narrow);
  TWB_CHECK(result != regexp::Result::NoMatch || other != regexp::Result::Match);
  return 0;
}
