#include "css/media.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include "base/strings.h"
#include "css/properties.h"
#include "css/selector.h"

namespace twb::css {
namespace {

constexpr int kMaxDepth = 16;

using Kind = MediaCondition::Kind;
using Compare = MediaCondition::Compare;
using Subject = MediaCondition::Subject;

// Features with a fixed answer.
struct Fixed {
  std::string_view name;
  std::string_view value;
  bool inBooleanContext;
};
constexpr Fixed kFixed[] = {
    {"prefers-color-scheme", "light", true},
    {"prefers-reduced-motion", "no-preference", false},
    {"prefers-reduced-transparency", "no-preference", false},
    {"prefers-reduced-data", "no-preference", false},
    {"prefers-contrast", "no-preference", false},
    {"forced-colors", "none", false},
    {"inverted-colors", "none", false},
    {"hover", "hover", true},
    {"any-hover", "hover", true},
    {"pointer", "fine", true},
    {"any-pointer", "fine", true},
    {"update", "fast", true},
    {"display-mode", "browser", true},
    {"overflow-block", "scroll", true},
    {"overflow-inline", "scroll", true},
    {"color-gamut", "srgb", true},
    {"dynamic-range", "standard", true},
    {"video-dynamic-range", "standard", true},
    {"scan", "progressive", true},
};
struct FixedNumber {
  std::string_view name;
  int value;
};
constexpr FixedNumber kFixedNumbers[] = {
    {"color", 8}, {"color-index", 0}, {"monochrome", 0}, {"grid", 0}};

MediaCondition constant(bool value) {
  MediaCondition c;
  c.kind = Kind::Constant;
  c.constant = value;
  return c;
}

std::optional<Subject> subjectFromName(std::string_view name) {
  if (name == "width" || name == "device-width") return Subject::Width;
  if (name == "height" || name == "device-height") return Subject::Height;
  if (name == "aspect-ratio" || name == "device-aspect-ratio") return Subject::AspectRatio;
  if (name == "resolution" || name == "device-pixel-ratio") return Subject::Resolution;
  return std::nullopt;
}

bool parseFeatureValue(Subject subject, bool plainNumber, Tokens tokens, Value& out) {
  Reader c(tokens);
  ParseContext context;
  switch (subject) {
    case Subject::Width:
    case Subject::Height: return parseNumeric(c, kLength, context, out) && c.done();
    case Subject::AspectRatio: {
      Value second = Value::numeric(1, Unit::Number);
      if (!parseNumeric(c, kNumber | kNonNegative, context, out)) return false;
      if (c.consumeDelim('/') && !parseNumeric(c, kNumber | kNonNegative, context, second)) {
        return false;
      }
      out.number = second.number == 0 ? 1e30 : out.number / second.number;
      return c.done();
    }
    case Subject::Resolution: {
      if (c.done()) return false;
      const Token t = *c.peek();
      double factor = 1;
      if (plainNumber) {
        if (!t.is(TokenType::Number)) return false;
      } else {
        if (!t.is(TokenType::Dimension)) return false;
        const std::string unit = toAsciiLower(t.text);
        if (unit == "dpi") {
          factor = 1.0 / 96;
        } else if (unit == "dpcm") {
          factor = 2.54 / 96;
        } else if (unit != "dppx" && unit != "x") {
          return false;
        }
      }
      out = Value::numeric(t.number * factor, Unit::Number);
      c.next();
      return c.done();
    }
  }
  return false;
}

// Consumes "<", "<=", ">", ">=" or "=".
Compare parseCompare(Tokens tokens, size_t& i) {
  if (i >= tokens.size() || !tokens[i].is(TokenType::Delim)) return Compare::None;
  const char c = tokens[i].delim;
  if (c != '<' && c != '>' && c != '=') return Compare::None;
  ++i;
  if (c == '=') return Compare::Equal;
  const bool equal = i < tokens.size() && tokens[i].isDelim('=');
  if (equal) ++i;
  if (c == '<') return equal ? Compare::LessEqual : Compare::Less;
  return equal ? Compare::GreaterEqual : Compare::Greater;
}

Compare mirrored(Compare c) {
  switch (c) {
    case Compare::Less: return Compare::Greater;
    case Compare::LessEqual: return Compare::GreaterEqual;
    case Compare::Greater: return Compare::Less;
    case Compare::GreaterEqual: return Compare::LessEqual;
    default: return c;
  }
}

// The inside of a parenthesis: "name", "name: value" or a range.
MediaCondition parseFeature(Tokens tokens) {
  const MediaCondition unknown;
  tokens = trimSpace(tokens);
  if (tokens.empty()) return unknown;

  // Split at the operators.
  std::vector<Tokens> parts;
  Compare ops[2] = {Compare::None, Compare::None};
  size_t start = 0;
  for (size_t i = 0; i < tokens.size();) {
    const size_t before = i;
    const Compare op = parseCompare(tokens, i);
    if (op == Compare::None) {
      i += tokens[i].skip;
      continue;
    }
    if (parts.size() == 2) return unknown;
    ops[parts.size()] = op;
    parts.push_back(trimSpace(tokens.subspan(start, before - start)));
    start = i;
  }
  parts.push_back(trimSpace(tokens.subspan(start)));

  MediaCondition out;
  out.kind = Kind::Feature;
  if (parts.size() > 1) {
    const auto nameAt = [&](size_t i) -> std::optional<Subject> {
      if (parts[i].size() != 1 || !parts[i][0].is(TokenType::Ident)) return std::nullopt;
      return subjectFromName(toAsciiLower(parts[i][0].text));
    };
    const bool nameFirst = parts.size() == 2 && nameAt(0);
    const auto subject = nameFirst ? nameAt(0) : nameAt(1);
    if (!subject) return unknown;
    out.subject = *subject;
    if (nameFirst) {
      out.compare[0] = ops[0];
      return parseFeatureValue(*subject, false, parts[1], out.value[0]) ? out : unknown;
    }
    out.compare[0] = mirrored(ops[0]);
    if (!parseFeatureValue(*subject, false, parts[0], out.value[0])) return unknown;
    if (parts.size() == 3) {
      const auto isLess = [](Compare c) { return c == Compare::Less || c == Compare::LessEqual; };
      if (ops[0] == Compare::Equal || ops[1] == Compare::Equal ||
          isLess(ops[0]) != isLess(ops[1])) {
        return unknown;
      }
      out.compare[1] = ops[1];
      if (!parseFeatureValue(*subject, false, parts[2], out.value[1])) return unknown;
    }
    return out;
  }

  if (!tokens[0].is(TokenType::Ident)) return unknown;
  std::string name = toAsciiLower(tokens[0].text);
  const Tokens afterName = trimSpace(tokens.subspan(1));
  const bool hasValue = !afterName.empty();
  if (hasValue && !afterName[0].is(TokenType::Colon)) return unknown;
  const Tokens value = hasValue ? trimSpace(afterName.subspan(1)) : Tokens();
  if (hasValue && value.empty()) return unknown;

  if (name == "scripting") {
    MediaCondition scripting;
    scripting.kind = Kind::Scripting;
    if (!hasValue) return scripting;
    if (value.size() != 1 || !value[0].is(TokenType::Ident)) return unknown;
    if (isIdent(value[0], "enabled")) return scripting;
    if (!isIdent(value[0], "none")) return isIdent(value[0], "initial-only") ? constant(false) : unknown;
    MediaCondition none;
    none.kind = Kind::Not;
    none.operands.push_back(std::move(scripting));
    return none;
  }
  for (const Fixed& f : kFixed) {
    if (f.name != name) continue;
    if (!hasValue) return constant(f.inBooleanContext);
    if (value.size() != 1 || !value[0].is(TokenType::Ident)) return unknown;
    return constant(isIdent(value[0], f.value));
  }
  if (name == "orientation" && value.size() == 1 && value[0].is(TokenType::Ident)) {
    out.subject = Subject::AspectRatio;
    out.value[0] = Value::numeric(1, Unit::Number);
    out.compare[0] = isIdent(value[0], "portrait")    ? Compare::LessEqual
                     : isIdent(value[0], "landscape") ? Compare::Greater
                                                      : Compare::None;
    return out.compare[0] == Compare::None ? unknown : out;
  }

  Compare compare = Compare::Equal;
  // -webkit-min-device-pixel-ratio
  const bool webkit = name.starts_with("-webkit-");
  if (webkit) name.erase(0, 8);
  if (name.starts_with("min-")) {
    compare = Compare::GreaterEqual;
    name.erase(0, 4);
  } else if (name.starts_with("max-")) {
    compare = Compare::LessEqual;
    name.erase(0, 4);
  }
  if (compare != Compare::Equal && !hasValue) return unknown;
  if (const auto subject = subjectFromName(name)) {
    const bool pixelRatio = name == "device-pixel-ratio";
    if (webkit != pixelRatio) return unknown;
    if (!hasValue) return constant(true);
    out.subject = *subject;
    out.compare[0] = compare;
    return parseFeatureValue(*subject, pixelRatio, value, out.value[0]) ? out : unknown;
  }
  for (const FixedNumber& f : kFixedNumbers) {
    if (f.name != name) continue;
    if (!hasValue) return constant(f.value != 0);
    if (value.size() != 1 || !value[0].is(TokenType::Number)) return unknown;
    const double v = value[0].number;
    return constant(compare == Compare::Equal          ? f.value == v
                    : compare == Compare::GreaterEqual ? f.value >= v
                                                       : f.value <= v);
  }
  return unknown;
}

// Parses "not X", "X and Y ..." and "X or Y ...", where each operand is in
// parentheses or is a function. Used for media queries and @supports, whose
// operands differ. `operand` gets one component value.
template <typename Operand>
std::optional<MediaCondition> parseCondition(Reader& c, bool allowOr, const Operand& operand) {
  const auto one = [&]() -> std::optional<MediaCondition> {
    if (c.done() || !(c.peek()->is(TokenType::OpenParen) || c.peek()->is(TokenType::Function))) {
      return std::nullopt;
    }
    MediaCondition m = operand(c.current());
    c.next();
    return m;
  };
  if (c.consumeIdent("not")) {
    auto inner = one();
    if (!inner || !c.done()) return std::nullopt;
    MediaCondition out;
    out.kind = Kind::Not;
    out.operands.push_back(std::move(*inner));
    return out;
  }
  auto first = one();
  if (!first || c.done()) return first;
  const bool isAnd = c.consumeIdent("and");
  if (!isAnd && !(allowOr && c.consumeIdent("or"))) return std::nullopt;
  MediaCondition out;
  out.kind = isAnd ? Kind::And : Kind::Or;
  out.operands.push_back(std::move(*first));
  do {
    auto next = one();
    if (!next) return std::nullopt;
    out.operands.push_back(std::move(*next));
  } while (c.consumeIdent(isAnd ? "and" : "or"));
  if (!c.done()) return std::nullopt;
  return out;
}

bool startsCondition(Tokens inside) {
  const Reader c(inside);
  return !c.done() && (c.peek()->is(TokenType::OpenParen) || isIdent(*c.peek(), "not") ||
                       isFunction(*c.peek(), "selector"));
}

MediaCondition parseMediaOperand(Tokens tokens, int depth) {
  if (!tokens[0].is(TokenType::OpenParen) || depth > kMaxDepth) return {};
  const Tokens inside = blockContents(tokens, 0);
  if (startsCondition(inside)) {
    Reader c(inside);
    auto nested = parseCondition(
        c, true, [&](Tokens t) { return parseMediaOperand(t, depth + 1); });
    if (nested) return std::move(*nested);
  }
  return parseFeature(inside);
}

// Null stands for "unknown", as in "not (unknown-feature)".
std::optional<bool> evaluate(const MediaCondition& c, const Viewport& viewport) {
  switch (c.kind) {
    case Kind::Unknown: return std::nullopt;
    case Kind::Constant: return c.constant;
    case Kind::Scripting: return viewport.hasScripts;
    case Kind::Not: {
      const auto v = evaluate(c.operands[0], viewport);
      return v ? std::optional(!*v) : std::nullopt;
    }
    case Kind::And:
    case Kind::Or: {
      const bool decisive = c.kind == Kind::Or;
      bool unknown = false;
      for (const MediaCondition& o : c.operands) {
        const auto v = evaluate(o, viewport);
        if (v == decisive) return decisive;
        unknown = unknown || !v;
      }
      return unknown ? std::nullopt : std::optional(!decisive);
    }
    case Kind::Feature: break;
  }
  double actual = 0;
  switch (c.subject) {
    case Subject::Width: actual = viewport.width; break;
    case Subject::Height: actual = viewport.height; break;
    case Subject::AspectRatio:
      actual = viewport.height > 0 ? double{viewport.width} / viewport.height : 1e30;
      break;
    case Subject::Resolution: actual = viewport.scale; break;
  }
  LengthContext lengths;  // relative to the initial font size
  lengths.viewport = viewport;
  for (int i = 0; i < 2; ++i) {
    const Value& v = c.value[i];
    const double want = v.isNumber() ? v.number : toLength(v, lengths).px;
    bool ok = true;
    switch (c.compare[i]) {
      case Compare::None: break;
      case Compare::Less: ok = actual < want; break;
      case Compare::LessEqual: ok = actual <= want; break;
      // Ratios such as 16/9 have no exact representation.
      case Compare::Equal: ok = std::abs(actual - want) <= 1e-5 * std::abs(want); break;
      case Compare::GreaterEqual: ok = actual >= want; break;
      case Compare::Greater: ok = actual > want; break;
    }
    if (!ok) return false;
  }
  return true;
}

MediaCondition parseSupportsOperand(Tokens tokens, int depth) {
  if (depth > kMaxDepth) return constant(false);
  const Tokens inside = blockContents(tokens, 0);
  if (isFunction(tokens[0], "selector")) {
    return constant(!splitCommas(inside).empty() && parseSelectorList(inside, nullptr) != nullptr);
  }
  if (!tokens[0].is(TokenType::OpenParen)) return constant(false);
  if (startsCondition(inside)) {
    Reader c(inside);
    auto nested = parseCondition(
        c, true, [&](Tokens t) { return parseSupportsOperand(t, depth + 1); });
    return nested ? std::move(*nested) : constant(false);
  }
  Reader c(inside);
  if (c.done() || !c.peek()->is(TokenType::Ident)) return constant(false);
  const std::string_view name = c.peek()->text;
  c.next();
  if (c.done() || !c.peek()->is(TokenType::Colon)) return constant(false);
  ParseContext context;
  DeclarationBlock block;
  return constant(parseDeclaration(name, c.rest().subspan(1), context, block));
}

}  // namespace

MediaQueryList MediaQueryList::parse(Tokens tokens) {
  MediaQueryList list;
  if (trimSpace(tokens).empty()) return list;
  const auto operand = [](Tokens t) { return parseMediaOperand(t, 0); };
  for (const Tokens part : splitCommas(tokens)) {
    Query invalid;  // "not all"
    invalid.negated = invalid.isInvalid = true;
    const auto parseQuery = [&]() -> Query {
      Query q;
      Reader c(part);
      if (c.done()) return invalid;
      if (startsCondition(part)) {
        Reader attempt(part);
        q.condition = parseCondition(attempt, true, operand);
        if (q.condition) return q;
      }
      q.negated = c.consumeIdent("not");
      if (!q.negated) c.consumeIdent("only");
      if (c.done() || !c.peek()->is(TokenType::Ident)) return invalid;
      for (const std::string_view reserved : {"and", "or", "not", "only", "layer"}) {
        if (isIdent(*c.peek(), reserved)) return invalid;
      }
      q.typeMatches = isIdent(*c.peek(), "all") || isIdent(*c.peek(), "screen");
      c.next();
      if (c.done()) return q;
      if (!c.consumeIdent("and")) return invalid;
      // "or" may not be mixed in here, but "not (...)" may stand alone.
      q.condition = parseCondition(c, false, operand);
      return q.condition ? std::move(q) : invalid;
    };
    list.queries_.push_back(parseQuery());
  }
  return list;
}

bool MediaQueryList::isValid(Tokens tokens) {
  const MediaQueryList list = parse(tokens);
  return list.queries_.size() == 1 && !list.queries_[0].isInvalid;
}

bool MediaQueryList::matches(const Viewport& viewport) const {
  return queries_.empty() || std::any_of(queries_.begin(), queries_.end(), [&](const Query& q) {
    if (!q.typeMatches) return q.negated;
    if (!q.condition) return !q.negated;
    const auto v = evaluate(*q.condition, viewport);
    return v && *v != q.negated;
  });
}

bool evaluateSupports(Tokens tokens) {
  Reader c(tokens);
  const auto condition =
      parseCondition(c, true, [](Tokens t) { return parseSupportsOperand(t, 0); });
  return condition && evaluate(*condition, {}).value_or(false);
}

bool supports(std::string_view condition) {
  const TokenList list = tokenize(condition);
  if (evaluateSupports(list.tokens)) return true;
  // The parentheses around a single declaration may be missing.
  const TokenList inside = tokenize("(" + std::string(condition) + ")");
  return evaluateSupports(inside.tokens);
}

bool supports(std::string_view property, std::string_view value) {
  const TokenList list = tokenize(value);
  ParseContext context;
  context.text = list.texts[0];
  DeclarationBlock block;
  return parseDeclaration(property, list.tokens, context, block) && !block.hasImportant;
}

std::optional<LayerName> parseLayerName(Tokens tokens) {
  tokens = trimSpace(tokens);
  LayerName name;
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (i % 2 == 0 ? !tokens[i].is(TokenType::Ident) : !tokens[i].isDelim('.')) return std::nullopt;
    if (i % 2 == 0) name.emplace_back(tokens[i].text);
  }
  if (tokens.size() % 2 == 0 || name.size() > kMaxDepth) return std::nullopt;
  return name;
}

ImportConditions ImportConditions::parse(Tokens tokens) {
  ImportConditions out;
  Reader c(tokens);
  if (c.consumeIdent("layer")) {
    out.layer = LayerName();
  } else if (!c.done() && isFunction(*c.peek(), "layer")) {
    out.layer = parseLayerName(c.contents());
    if (out.layer) c.next();
  }
  if (!c.done() && isFunction(*c.peek(), "supports")) {
    // Either a condition or a single declaration.
    const Tokens inside = c.contents();
    const Tokens whole = c.current();
    std::vector<Token> parenthesised(whole.begin(), whole.end());
    parenthesised[0].type = TokenType::OpenParen;
    out.supported = evaluateSupports(inside) || evaluateSupports(parenthesised);
    c.next();
  }
  out.media = MediaQueryList::parse(c.rest());
  return out;
}

}  // namespace twb::css
