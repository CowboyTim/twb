#include "js/lexer.h"

#include <unicode/uchar.h>

#include "js/numbers.h"

namespace twb::js {
namespace {

bool isLineEnd(char16_t c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }

const std::unordered_map<std::string_view, Tok>& keywords() {
  static const std::unordered_map<std::string_view, Tok> map = {
      {"break", Tok::Break}, {"case", Tok::Case}, {"catch", Tok::Catch}, {"class", Tok::Class},
      {"const", Tok::Const}, {"continue", Tok::Continue}, {"debugger", Tok::Debugger}, {"default", Tok::Default},
      {"delete", Tok::Delete}, {"do", Tok::Do}, {"else", Tok::Else}, {"enum", Tok::Enum}, {"export", Tok::Export},
      {"extends", Tok::Extends}, {"false", Tok::False}, {"finally", Tok::Finally}, {"for", Tok::For},
      {"function", Tok::Function}, {"if", Tok::If}, {"import", Tok::Import}, {"in", Tok::In},
      {"instanceof", Tok::InstanceOf}, {"new", Tok::New}, {"null", Tok::Null}, {"return", Tok::Return},
      {"super", Tok::Super}, {"switch", Tok::Switch}, {"this", Tok::This}, {"throw", Tok::Throw},
      {"true", Tok::True}, {"try", Tok::Try}, {"typeof", Tok::Typeof}, {"var", Tok::Var}, {"void", Tok::Void},
      {"while", Tok::While}, {"with", Tok::With}};
  return map;
}

}  // namespace

bool isIdentifierStart(char32_t c) {
  if (c < 128) return (c | 32) - U'a' < 26 || c == '$' || c == '_';
  return u_hasBinaryProperty(static_cast<UChar32>(c), UCHAR_ID_START);
}

bool isIdentifierPart(char32_t c) {
  if (c < 128) return (c | 32) - U'a' < 26 || c - U'0' < 10 || c == '$' || c == '_';
  return u_hasBinaryProperty(static_cast<UChar32>(c), UCHAR_ID_CONTINUE) || c == 0x200C || c == 0x200D;
}

Lexer::Lexer(VM& vm, Program& program, std::u16string_view source, bool isModule)
    : vm_(&vm), program_(&program), source_(source), isModule_(isModule) {
  if (peek() == '#' && peek(1) == '!') {
    while (!atEnd() && !isLineEnd(peek())) ++at_;
  }
}

String* Lexer::atom(const Chars& c) {
  String* s = vm_->intern(c);
  if (program_->atoms.empty() || program_->atoms.vector().back() != Value(s)) program_->atoms.push(s);
  return s;
}

char32_t Lexer::codePoint(uint32_t* length) const {
  const char16_t c = peek(), d = peek(1);
  *length = 1;
  if ((c & 0xFC00) != 0xD800 || (d & 0xFC00) != 0xDC00) return c;
  *length = 2;
  return 0x10000 + ((c & 0x3FFu) << 10) + (d & 0x3FFu);
}

bool Lexer::skipSpace(Token& t) {
  while (!atEnd()) {
    const char16_t c = peek();
    if (isLineEnd(c)) {
      t.hasNewlineBefore = isAtLineStart_ = true;
      ++at_;
    } else if (isSpace(c)) {
      ++at_;
    } else if ((c == '/' && peek(1) == '/') ||
               (!isModule_ && ((c == '<' && peek(1) == '!' && peek(2) == '-' && peek(3) == '-') ||
                               (isAtLineStart_ && c == '-' && peek(1) == '-' && peek(2) == '>')))) {
      while (!atEnd() && !isLineEnd(peek())) ++at_;
    } else if (c == '/' && peek(1) == '*') {
      const uint32_t start = at_;
      at_ += 2;
      while (!atEnd() && !(peek() == '*' && peek(1) == '/')) {
        if (isLineEnd(peek())) t.hasNewlineBefore = isAtLineStart_ = true;
        ++at_;
      }
      if (atEnd()) {
        t.pos = start;
        fail(t, "unterminated comment");
        return false;
      }
      at_ += 2;
    } else {
      break;
    }
  }
  return true;
}

Token Lexer::next() {
  Token t;
  if (!skipSpace(t)) return t;
  isAtLineStart_ = false;
  t.pos = at_;
  if (atEnd()) {
    t.end = at_;
    return t;
  }
  const char16_t c = peek();
  uint32_t length = 0;
  if (isIdentifierStart(codePoint(&length)) || c == '\\') {
    name(t, false);
  } else if ((c >= '0' && c <= '9') || (c == '.' && peek(1) >= '0' && peek(1) <= '9')) {
    number(t);
  } else if (c == '"' || c == '\'') {
    ++at_;
    string(t, c);
  } else if (c == '`') {
    ++at_;
    templatePart(t);
  } else if (c == '#') {
    ++at_;
    name(t, true);
  } else {
    punctuator(t);
  }
  t.end = at_;
  return t;
}

bool Lexer::unicodeEscape(char32_t& out) {
  // Behind the `u`.
  out = 0;
  if (peek() == '{') {
    ++at_;
    if (peek() == '}') return false;
    while (!atEnd() && peek() != '}') {
      const int v = digitValue(peek());
      if (v >= 16) return false;
      out = out * 16 + static_cast<char32_t>(v);
      if (out > 0x10FFFF) return false;
      ++at_;
    }
    if (atEnd()) return false;
    ++at_;
    return true;
  }
  for (int i = 0; i < 4; ++i) {
    const int v = digitValue(peek());
    if (v >= 16) return false;
    out = out * 16 + static_cast<char32_t>(v);
    ++at_;
  }
  return true;
}

void Lexer::name(Token& t, bool isPrivate) {
  const uint32_t start = at_;
  StringBuilder text;
  if (isPrivate) text.add(u'#');
  bool isFirst = true, isAscii = true;
  while (!atEnd()) {
    uint32_t length = 0;
    char32_t c = codePoint(&length);
    if (c == '\\') {
      if (!t.hasEscape) {
        for (uint32_t i = start; i < at_; ++i) text.add(source_[i]);
        t.hasEscape = true;
      }
      ++at_;
      if (peek() != 'u') return fail(t, "invalid escape in a name");
      ++at_;
      if (!unicodeEscape(c) || !(isFirst ? isIdentifierStart(c) : isIdentifierPart(c))) {
        return fail(t, "invalid escape in a name");
      }
    } else {
      if (!(isFirst ? isIdentifierStart(c) : isIdentifierPart(c))) break;
      at_ += length;
    }
    isAscii &= c < 128;
    if (t.hasEscape) text.addCodePoint(c);
    isFirst = false;
  }
  if (isFirst) return fail(t, "unexpected character");
  if (!t.hasEscape) {
    if (isAscii) {
      const Chars all(source_.substr(start, at_ - start));
      char narrow[12];
      if (!isPrivate && all.size < sizeof narrow) {
        for (uint32_t i = 0; i < all.size; ++i) narrow[i] = static_cast<char>(all[i]);
        const std::string_view word(narrow, all.size);
        const auto it = keywords().find(word);
        t.type = it == keywords().end() ? Tok::Identifier : it->second;
        t.atom = atom(Chars(word));
        return;
      }
    }
    if (!isPrivate) {
      t.type = Tok::Identifier;
      t.atom = atom(Chars(source_.substr(start, at_ - start)));
      return;
    }
    for (uint32_t i = start; i < at_; ++i) text.add(source_[i]);
  }
  t.type = isPrivate ? Tok::PrivateName : Tok::Identifier;
  t.atom = atom(text.finish(*vm_)->chars());
}

bool Lexer::digits(int radix, std::string& out, Token& t) {
  bool afterDigit = false;
  for (;; ++at_) {
    const char16_t c = peek();
    if (c == '_') {
      if (!afterDigit || digitValue(peek(1)) >= radix) {
        fail(t, "misplaced numeric separator");
        return false;
      }
      afterDigit = false;
      continue;
    }
    if (digitValue(c) >= radix) return true;
    out += static_cast<char>(c);
    afterDigit = true;
  }
}

void Lexer::number(Token& t) {
  t.type = Tok::Number;
  std::string text;
  int radix = 10;
  const char16_t second = peek() == '0' ? peek(1) : u'\0';
  if ((second | 32) == 'x') radix = 16;
  if ((second | 32) == 'o') radix = 8;
  if ((second | 32) == 'b') radix = 2;
  bool isInteger = true;
  if (radix != 10) {
    at_ += 2;
    if (!digits(radix, text, t)) return;
    if (text.empty()) return fail(t, "digits are missing");
  } else if (second >= '0' && second <= '9') {
    t.isLegacyOctal = true;
    ++at_;
    bool octal = true;
    uint32_t i = at_;
    while (i < source_.size() && source_[i] >= '0' && source_[i] <= '9') octal &= source_[i++] < '8';
    if (i < source_.size() && source_[i] == '_') return fail(t, "misplaced numeric separator");
    if (octal) radix = 8;
    if (!digits(radix, text, t)) return;
  } else {
    if (!digits(10, text, t)) return;
    if (second == '_') return fail(t, "misplaced numeric separator");
  }
  if (peek() == 'n' && !t.isLegacyOctal) {
    ++at_;
    t.type = Tok::BigInt;
    const char* prefix = radix == 16 ? "0x" : radix == 8 ? "0o" : radix == 2 ? "0b" : "";
    t.atom = atom(Chars(std::string_view(prefix + text)));
    isInteger = false;
  } else if (radix == 10) {
    if (peek() == '.') {
      isInteger = false;
      text += '.';
      ++at_;
      if (!digits(10, text, t)) return;
    }
    if ((peek() | 32) == 'e') {
      isInteger = false;
      text += 'e';
      ++at_;
      if (peek() == '+' || peek() == '-') text += static_cast<char>(source_[at_++]);
      const size_t before = text.size();
      if (!digits(10, text, t)) return;
      if (text.size() == before) return fail(t, "digits are missing");
    }
  }
  uint32_t length = 0;
  const char32_t after = codePoint(&length);
  if (!atEnd() && (isIdentifierPart(after) || after == '\\')) return fail(t, "a name directly after a number");
  if (t.type == Tok::BigInt) return;
  t.number = isInteger ? digitsToNumber(Chars(std::string_view(text)), radix) : stringToNumber(Chars(std::string_view(text)));
}

// Behind the backslash. For templates, returns false without an error.
bool Lexer::escape(StringBuilder& out, Token& t, bool isTemplate) {
  const char16_t c = atEnd() ? u'\0' : source_[at_++];
  const auto bad = [&](const char* message) {
    if (!isTemplate) fail(t, message);
    return false;
  };
  switch (c) {
    case 'n': out.add(u'\n'); return true;
    case 't': out.add(u'\t'); return true;
    case 'r': out.add(u'\r'); return true;
    case 'b': out.add(u'\b'); return true;
    case 'f': out.add(u'\f'); return true;
    case 'v': out.add(u'\v'); return true;
    case '\r':
      if (peek() == '\n') ++at_;
      return true;
    case '\n': case 0x2028: case 0x2029: return true;
    case 'x': {
      const int h = digitValue(peek()), l = digitValue(peek(1));
      if (h >= 16 || l >= 16) return bad("invalid hexadecimal escape");
      at_ += 2;
      out.add(static_cast<char16_t>(h * 16 + l));
      return true;
    }
    case 'u': {
      char32_t code = 0;
      if (!unicodeEscape(code)) return bad("invalid Unicode escape");
      out.addCodePoint(code);
      return true;
    }
    default: break;
  }
  if (c < '0' || c > '9') {
    out.add(c);
    return true;
  }
  if (c == '0' && !(peek() >= '0' && peek() <= '9')) {
    out.add(u'\0');
    return true;
  }
  if (isTemplate) return false;
  t.isLegacyOctal = true;
  if (c >= '8') {
    out.add(c);
    return true;
  }
  int v = c - '0';
  for (int i = 0; i < (c <= '3' ? 2 : 1) && peek() >= '0' && peek() <= '7'; ++i) v = v * 8 + (source_[at_++] - '0');
  out.add(static_cast<char16_t>(v));
  return true;
}

void Lexer::string(Token& t, char16_t quote) {
  t.type = Tok::String;
  const uint32_t start = at_;
  while (!atEnd() && peek() != quote && peek() != '\\' && peek() != '\n' && peek() != '\r') ++at_;
  if (peek() == quote && !atEnd()) {
    t.atom = atom(Chars(source_.substr(start, at_ - start)));
    ++at_;
    return;
  }
  StringBuilder out;
  out.add(Chars(source_.substr(start, at_ - start)));
  for (;;) {
    if (atEnd() || peek() == '\n' || peek() == '\r') return fail(t, "unterminated string");
    const char16_t c = source_[at_++];
    if (c == quote) break;
    if (c != '\\') {
      out.add(c);
      continue;
    }
    t.hasEscape = true;
    if (!escape(out, t, false)) return;
  }
  t.atom = atom(out.finish(*vm_)->chars());
}

void Lexer::templatePart(Token& t) {
  t.type = Tok::Template;
  StringBuilder cooked, raw;
  bool isValid = true;
  for (;;) {
    if (atEnd()) return fail(t, "unterminated template");
    char16_t c = source_[at_++];
    if (c == '`') {
      t.isTemplateEnd = true;
      break;
    }
    if (c == '$' && peek() == '{') {
      ++at_;
      break;
    }
    if (c == '\\') {
      const uint32_t start = at_ - 1;
      if (!escape(cooked, t, true)) isValid = false;
      for (uint32_t i = start; i < at_; ++i) {
        if (source_[i] == '\r') {
          raw.add(u'\n');
          if (i + 1 < at_ && source_[i + 1] == '\n') ++i;
        } else {
          raw.add(source_[i]);
        }
      }
      continue;
    }
    if (c == '\r') {
      if (peek() == '\n') ++at_;
      c = '\n';
    }
    cooked.add(c);
    raw.add(c);
  }
  t.raw = atom(raw.finish(*vm_)->chars());
  if (isValid) t.atom = atom(cooked.finish(*vm_)->chars());
}

Token Lexer::templateRest(const Token& brace) {
  Token t;
  t.pos = brace.pos;
  at_ = brace.pos + 1;
  templatePart(t);
  t.end = at_;
  return t;
}

Token Lexer::regExp(const Token& slash) {
  Token t;
  t.hasNewlineBefore = slash.hasNewlineBefore;
  t.pos = slash.pos;
  at_ = slash.pos + 1;
  bool isInClass = false;
  const uint32_t start = at_;
  for (;; ++at_) {
    if (atEnd() || isLineEnd(peek())) {
      fail(t, "unterminated regular expression");
      return t;
    }
    if (peek() == '\\') {
      ++at_;
      if (atEnd() || isLineEnd(peek())) {
        fail(t, "unterminated regular expression");
        return t;
      }
    } else if (peek() == '[') {
      isInClass = true;
    } else if (peek() == ']') {
      isInClass = false;
    } else if (peek() == '/' && !isInClass) {
      break;
    }
  }
  t.atom = atom(Chars(source_.substr(start, at_ - start)));
  const uint32_t flags = ++at_;
  uint32_t length = 0;
  while (!atEnd() && isIdentifierPart(codePoint(&length))) at_ += length;
  if (peek() == '\\') {
    fail(t, "invalid flags of a regular expression");
    return t;
  }
  t.raw = atom(Chars(source_.substr(flags, at_ - flags)));
  t.type = Tok::String;
  t.end = at_;
  return t;
}

void Lexer::punctuator(Token& t) {
  const char16_t c = source_[at_++];
  const auto eat = [&](char16_t what) {
    if (peek() != what) return false;
    ++at_;
    return true;
  };
  const auto orAssign = [&](Tok plain, Tok assign) { t.type = eat('=') ? assign : plain; };
  switch (c) {
    case '{': t.type = Tok::LeftBrace; return;
    case '}': t.type = Tok::RightBrace; return;
    case '(': t.type = Tok::LeftParen; return;
    case ')': t.type = Tok::RightParen; return;
    case '[': t.type = Tok::LeftBracket; return;
    case ']': t.type = Tok::RightBracket; return;
    case ';': t.type = Tok::Semicolon; return;
    case ',': t.type = Tok::Comma; return;
    case ':': t.type = Tok::Colon; return;
    case '~': t.type = Tok::Tilde; return;
    case '.':
      t.type = Tok::Dot;
      if (peek() == '.' && peek(1) == '.') {
        at_ += 2;
        t.type = Tok::Ellipsis;
      }
      return;
    case '?':
      if (eat('?')) return orAssign(Tok::Coalesce, Tok::CoalesceAssign);
      t.type = Tok::Question;
      if (peek() == '.' && !(peek(1) >= '0' && peek(1) <= '9')) {
        ++at_;
        t.type = Tok::QuestionDot;
      }
      return;
    case '=':
      if (eat('>')) {
        t.type = Tok::Arrow;
      } else if (eat('=')) {
        t.type = eat('=') ? Tok::StrictEqual : Tok::Equal;
      } else {
        t.type = Tok::Assign;
      }
      return;
    case '!':
      t.type = !eat('=') ? Tok::Not : eat('=') ? Tok::StrictNotEqual : Tok::NotEqual;
      return;
    case '+':
      if (eat('+')) {
        t.type = Tok::Increment;
        return;
      }
      return orAssign(Tok::Plus, Tok::PlusAssign);
    case '-':
      if (eat('-')) {
        t.type = Tok::Decrement;
        return;
      }
      return orAssign(Tok::Minus, Tok::MinusAssign);
    case '*':
      return eat('*') ? orAssign(Tok::Power, Tok::PowerAssign) : orAssign(Tok::Star, Tok::StarAssign);
    case '/': return orAssign(Tok::Slash, Tok::SlashAssign);
    case '%': return orAssign(Tok::Percent, Tok::PercentAssign);
    case '&':
      return eat('&') ? orAssign(Tok::AndAnd, Tok::AndAndAssign) : orAssign(Tok::And, Tok::AndAssign);
    case '|':
      return eat('|') ? orAssign(Tok::OrOr, Tok::OrOrAssign) : orAssign(Tok::Or, Tok::OrAssign);
    case '^': return orAssign(Tok::Xor, Tok::XorAssign);
    case '<':
      if (eat('<')) return orAssign(Tok::ShiftLeft, Tok::ShiftLeftAssign);
      return orAssign(Tok::Less, Tok::LessEqual);
    case '>':
      if (!eat('>')) return orAssign(Tok::Greater, Tok::GreaterEqual);
      return eat('>') ? orAssign(Tok::ShiftRightZero, Tok::ShiftRightZeroAssign)
                      : orAssign(Tok::ShiftRight, Tok::ShiftRightAssign);
    default: return fail(t, "unexpected character");
  }
}

}  // namespace twb::js
