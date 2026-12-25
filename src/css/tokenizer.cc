#include "css/tokenizer.h"

#include <algorithm>
#include <charconv>
#include <cmath>

#include "base/strings.h"

namespace twb::css {
namespace {

constexpr bool isNewline(char c) { return c == '\n' || c == '\r' || c == '\f'; }
constexpr bool isSpace(char c) { return c == ' ' || c == '\t' || isNewline(c); }
constexpr bool isHex(char c) {
  return isAsciiDigit(c) || (asciiLower(c) >= 'a' && asciiLower(c) <= 'f');
}
constexpr bool isNameStart(char c) {
  const char l = asciiLower(c);
  return (l >= 'a' && l <= 'z') || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}
constexpr bool isNameChar(char c) { return isNameStart(c) || isAsciiDigit(c) || c == '-'; }
constexpr bool isNonPrintable(char c) {
  const auto u = static_cast<unsigned char>(c);
  return u <= 8 || u == 0x0b || (u >= 0x0e && u <= 0x1f) || u == 0x7f;
}

void appendUtf8(std::string& out, uint32_t c) {
  if (c < 0x80) {
    out += static_cast<char>(c);
  } else if (c < 0x800) {
    out += static_cast<char>(0xc0 | (c >> 6));
    out += static_cast<char>(0x80 | (c & 0x3f));
  } else if (c < 0x10000) {
    out += static_cast<char>(0xe0 | (c >> 12));
    out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
    out += static_cast<char>(0x80 | (c & 0x3f));
  } else {
    out += static_cast<char>(0xf0 | (c >> 18));
    out += static_cast<char>(0x80 | ((c >> 12) & 0x3f));
    out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
    out += static_cast<char>(0x80 | (c & 0x3f));
  }
}

class Tokenizer {
 public:
  explicit Tokenizer(TokenText& text) : text_(text), in_(text.source) {}

  std::vector<Token> run() {
    out_.reserve(in_.size() / 4 + 1);
    while (pos_ < in_.size()) consumeToken();
    return std::move(out_);
  }

 private:
  // NUL never occurs in the input, so it serves as the end marker.
  char at(size_t i) const { return i < in_.size() ? in_[i] : '\0'; }
  char cur() const { return at(pos_); }

  bool validEscape(size_t i) const {
    return at(i) == '\\' && i + 1 < in_.size() && !isNewline(at(i + 1));
  }
  bool startsIdent(size_t i) const {
    if (at(i) == '-') return isNameStart(at(i + 1)) || at(i + 1) == '-' || validEscape(i + 1);
    return isNameStart(at(i)) || validEscape(i);
  }
  bool startsNumber(size_t i) const {
    if (at(i) == '+' || at(i) == '-') ++i;
    return isAsciiDigit(at(i)) || (at(i) == '.' && isAsciiDigit(at(i + 1)));
  }

  Token& add(TokenType type, size_t start) {
    Token& t = out_.emplace_back();
    t.type = type;
    t.start = static_cast<uint32_t>(start);
    return t;
  }

  // At the character after the backslash.
  void consumeEscape(std::string& out) {
    if (pos_ >= in_.size()) {
      appendUtf8(out, 0xfffd);
      return;
    }
    if (!isHex(cur())) {
      out += in_[pos_++];
      return;
    }
    uint32_t value = 0;
    for (int i = 0; i < 6 && isHex(cur()); ++i) {
      const char c = asciiLower(in_[pos_++]);
      value = value * 16 + static_cast<uint32_t>(isAsciiDigit(c) ? c - '0' : c - 'a' + 10);
    }
    if (cur() == '\r' && at(pos_ + 1) == '\n') ++pos_;
    if (isSpace(cur())) ++pos_;
    const bool invalid = value == 0 || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff);
    appendUtf8(out, invalid ? 0xfffd : value);
  }

  std::string_view keep(std::string s) { return text_.unescaped.emplace_back(std::move(s)); }

  std::string_view consumeName() {
    const size_t start = pos_;
    while (isNameChar(cur())) ++pos_;
    if (!validEscape(pos_)) return in_.substr(start, pos_ - start);
    std::string s(in_.substr(start, pos_ - start));
    while (true) {
      if (isNameChar(cur())) {
        s += in_[pos_++];
      } else if (validEscape(pos_)) {
        ++pos_;
        consumeEscape(s);
      } else {
        return keep(std::move(s));
      }
    }
  }

  void consumeString(size_t start) {
    const char quote = in_[pos_++];
    const size_t first = pos_;
    while (pos_ < in_.size() && cur() != quote && cur() != '\\' && !isNewline(cur())) ++pos_;
    std::string_view plain = in_.substr(first, pos_ - first);
    if (cur() != '\\') {
      if (isNewline(cur())) {
        add(TokenType::BadString, start);
        return;
      }
      if (pos_ < in_.size()) ++pos_;
      add(TokenType::String, start).text = plain;
      return;
    }
    std::string s(plain);
    while (pos_ < in_.size()) {
      const char c = cur();
      if (c == quote) {
        ++pos_;
        break;
      }
      if (isNewline(c)) {
        add(TokenType::BadString, start);
        return;
      }
      ++pos_;
      if (c != '\\') {
        s += c;
      } else if (pos_ < in_.size()) {
        if (isNewline(cur())) {
          pos_ += cur() == '\r' && at(pos_ + 1) == '\n' ? 2 : 1;
        } else {
          consumeEscape(s);
        }
      }
    }
    add(TokenType::String, start).text = keep(std::move(s));
  }

  void consumeNumeric(size_t start) {
    const bool sign = cur() == '+' || cur() == '-';
    if (sign) ++pos_;
    bool integer = true;
    while (isAsciiDigit(cur())) ++pos_;
    if (cur() == '.' && isAsciiDigit(at(pos_ + 1))) {
      integer = false;
      ++pos_;
      while (isAsciiDigit(cur())) ++pos_;
    }
    if (asciiLower(cur()) == 'e') {
      const size_t digits = pos_ + (at(pos_ + 1) == '+' || at(pos_ + 1) == '-' ? 2 : 1);
      if (isAsciiDigit(at(digits))) {
        integer = false;
        pos_ = digits;
        while (isAsciiDigit(cur())) ++pos_;
      }
    }
    // from_chars does not accept a plus sign.
    const size_t from = start + (in_[start] == '+');
    double value = 0;
    const auto r = std::from_chars(in_.data() + from, in_.data() + pos_, value);
    if (r.ec == std::errc::result_out_of_range) {
      // Too large or too small; the exponent's sign tells which.
      const std::string_view s = in_.substr(from, pos_ - from);
      const size_t e = s.find_first_of("eE");
      const bool tiny = e != std::string_view::npos && at(from + e + 1) == '-';
      value = tiny ? 0 : in_[from] == '-' ? -1e300 : 1e300;
    }
    TokenType type = TokenType::Number;
    std::string_view unit;
    if (startsIdent(pos_)) {
      type = TokenType::Dimension;
      unit = consumeName();
    } else if (cur() == '%') {
      ++pos_;
      type = TokenType::Percentage;
    }
    Token& t = add(type, start);
    t.text = unit;
    t.number = value;
    t.isInteger = integer;
    t.hasSign = sign;
  }

  void consumeIdentLike(size_t start) {
    const std::string_view name = consumeName();
    if (cur() != '(') {
      add(TokenType::Ident, start).text = name;
      return;
    }
    ++pos_;
    if (equalsIgnoreAsciiCase(name, "url")) {
      size_t i = pos_;
      while (isSpace(at(i))) ++i;
      if (at(i) != '"' && at(i) != '\'') {
        pos_ = i;
        consumeUrl(start);
        return;
      }
    }
    add(TokenType::Function, start).text = name;
  }

  void consumeUrl(size_t start) {
    const size_t first = pos_;
    std::string s;
    bool escaped = false;
    while (pos_ < in_.size()) {
      const char c = cur();
      if (c == ')') {
        const std::string_view plain = in_.substr(first, pos_ - first);
        ++pos_;
        add(TokenType::Url, start).text = escaped ? keep(std::move(s)) : plain;
        return;
      }
      if (isSpace(c)) {
        const std::string_view plain = in_.substr(first, pos_ - first);
        while (isSpace(cur())) ++pos_;
        if (pos_ < in_.size() && cur() != ')') return consumeBadUrl(start);
        if (pos_ < in_.size()) ++pos_;
        add(TokenType::Url, start).text = escaped ? keep(std::move(s)) : plain;
        return;
      }
      if (c == '"' || c == '\'' || c == '(' || isNonPrintable(c)) return consumeBadUrl(start);
      if (c == '\\') {
        if (!validEscape(pos_)) return consumeBadUrl(start);
        if (!escaped) s = in_.substr(first, pos_ - first);
        escaped = true;
        ++pos_;
        consumeEscape(s);
        continue;
      }
      if (escaped) s += c;
      ++pos_;
    }
    add(TokenType::Url, start).text = escaped ? keep(std::move(s)) : in_.substr(first);
  }

  void consumeBadUrl(size_t start) {
    while (pos_ < in_.size() && cur() != ')') pos_ += validEscape(pos_) ? 2 : 1;
    pos_ = std::min(pos_ + 1, in_.size());
    add(TokenType::BadUrl, start);
  }

  void consumeToken() {
    const size_t start = pos_;
    const char c = cur();
    if (c == '/' && at(pos_ + 1) == '*') {
      const size_t end = in_.find("*/", pos_ + 2);
      pos_ = end == std::string_view::npos ? in_.size() : end + 2;
      return;
    }
    if (isSpace(c)) {
      while (isSpace(cur())) ++pos_;
      // A comment may separate two runs of white space.
      if (out_.empty() || !out_.back().is(TokenType::Whitespace)) {
        add(TokenType::Whitespace, start);
      }
      return;
    }
    if (c == '"' || c == '\'') return consumeString(start);
    if (startsNumber(pos_)) return consumeNumeric(start);
    if (in_.substr(pos_, 3) == "-->") return simple(TokenType::Cdc, start, 3);
    if (startsIdent(pos_)) return consumeIdentLike(start);
    switch (c) {
      case '#':
        if (isNameChar(at(pos_ + 1)) || validEscape(pos_ + 1)) {
          ++pos_;
          const bool id = startsIdent(pos_);
          const std::string_view name = consumeName();
          Token& t = add(TokenType::Hash, start);
          t.text = name;
          t.isId = id;
          return;
        }
        break;
      case '@':
        if (startsIdent(pos_ + 1)) {
          ++pos_;
          const std::string_view name = consumeName();
          add(TokenType::AtKeyword, start).text = name;
          return;
        }
        break;
      case '<':
        if (in_.substr(pos_, 4) == "<!--") return simple(TokenType::Cdo, start, 4);
        break;
      case ':': return simple(TokenType::Colon, start);
      case ';': return simple(TokenType::Semicolon, start);
      case ',': return simple(TokenType::Comma, start);
      case '[': return simple(TokenType::OpenSquare, start);
      case ']': return simple(TokenType::CloseSquare, start);
      case '(': return simple(TokenType::OpenParen, start);
      case ')': return simple(TokenType::CloseParen, start);
      case '{': return simple(TokenType::OpenCurly, start);
      case '}': return simple(TokenType::CloseCurly, start);
      default: break;
    }
    ++pos_;
    add(TokenType::Delim, start).delim = c;
  }

  void simple(TokenType type, size_t start, size_t length = 1) {
    pos_ += length;
    add(type, start);
  }

  TokenText& text_;
  std::string_view in_;
  size_t pos_ = 0;
  std::vector<Token> out_;
};

TokenType closerOf(TokenType open) {
  switch (open) {
    case TokenType::OpenSquare: return TokenType::CloseSquare;
    case TokenType::OpenCurly: return TokenType::CloseCurly;
    default: return TokenType::CloseParen;
  }
}

}  // namespace

void matchBlocks(std::vector<Token>& tokens) {
  std::vector<uint32_t> open;
  for (uint32_t i = 0; i < tokens.size(); ++i) {
    Token& t = tokens[i];
    t.skip = 1;
    t.unmatched = false;
    if (t.isOpen()) {
      open.push_back(i);
    } else if (t.isClose()) {
      if (!open.empty() && closerOf(tokens[open.back()].type) == t.type) {
        tokens[open.back()].skip = i + 1 - open.back();
        open.pop_back();
      } else {
        t.unmatched = true;
      }
    }
  }
  while (!open.empty()) {
    const uint32_t i = open.back();
    open.pop_back();
    Token close;
    close.type = closerOf(tokens[i].type);
    close.start = tokens.back().start;
    tokens.push_back(close);
    tokens[i].skip = static_cast<uint32_t>(tokens.size()) - i;
  }
}

TokenList tokenize(std::string_view source) {
  auto text = std::make_shared<TokenText>();
  // Offsets are 32 bits. No real stylesheet comes near this.
  source = source.substr(0, size_t{1} << 28);
  if (source.find('\0') == std::string_view::npos) {
    text->source = source;
  } else {
    for (const char c : source) {
      if (c) {
        text->source += c;
      } else {
        text->source += "\xef\xbf\xbd";
      }
    }
  }
  TokenList list;
  list.tokens = Tokenizer(*text).run();
  const size_t written = list.tokens.size();
  matchBlocks(list.tokens);
  for (size_t i = written; i < list.tokens.size(); ++i) list.tokens[i].start = static_cast<uint32_t>(text->source.size());
  list.texts.push_back(std::move(text));
  return list;
}

Tokens trimSpace(Tokens tokens) {
  while (!tokens.empty() && tokens.front().is(TokenType::Whitespace)) tokens = tokens.subspan(1);
  while (!tokens.empty() && tokens.back().is(TokenType::Whitespace)) {
    tokens = tokens.first(tokens.size() - 1);
  }
  return tokens;
}

bool isName(const Token& t, TokenType type, std::string_view lowerCaseName) {
  return t.type == type && equalsIgnoreAsciiCase(t.text, lowerCaseName);
}

std::vector<Tokens> splitCommas(Tokens tokens) {
  std::vector<Tokens> parts;
  size_t start = 0;
  for (size_t i = 0; i < tokens.size(); i += tokens[i].skip) {
    if (!tokens[i].is(TokenType::Comma)) continue;
    parts.push_back(tokens.subspan(start, i - start));
    start = i + 1;
  }
  parts.push_back(tokens.subspan(start));
  return parts;
}

}  // namespace twb::css
