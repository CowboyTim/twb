#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "net/transport.h"

namespace twb::network {

struct ContentType {
  std::string mimeType;  // lower case, without parameters; empty if missing or unusable
  std::string charset;   // as given; may be empty
};
ContentType contentType(const net::ResponseHead& head);

// How much of a body the functions below look at.
inline constexpr size_t kSniffSize = 512;

// The type of an image, recognised by its first bytes. Empty if it is none that
// browsers show, or if there are too few bytes to tell.
std::string sniffImage(std::span<const uint8_t> start);

// The type of a response that does not say, from its first bytes: HTML, XML,
// PDF, an image, text/plain, or application/octet-stream. Text always gives a
// type that says so, also when cut short.
std::string sniffUnknown(std::span<const uint8_t> start);

// Whether pages of other origins must not get to see this as an "image".
bool isDocumentType(const std::string& mimeType);

}  // namespace twb::network
