#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// CSS Syntax Level 3, section 4.

namespace twb::css {

enum class TokenType : uint8_t {
  Ident, Function, AtKeyword, Hash, String, BadString, Url, BadUrl, Delim, Number, Percentage,
  Dimension, Whitespace, Cdo, Cdc, Colon, Semicolon, Comma,
  OpenSquare, CloseSquare, OpenParen, CloseParen, OpenCurly, CloseCurly,
};

struct Token {
  // The name, string or URL without escapes, or a dimension's unit.
  std::string_view text;
  double number = 0;
  uint32_t start = 0;  // offset in the source
  // Distance to the token after this component value: for the start of a block
  // or function, the one after its end. Never leads past the end of the list,
  // so nested blocks can be skipped without recursion.
  uint32_t skip = 1;
  TokenType type = TokenType::Whitespace;
  char delim = 0;
  bool isInteger = false;
  bool hasSign = false;
  bool isId = false;       // Hash: is a valid identifier
  bool unmatched = false;  // closing bracket without an opening one

  bool is(TokenType t) const { return type == t; }
  bool isDelim(char c) const { return type == TokenType::Delim && delim == c; }
  bool isOpen() const {
    return type == TokenType::Function || type == TokenType::OpenSquare ||
           type == TokenType::OpenParen || type == TokenType::OpenCurly;
  }
  bool isClose() const {
    return type == TokenType::CloseSquare || type == TokenType::CloseParen ||
           type == TokenType::CloseCurly;
  }
};

using Tokens = std::span<const Token>;

// What the tokens' text refers to.
struct TokenText {
  std::string source;
  std::deque<std::string> unescaped;
};

struct TokenList {
  std::vector<Token> tokens;
  std::vector<std::shared_ptr<const TokenText>> texts;  // kept alive for the tokens
};

// Comments are dropped. Blocks left open at the end of the input get their
// closing tokens, so every opening token has a matching one.
TokenList tokenize(std::string_view source);

// Recomputes Token::skip after tokens were put together from several lists.
void matchBlocks(std::vector<Token>& tokens);

// The tokens inside a function or block.
inline Tokens blockContents(Tokens tokens, size_t open) {
  return tokens.subspan(open + 1, tokens[open].skip - 2);
}

Tokens trimSpace(Tokens tokens);

bool isName(const Token& t, TokenType type, std::string_view lowerCaseName);
inline bool isIdent(const Token& t, std::string_view s) { return isName(t, TokenType::Ident, s); }
inline bool isFunction(const Token& t, std::string_view s) {
  return isName(t, TokenType::Function, s);
}

// Reads component values one by one, passing over white space.
class Reader {
 public:
  explicit Reader(Tokens tokens) : tokens_(tokens) { skipSpace(); }

  bool done() const { return pos_ >= tokens_.size(); }
  const Token* peek() const { return done() ? nullptr : &tokens_[pos_]; }
  // Moves past the component value.
  void next() {
    pos_ += tokens_[pos_].skip;
    skipSpace();
  }
  // The inside of the block or function at the cursor.
  Tokens contents() const { return blockContents(tokens_, pos_); }
  Tokens rest() const { return tokens_.subspan(pos_); }
  // The single component value at the cursor.
  Tokens current() const { return tokens_.subspan(pos_, tokens_[pos_].skip); }

  bool consume(TokenType type) {
    if (done() || tokens_[pos_].type != type) return false;
    next();
    return true;
  }
  bool consumeDelim(char c) {
    if (done() || !tokens_[pos_].isDelim(c)) return false;
    next();
    return true;
  }
  bool consumeIdent(std::string_view name) {
    if (done() || !isIdent(tokens_[pos_], name)) return false;
    next();
    return true;
  }

 private:
  void skipSpace() {
    while (pos_ < tokens_.size() && tokens_[pos_].type == TokenType::Whitespace) ++pos_;
  }
  Tokens tokens_;
  size_t pos_ = 0;
};

// Splits at top-level commas. An empty input gives one empty part.
std::vector<Tokens> splitCommas(Tokens tokens);

}  // namespace twb::css
