#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace twb {

enum class Sha2 : uint8_t { Sha256, Sha384, Sha512, kLast = Sha512 };

// The hash as bytes.
std::string sha2(Sha2 kind, std::span<const uint8_t> data);
std::string sha2(Sha2 kind, std::string_view data);

}  // namespace twb
