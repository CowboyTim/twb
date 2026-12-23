#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace twb::html {

struct Entity {
  char32_t first;
  char16_t second;  // 0 if there is only one code point
  uint16_t nameOffset;
  uint8_t nameLength;
};

struct EntityMatch {
  const Entity* entity = nullptr;  // the longest whose name `text` starts with
  size_t length = 0;               // of that name
  // All of `text` is the start of a longer name, so more text could change the result.
  bool incomplete = false;
};

// Looks up a named character reference in the text after the ampersand.
EntityMatch matchEntity(std::string_view text);

}  // namespace twb::html
