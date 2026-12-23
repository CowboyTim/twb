#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace twb::network {

// Seconds since 1970, by the computer's clock. What is stored has to outlive the
// process, so a steady clock would not do.
using Time = int64_t;
Time currentTime();

// Reads any of the many forms of dates found in cookies and headers, by the
// algorithm of RFC 6265, section 5.1.1.
std::optional<Time> parseHttpDate(std::string_view s);

}  // namespace twb::network
