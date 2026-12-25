#include "css/rule_text.h"

#include <algorithm>

#include "base/strings.h"
#include "css/media.h"
#include "css/selector.h"
#include "css/serialize.h"

namespace twb::css {
namespace {

std::string nthText(int32_t a, int32_t b) {
  if (a == 0) return std::to_string(b);
  const std::string step = a == 1 ? "n" : a == -1 ? "-n" : std::to_string(a) + "n";
  return b == 0 ? step : step + (b > 0 ? "+" : "") + std::to_string(b);
}

std::string attributeText(Tokens tokens) {
  std::string out = "[", flag;
  bool hasOperator = false, hasValue = false;
  for (const Token& t : tokens) {
    if (t.is(TokenType::Whitespace)) continue;
    if (t.is(TokenType::Delim)) {
      out += t.delim;
      hasOperator = hasOperator || t.delim == '=';
    } else if (!hasOperator) {
      out += escapeIdentifier(std::string(t.text));
    } else if (!hasValue) {
      out += quoted(t.text);
      hasValue = true;
    } else {
      flag = " " + toAsciiLower(t.text);
    }
  }
  return out + flag + "]";
}

std::string argumentText(const std::string& name, Tokens tokens) {
  if (name.starts_with("nth-")) {
    const auto of = std::find_if(tokens.begin(), tokens.end(), [](const Token& t) { return isIdent(t, "of"); });
    const auto length = static_cast<size_t>(of - tokens.begin());
    int32_t a = 0, b = 0;
    if (!parseNth(tokens.first(length), a, b)) return "";
    return nthText(a, b) + (of == tokens.end() ? "" : " of " + selectorText(tokens.subspan(length + 1)));
  }
  if (name == "is" || name == "where" || name == "matches" || name == "-webkit-any" || name == "-moz-any") {
    // Those that are not valid count as if they were not there, but `&` in
    // them still says something about the rule.
    static const auto kAny = std::make_shared<const SelectorList>();
    std::string out;
    for (const Tokens part : splitCommas(tokens)) {
      const bool isValid = parseSelectorList(part, kAny) != nullptr;
      const bool isNested = std::any_of(part.begin(), part.end(), [](const Token& t) { return t.isDelim('&'); });
      if (isValid || isNested) {
        out += (out.empty() ? "" : ", ") + (isValid ? selectorText(part) : serializeTokens(trimSpace(part)));
      }
    }
    return out;
  }
  if (name != "lang" && name != "dir" && name != "part" && name != "highlight") return selectorText(tokens);
  std::string out;
  for (const Token& t : tokens) {
    if (t.is(TokenType::Whitespace)) continue;
    const bool isFirst = out.empty();
    if (t.is(TokenType::Comma)) {
      out += ",";
    } else {
      out += (isFirst ? "" : " ") + (t.is(TokenType::String) ? quoted(t.text) : escapeIdentifier(std::string(t.text)));
    }
  }
  return out;
}

// One selector without commas.
std::string complexText(Tokens tokens) {
  std::string out;
  bool hasSpace = false;
  for (size_t i = 0; i < tokens.size(); i += tokens[i].skip) {
    const Token& t = tokens[i];
    if (t.is(TokenType::Whitespace)) {
      hasSpace = !out.empty();
      continue;
    }
    if (t.isDelim('>') || t.isDelim('+') || t.isDelim('~')) {
      if (!out.empty()) out += ' ';
      out += t.delim;
      hasSpace = true;
      continue;
    }
    if (hasSpace) out += ' ';
    hasSpace = false;
    const bool isLast = i + 1 >= tokens.size();
    switch (t.type) {
      case TokenType::Ident: out += escapeIdentifier(std::string(t.text)); break;
      case TokenType::Hash: out += "#" + escapeIdentifier(std::string(t.text)); break;
      case TokenType::OpenSquare: out += attributeText(blockContents(tokens, i)); break;
      case TokenType::Colon: {
        size_t name = i + 1;
        const bool isElement = !isLast && tokens[name].is(TokenType::Colon);
        if (isElement) ++name;
        if (name >= tokens.size()) break;
        const std::string word = toAsciiLower(tokens[name].text);
        const bool isOld = word == "before" || word == "after" || word == "first-line" || word == "first-letter";
        out += (isElement || isOld ? "::" : ":") + escapeIdentifier(word);
        if (tokens[name].is(TokenType::Function)) out += "(" + argumentText(word, blockContents(tokens, name)) + ")";
        i = name;
        break;
      }
      case TokenType::Delim:
        if (t.delim == '*') {
          // Says nothing before something else, unless it is of a namespace.
          const Token* next = isLast ? nullptr : &tokens[i + 1];
          if (next && next->isDelim('|')) {
            ++i;  // any namespace is what there is without it
            break;
          }
          if (next && (next->isDelim('.') || next->is(TokenType::Hash) || next->is(TokenType::Colon) || next->is(TokenType::OpenSquare))) break;
        }
        out += t.delim;
        break;
      default: break;
    }
  }
  return out;
}

// ---- Media queries ----

// Whether this may be a condition that means something. Others are left as they are.
bool isOrdinary(Tokens tokens) {
  bool wasWord = false;
  for (const Token& t : tokens) {
    const bool isWord = t.is(TokenType::Ident) || t.is(TokenType::Function) || t.is(TokenType::Number) || t.is(TokenType::Percentage) ||
                        t.is(TokenType::Dimension);
    if (isWord && wasWord) return false;
    const bool isKnown = t.is(TokenType::Whitespace) || t.is(TokenType::OpenParen) || t.is(TokenType::CloseParen) ||
                         t.is(TokenType::Colon) || t.isDelim('<') || t.isDelim('>') || t.isDelim('=') || t.isDelim('/');
    if (!isWord && !isKnown) return false;
    wasWord = isWord && !t.is(TokenType::Function);
  }
  return true;
}

std::string conditionText(Tokens tokens) {
  if (!isOrdinary(tokens)) return serializeTokens(trimSpace(tokens));
  std::string out;
  const auto space = [&] {
    if (!out.empty() && out.back() != ' ') out += ' ';
  };
  for (size_t i = 0; i < tokens.size(); i += tokens[i].skip) {
    const Token& t = tokens[i];
    switch (t.type) {
      case TokenType::Whitespace: space(); break;
      case TokenType::OpenParen: out += "(" + conditionText(blockContents(tokens, i)) + ")"; break;
      case TokenType::Function: out += toAsciiLower(t.text) + "(" + conditionText(blockContents(tokens, i)) + ")"; break;
      case TokenType::Ident: out += toAsciiLower(t.text); break;
      case TokenType::Number: out += serialize(t.number); break;
      case TokenType::Percentage: out += serialize(t.number) + "%"; break;
      case TokenType::Dimension: out += serialize(t.number) + toAsciiLower(t.text); break;
      case TokenType::Colon:
        while (out.ends_with(' ')) out.pop_back();
        out += ": ";
        break;
      case TokenType::Delim:
        if (t.delim == '=' && (out.ends_with("< ") || out.ends_with("> "))) {
          out.back() = '=';
        } else {
          space();
          out += t.delim;
        }
        out += ' ';
        break;
      default: break;
    }
  }
  while (out.ends_with(' ')) out.pop_back();
  return out;
}

}  // namespace

std::string selectorText(Tokens tokens, bool isNested) {
  std::string out;
  for (const Tokens part : splitCommas(tokens)) {
    const Tokens selector = trimSpace(part);
    if (selector.empty()) continue;
    const bool isRelative = selector[0].isDelim('>') || selector[0].isDelim('+') || selector[0].isDelim('~');
    const bool hasOuter = std::any_of(selector.begin(), selector.end(), [](const Token& t) { return t.isDelim('&'); });
    out += (out.empty() ? "" : ", ") + std::string(isNested && (isRelative || !hasOuter) ? "& " : "") + complexText(selector);
  }
  return out;
}

std::vector<std::string> mediaTexts(std::string_view source) {
  std::vector<std::string> out;
  const TokenList list = tokenize(source);
  if (trimSpace(list.tokens).empty()) return out;
  for (const Tokens part : splitCommas(list.tokens)) {
    const Tokens query = trimSpace(part);
    if (!MediaQueryList::isValid(query)) {
      out.emplace_back("not all");
      continue;
    }
    std::string text = conditionText(query);
    if (text.starts_with("all and ")) text.erase(0, 8);
    out.push_back(std::move(text));
  }
  return out;
}

std::string mediaText(std::string_view source) {
  std::string out;
  for (const std::string& t : mediaTexts(source)) out += (out.empty() ? "" : ", ") + t;
  return out;
}

}  // namespace twb::css
