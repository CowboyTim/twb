#include "css/registry.h"

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "css/properties.h"
#include "css/serialize.h"
#include "css/variables.h"

namespace twb::css {
namespace {

constexpr size_t kMaxParts = 100;

struct Type {
  std::string_view name, grammar;
};
constexpr Type kTypes[] = {
    {"length", "<length>"}, {"number", "<number>"}, {"percentage", "<percentage>"}, {"length-percentage", "<lp>"},
    {"string", "<string>"}, {"color", "<color>"}, {"image", "<image>"}, {"url", "<url>"}, {"integer", "<integer>"},
    {"angle", "<angle>"}, {"time", "<time>"}, {"resolution", "<resolution>"}, {"transform-function", "<transform>"},
    {"custom-ident", "<custom-ident>"}, {"transform-list", "<transform>+"},
};

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

bool isReserved(std::string_view word) {
  const std::string s = toAsciiLower(word);
  constexpr std::string_view kReserved[] = {"initial", "inherit", "unset", "revert", "revert-layer", "default"};
  return std::find(std::begin(kReserved), std::end(kReserved), s) != std::end(kReserved);
}

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && isSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && isSpace(s.back())) s.remove_suffix(1);
  return s;
}

}  // namespace

// ---- Syntaxes ----

std::optional<Syntax> Syntax::parse(std::string_view text) {
  text = trimmed(text);
  Syntax out;
  if (text == "*") return out;
  for (size_t at = 0; at <= text.size();) {
    const size_t end = std::min(text.find('|', at), text.size());
    std::string_view s = trimmed(text.substr(at, end - at));
    at = end + 1;
    if (out.parts_.size() >= kMaxParts) return std::nullopt;
    Part p;
    if (s.ends_with('+') || s.ends_with('#')) {
      p.repeat = s.back() == '+' ? Repeat::Spaces : Repeat::Commas;
      s.remove_suffix(1);
    }
    if (s.starts_with('<')) {
      if (!s.ends_with('>')) return std::nullopt;
      const auto type = std::find_if(std::begin(kTypes), std::end(kTypes), [&](const Type& t) { return t.name == s.substr(1, s.size() - 2); });
      if (type == std::end(kTypes) || (type->name == "transform-list" && p.repeat != Repeat::None)) return std::nullopt;
      p.grammar = type->grammar;
    } else {
      const TokenList list = tokenize(s);
      if (list.tokens.size() != 1 || !list.tokens[0].is(TokenType::Ident) || isReserved(list.tokens[0].text)) return std::nullopt;
      p.word = list.tokens[0].text;
    }
    out.parts_.push_back(std::move(p));
  }
  return out;
}

bool Syntax::one(const Part& p, Reader& c, ParseContext& context, Terms& out) {
  if (c.done()) return false;
  if (p.grammar == "<angle>" && c.peek()->is(TokenType::Number)) return false;  // not even 0
  if (!p.grammar.empty() && p.grammar != "<custom-ident>") return parseValueOf(p.grammar, c, context, out);
  const Token& t = *c.peek();
  if (!t.is(TokenType::Ident) || (p.grammar.empty() ? t.text != p.word : isReserved(t.text))) return false;
  out.push_back(Term::word(t.text));
  c.next();
  return true;
}

std::optional<Terms> Syntax::read(Tokens value, ParseContext& context, std::string_view* type) const {
  for (const Part& p : parts_) {
    Reader c(value);
    Terms out;
    bool ok = one(p, c, context, out);
    while (ok && p.repeat != Repeat::None && !c.done()) {
      if (p.repeat == Repeat::Commas) {
        ok = c.consume(TokenType::Comma);
        if (ok) out.push_back(Term::comma());
      }
      ok = ok && one(p, c, context, out);
    }
    if (!ok || !c.done()) continue;
    if (type) *type = p.grammar;
    return out;
  }
  return std::nullopt;
}

// ---- Rules ----

std::string propertyRuleName(Tokens prelude) {
  prelude = trimSpace(prelude);
  if (prelude.size() != 1 || !prelude[0].is(TokenType::Ident) || !prelude[0].text.starts_with("--") || prelude[0].text.size() == 2) return "";
  return std::string(prelude[0].text);
}

std::shared_ptr<const PropertyRule> makePropertyRule(std::string_view name, std::string_view syntax, bool inherits,
                                                     const Tokens* initial, const ParseContext& context) {
  const auto parsed = Syntax::parse(syntax);
  if (!parsed || (!initial && !parsed->isUniversal())) return nullptr;
  auto rule = std::make_shared<PropertyRule>();
  rule->name = Atom(name);
  rule->syntaxText = syntax;
  rule->syntax = *parsed;
  rule->inherits = inherits;
  if (!initial) return rule;
  const Tokens value = trimSpace(*initial);
  rule->initialText = serializeTokens(value);
  if (wideKeyword(value) != Wide::None) return nullptr;
  const auto raw = makeRaw(Prop::Custom, name, value, context);
  if (!raw || raw->hasReferences) return nullptr;
  if (!parsed->isUniversal()) {
    ParseContext resolved;  // the addresses are
    auto terms = parsed->read(raw->list.tokens, resolved);
    // It has to mean the same everywhere.
    if (!terms || dependsOnFont(*terms)) return nullptr;
    rule->initialTerms = std::move(*terms);
  }
  rule->initial = std::shared_ptr<const TokenList>(raw, &raw->list);
  return rule;
}

std::shared_ptr<const PropertyRule> parsePropertyRule(std::string_view name, Tokens block, const ParseContext& context) {
  std::optional<std::string> syntax;
  std::optional<bool> inherits;
  std::optional<Tokens> initial;
  for (size_t i = 0; i < block.size();) {
    size_t end = i;
    while (end < block.size() && !block[end].is(TokenType::Semicolon)) end += block[end].skip;
    Reader c(block.subspan(i, end - i));
    i = end + 1;
    if (c.done() || !c.peek()->is(TokenType::Ident)) continue;
    const std::string descriptor = toAsciiLower(c.peek()->text);
    c.next();
    if (!c.consume(TokenType::Colon)) continue;
    const Tokens value = trimSpace(c.rest());
    if (descriptor == "initial-value") {
      initial = value;
    } else if (value.size() != 1) {
      continue;
    } else if (descriptor == "syntax" && value[0].is(TokenType::String)) {
      syntax = value[0].text;
    } else if (descriptor == "inherits" && (isIdent(value[0], "true") || isIdent(value[0], "false"))) {
      inherits = isIdent(value[0], "true");
    }
  }
  if (!syntax || !inherits) return nullptr;
  return makePropertyRule(name, *syntax, *inherits, initial ? &*initial : nullptr, context);
}

// ---- The registry ----

Registry::Registry(Map rules, const LengthContext& context) : rules_(std::move(rules)) {
  std::vector<CustomProperties::Entry> values;
  for (const auto& [name, rule] : rules_) {
    if (!rule->initial) continue;
    values.push_back({name, rule->syntax.isUniversal() ? rule->initial : tokensOf(computeValue(rule->initialTerms, context))});
  }
  if (!values.empty()) initial_ = CustomProperties::extend(nullptr, std::move(values));
}

std::shared_ptr<const TokenList> tokensOf(const Terms& computed) {
  return std::make_shared<const TokenList>(tokenize(serializeCustom(computed)));
}

bool dependsOnFont(const Terms& specified) {
  const auto isRelative = [](Unit u) { return u == Unit::Em || u == Unit::Rem; };
  return std::any_of(specified.begin(), specified.end(), [&](const Term& t) {
    if (t.is(Term::Kind::Length) && !t.calc && isRelative(t.unit)) return true;
    if (t.calc && std::any_of(t.calc->calc.begin(), t.calc->calc.end(), [&](const CalcOp& op) { return isRelative(op.unit); })) return true;
    return dependsOnFont(t.parts);
  });
}

}  // namespace twb::css
