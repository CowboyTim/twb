#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "js/string.h"

// Regular expressions: compiled to instructions, and run by backtracking.
namespace twb::js::regexp {

enum Flags : uint8_t {
  kIgnoreCase = 1,
  kMultiline = 2,
  kDotAll = 4,
  kUnicode = 8,
  kUnicodeSets = 16,
  kSticky = 32,
  kGlobal = 64,
  kHasIndices = 128,
};
// Returns false if there is an unknown letter, or one twice, or both u and v.
bool parseFlags(Chars text, uint8_t& out);

struct Compiled;
struct CompiledDeleter {
  void operator()(Compiled* c) const;
};
using CompiledPtr = std::unique_ptr<Compiled, CompiledDeleter>;

// Null with a message if the pattern is not valid.
CompiledPtr compile(Chars pattern, uint8_t flags, std::string& problem);
bool check(Chars pattern, Chars flags, std::string& problem);

uint32_t groupCount(const Compiled& c);  // with the whole match as the first
struct Group {
  std::u16string name;
  uint32_t index;
};
const std::vector<Group>& groupNames(const Compiled& c);

enum class Result : uint8_t { Match, NoMatch, OutOfMemory, Interrupted };
// Looks for the first match from `start` on, or right there if it is sticky.
// `captures` gets pairs of start and end, or -1. Asks now and then whether to
// go on.
Result run(const Compiled& c, Chars input, size_t start, bool isSticky, std::vector<int32_t>& captures,
           const std::function<bool()>& goOn);

}  // namespace twb::js::regexp
