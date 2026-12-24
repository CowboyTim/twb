#pragma once

#include <string>
#include <string_view>

#include "js/ast.h"
#include "js/vm.h"

namespace twb::js {

enum class Tok : uint8_t {
  End, Invalid, Identifier, PrivateName, Number, BigInt, String, Template,
  // Punctuators.
  LeftBrace, RightBrace, LeftParen, RightParen, LeftBracket, RightBracket, Dot, Ellipsis, Semicolon, Comma,
  Question, QuestionDot, Colon, Arrow, Not, Tilde, Increment, Decrement,
  // Binary operators, in the order of BinaryOp.
  Plus, Minus, Star, Slash, Percent, Power, And, Or, Xor, ShiftLeft, ShiftRight, ShiftRightZero,
  // In the order of CompareOp.
  Equal, NotEqual, StrictEqual, StrictNotEqual, Less, LessEqual, Greater, GreaterEqual, In, InstanceOf,
  // In the order of LogicalOp.
  AndAnd, OrOr, Coalesce,
  Assign,
  PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign, PowerAssign, AndAssign, OrAssign, XorAssign,
  ShiftLeftAssign, ShiftRightAssign, ShiftRightZeroAssign,
  AndAndAssign, OrOrAssign, CoalesceAssign,
  // Reserved words.
  Break, Case, Catch, Class, Const, Continue, Debugger, Default, Delete, Do, Else, Enum, Export, Extends, False,
  Finally, For, Function, If, Import, New, Null, Return, Super, Switch, This, Throw, True, Try, Typeof, Var, Void,
  While, With,
};

struct Token {
  Tok type = Tok::End;
  bool hasNewlineBefore = false;
  bool hasEscape = false;       // identifiers and strings
  bool isLegacyOctal = false;   // numbers and strings: not in strict code
  bool isTemplateEnd = false;
  uint32_t pos = 0, end = 0;
  String* atom = nullptr;  // names and text; of a template null if it has bad escapes
  String* raw = nullptr;   // templates
  double number = 0;
  const char* error = nullptr;
};

// Copying it is how the parser looks ahead.
class Lexer {
 public:
  Lexer(VM& vm, Program& program, std::u16string_view source, bool isModule);

  Token next();
  // For a token that is `/` or `/=`: reads a regular expression from there.
  Token regExp(const Token& slash);
  // For a `}` that continues a template.
  Token templateRest(const Token& brace);

  uint32_t position() const { return at_; }
  String* atom(const Chars& c);

 private:
  char16_t peek(size_t ahead = 0) const { return at_ + ahead < source_.size() ? source_[at_ + ahead] : u'\0'; }
  bool atEnd() const { return at_ >= source_.size(); }
  char32_t codePoint(uint32_t* length) const;
  bool skipSpace(Token& t);
  void name(Token& t, bool isPrivate);
  void number(Token& t);
  void string(Token& t, char16_t quote);
  void templatePart(Token& t);
  bool escape(StringBuilder& out, Token& t, bool isTemplate);
  bool unicodeEscape(char32_t& out);
  bool digits(int radix, std::string& out, Token& t);
  void punctuator(Token& t);
  static void fail(Token& t, const char* message) {
    t.type = Tok::Invalid;
    t.error = message;
  }

  VM* vm_;
  Program* program_;
  std::u16string_view source_;
  uint32_t at_ = 0;
  bool isModule_;
  bool isAtLineStart_ = true;
};

bool isIdentifierStart(char32_t c);
bool isIdentifierPart(char32_t c);

}  // namespace twb::js
