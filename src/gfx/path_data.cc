#include "gfx/path_data.h"

#include <charconv>
#include <cmath>
#include <numbers>

namespace twb::gfx {
namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }

}  // namespace

void NumberReader::skipPlainSpace() {
  while (at_ < text_.size() && isSpace(text_[at_])) ++at_;
}

void NumberReader::skipSpace() {
  skipPlainSpace();
  if (peek() != ',') return;
  ++at_;
  skipPlainSpace();
}

std::optional<double> NumberReader::number() {
  skipPlainSpace();
  size_t i = at_;
  const auto digits = [&] {
    const size_t from = i;
    while (i < text_.size() && isDigit(text_[i])) ++i;
    return i > from;
  };
  if (i < text_.size() && (text_[i] == '+' || text_[i] == '-')) ++i;
  const size_t unsignedStart = i;
  bool isAny = digits();
  if (i < text_.size() && text_[i] == '.') {
    ++i;
    if (digits()) {
      isAny = true;
    } else {
      --i;  // "1." is 1, with a dot after it
    }
  }
  if (!isAny) return std::nullopt;
  if (i < text_.size() && (text_[i] == 'e' || text_[i] == 'E')) {
    const size_t before = i++;
    if (i < text_.size() && (text_[i] == '+' || text_[i] == '-')) ++i;
    if (!digits()) i = before;
  }
  double value = 0;
  const auto result = std::from_chars(text_.data() + unsignedStart, text_.data() + i, value);
  if (result.ec == std::errc::result_out_of_range) value = 0;  // or infinite, which no path can have
  if (text_[at_] == '-') value = -value;
  at_ = i;
  return value;
}

std::optional<bool> NumberReader::flag() {
  skipPlainSpace();
  const char c = peek();
  if (c != '0' && c != '1') return std::nullopt;
  ++at_;
  return c == '1';
}

std::optional<uint8_t> valuesOf(char command) {
  switch (command | 0x20) {
    case 'z': return uint8_t{0};
    case 'h': case 'v': return uint8_t{1};
    case 'm': case 'l': case 't': return uint8_t{2};
    case 's': case 'q': return uint8_t{4};
    case 'c': return uint8_t{6};
    case 'a': return uint8_t{7};
    default: return std::nullopt;
  }
}

bool readPathData(std::string_view text, const std::function<void(const PathSegment&)>& then) {
  NumberReader in(text);
  char command = 0;
  bool isFirst = true;  // of its command
  while (true) {
    if (command == 0 || isFirst) {
      while (isSpace(in.peek())) in.skip();
    } else {
      in.skipSpace();
    }
    if (in.atEnd()) return true;
    const char c = in.peek();
    const bool isLetter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (isLetter) {
      if (!valuesOf(c) || (command == 0 && c != 'M' && c != 'm')) return false;
      command = c;
      in.skip();
    } else if (command == 0 || command == 'Z' || command == 'z') {
      return false;
    } else if (command == 'M') {
      command = 'L';  // more points after the first one
    } else if (command == 'm') {
      command = 'l';
    }
    isFirst = false;

    PathSegment s;
    s.command = command;
    s.count = valuesOf(command).value_or(0);
    for (uint8_t i = 0; i < s.count; ++i) {
      if (i > 0) in.skipSpace();
      if (s.count == 7 && (i == 3 || i == 4)) {
        const auto flag = in.flag();
        if (!flag) return false;
        s.values[i] = *flag ? 1 : 0;
      } else {
        const auto n = in.number();
        if (!n) return false;
        s.values[i] = *n;
      }
    }
    then(s);
    if (s.count == 0) isFirst = true;
  }
}

void PathBuilder::add(const PathSegment& s) {
  const auto& v = s.values;
  const bool isRelative = s.command >= 'a';
  const Point now = path_.current().value_or(Point());
  const Point origin = isRelative ? now : Point();
  const auto point = [&](size_t i) { return Point{v[i] + origin.x, v[i + 1] + origin.y}; };
  const Point reflected{2 * now.x - control_.x, 2 * now.y - control_.y};
  char controlOf = 0;
  switch (isRelative ? static_cast<char>(s.command - 'a' + 'A') : s.command) {
    case 'M': path_.moveTo(point(0)); break;
    case 'L': path_.lineTo(point(0)); break;
    case 'H': path_.lineTo({v[0] + origin.x, now.y}); break;
    case 'V': path_.lineTo({now.x, v[0] + origin.y}); break;
    case 'C':
      path_.cubicTo(point(0), point(2), point(4));
      control_ = point(2);
      controlOf = 'C';
      break;
    case 'S':
      path_.cubicTo(before_ == 'C' ? reflected : now, point(0), point(2));
      control_ = point(0);
      controlOf = 'C';
      break;
    case 'Q':
      path_.quadTo(point(0), point(2));
      control_ = point(0);
      controlOf = 'Q';
      break;
    case 'T': {
      const Point c = before_ == 'Q' ? reflected : now;
      path_.quadTo(c, point(0));
      control_ = c;
      controlOf = 'Q';
      break;
    }
    case 'A': path_.arcTo(v[0], v[1], v[2] * std::numbers::pi / 180, v[3] != 0, v[4] != 0, point(5)); break;
    case 'Z': path_.close(); break;
    default: break;
  }
  before_ = controlOf;
}

Path parsePathData(std::string_view text, bool* isValid) {
  PathBuilder builder;
  const bool isGood = readPathData(text, [&](const PathSegment& s) { builder.add(s); });
  if (isValid) *isValid = isGood;
  return builder.take();
}

}  // namespace twb::gfx
