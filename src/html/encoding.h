#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace twb::html {

// Maps an encoding label to its canonical WHATWG name ("latin1" to
// "windows-1252"). Returns nullopt for unknown labels.
std::optional<std::string> encodingFromLabel(std::string_view label);

// Converts a document's bytes to UTF-8 as they arrive. The encoding comes from,
// in this order: a byte order mark, the HTTP charset, <meta> in the first 1024
// bytes, and windows-1252. Malformed input becomes U+FFFD.
class DocumentDecoder {
 public:
  // XML says it in its first line, and is UTF-8 otherwise.
  explicit DocumentDecoder(std::string_view httpCharset, bool isXml = false);
  ~DocumentDecoder();

  // May hold back output until the encoding is known.
  std::string write(std::span<const uint8_t> bytes);
  std::string finish();
  // Valid once anything was returned.
  const std::string& encoding() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Converts bytes in one encoding, whose name is as encodingFromLabel() gives it, as they arrive.
class StreamDecoder {
 public:
  // If `isFatal`, both functions return false after malformed input, which else becomes U+FFFD.
  StreamDecoder(std::string_view encoding, bool isFatal, bool keepsBom);
  ~StreamDecoder();
  bool write(std::span<const uint8_t> bytes, std::string& out);
  bool finish(std::string& out);

 private:
  bool check(std::string& out);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Converts a complete resource other than a document, such as a stylesheet: a
// byte order mark wins, then `label`, then `fallback`.
std::string decodeText(std::span<const uint8_t> bytes, std::string_view label,
                       std::string_view fallback = "UTF-8");

}  // namespace twb::html
