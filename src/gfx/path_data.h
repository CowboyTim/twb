#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "gfx/path.h"

namespace twb::gfx {

// Reads numbers as SVG attributes have them, where "1-.5.5" is three of them.
class NumberReader {
 public:
  explicit NumberReader(std::string_view text) : text_(text) {}
  void skipSpace();       // also a comma, if there is one
  bool atEnd() const { return at_ == text_.size(); }
  char peek() const { return atEnd() ? '\0' : text_[at_]; }
  void skip() { ++at_; }
  std::optional<double> number();
  std::optional<bool> flag();  // 0 or 1, with nothing needed after it
  std::string_view rest() const { return text_.substr(at_); }

 private:
  void skipPlainSpace();
  std::string_view text_;
  size_t at_ = 0;
};

// What is in the `d` attribute of a <path>. After a mistake comes nothing more,
// and `isValid` becomes false.
Path parsePathData(std::string_view text, bool* isValid = nullptr);

}  // namespace twb::gfx
