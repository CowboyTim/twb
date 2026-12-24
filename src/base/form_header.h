#pragma once

#include <cstddef>
#include <string_view>

namespace twb {

constexpr size_t kMaxFormHeader = 128;
// The headers that a form could set, whatever the case of the name.
bool isFormHeaderName(std::string_view name);
// Whether a form could send the header with this value too, so that a page may send
// it to anyone. The network process enforces this; pages only see the same rule.
bool isFormHeader(std::string_view name, std::string_view value);

}  // namespace twb
