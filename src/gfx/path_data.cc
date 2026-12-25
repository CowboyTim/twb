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

Path parsePathData(std::string_view text, bool* isValid) {
  Path path;
  NumberReader in(text);
  char command = 0, before = 0;  // before: which command the last control point is of
  Point control;
  if (isValid) *isValid = true;
  const auto fail = [&] {
    if (isValid) *isValid = false;
    return path;
  };
  bool isFirst = true;  // of its command
  while (true) {
    if (command == 0 || isFirst) {
      while (isSpace(in.peek())) in.skip();
    } else {
      in.skipSpace();
    }
    if (in.atEnd()) return path;
    const char c = in.peek();
    const bool isLetter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (isLetter) {
      if (std::string_view("MmZzLlHhVvCcSsQqTtAa").find(c) == std::string_view::npos) return fail();
      if (command == 0 && c != 'M' && c != 'm') return fail();
      command = c;
      in.skip();
    } else if (command == 0 || command == 'Z' || command == 'z') {
      return fail();
    } else if (command == 'M') {
      command = 'L';  // more points after the first one
    } else if (command == 'm') {
      command = 'l';
    }
    isFirst = false;

    const bool isRelative = command >= 'a';
    const Point now = path.current().value_or(Point());
    const Point origin = isRelative ? now : Point();
    bool isGood = true, isLater = false;
    const auto number = [&] {
      if (isLater) in.skipSpace();
      isLater = true;
      const std::optional<double> v = isGood ? in.number() : std::nullopt;
      isGood = isGood && v;
      return v.value_or(0);
    };
    const auto point = [&] {
      const double x = number(), y = number();
      return Point{x + origin.x, y + origin.y};
    };
    const Point reflected{2 * now.x - control.x, 2 * now.y - control.y};
    const char kind = isRelative ? static_cast<char>(command - 'a' + 'A') : command;
    char controlOf = 0;
    switch (kind) {
      case 'M': {
        const Point p = point();
        if (isGood) path.moveTo(p);
        break;
      }
      case 'L': {
        const Point p = point();
        if (isGood) path.lineTo(p);
        break;
      }
      case 'H': {
        const double x = number() + origin.x;
        if (isGood) path.lineTo({x, now.y});
        break;
      }
      case 'V': {
        const double y = number() + origin.y;
        if (isGood) path.lineTo({now.x, y});
        break;
      }
      case 'C': {
        const Point a = point(), b = point(), p = point();
        if (isGood) path.cubicTo(a, b, p);
        control = b;
        controlOf = 'C';
        break;
      }
      case 'S': {
        const Point a = before == 'C' ? reflected : now, b = point(), p = point();
        if (isGood) path.cubicTo(a, b, p);
        control = b;
        controlOf = 'C';
        break;
      }
      case 'Q': {
        const Point a = point(), p = point();
        if (isGood) path.quadTo(a, p);
        control = a;
        controlOf = 'Q';
        break;
      }
      case 'T': {
        const Point a = before == 'Q' ? reflected : now, p = point();
        if (isGood) path.quadTo(a, p);
        control = a;
        controlOf = 'Q';
        break;
      }
      case 'A': {
        const double rx = number(), ry = number(), angle = number();
        in.skipSpace();
        const auto isLarge = in.flag();
        in.skipSpace();
        const auto isClockwise = in.flag();
        isGood = isGood && isLarge && isClockwise;
        const Point p = point();
        if (isGood) path.arcTo(rx, ry, angle * std::numbers::pi / 180, *isLarge, *isClockwise, p);
        break;
      }
      case 'Z': path.close(); break;
      default: break;
    }
    if (!isGood) return fail();
    before = controlOf;
    if (kind == 'Z') isFirst = true;
  }
}

}  // namespace twb::gfx
