#pragma once

#include <array>
#include <functional>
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

// One command with its numbers, as written. Those that follow without a letter have one here.
struct PathSegment {
  char command = 0;
  uint8_t count = 0;
  std::array<double, 7> values = {};
  bool operator==(const PathSegment&) const = default;
};
// How many numbers a command has; nothing if there is no such command.
std::optional<uint8_t> valuesOf(char command);
// As far as they are right. False after a mistake.
bool readPathData(std::string_view text, const std::function<void(const PathSegment&)>& then);

class PathBuilder {
 public:
  void add(const PathSegment& s);
  const Path& path() const { return path_; }
  Path take() { return std::move(path_); }

 private:
  Path path_;
  Point control_;
  char before_ = 0;  // which command the control point is of
};

// What is in the `d` attribute of a <path>. After a mistake comes nothing more,
// and `isValid` becomes false.
Path parsePathData(std::string_view text, bool* isValid = nullptr);

}  // namespace twb::gfx
