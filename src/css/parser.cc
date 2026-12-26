#include "css/parser.h"

#include <algorithm>

#include "base/strings.h"
#include "css/mix.h"

namespace twb::css {
namespace {

constexpr int kMaxRuleDepth = 32;

struct Scope {
  int condition = kNoIndex;
  int layer = kNoIndex;
  int depth = 0;
  std::shared_ptr<const SelectorList> selectors;  // of the enclosing style rule
};

// Declarations that no rules are among.
template <typename Use>
void eachStatement(Tokens tokens, Use use) {
  for (size_t i = 0; i < tokens.size();) {
    if (tokens[i].is(TokenType::Whitespace) || tokens[i].is(TokenType::Semicolon)) {
      ++i;
      continue;
    }
    size_t end = i;
    while (end < tokens.size() && !tokens[end].is(TokenType::Semicolon)) end += tokens[end].skip;
    use(tokens.subspan(i, end - i));
    i = end;
  }
}

class SheetParser {
 public:
  SheetParser(Stylesheet::Rules& rules, const TokenList& list, const UrlResolver* resolve, bool ua)
      : rules_(rules), source_(list.texts[0]->source) {
    context_.resolve = resolve;
    context_.text = list.texts[0];
    context_.allowQuirks = !ua;
    context_.ua = ua;
  }

  // Rules outside of any style rule.
  void ruleList(Tokens tokens, const Scope& scope) {
    for (size_t i = 0; i < tokens.size();) {
      const Token& t = tokens[i];
      if (t.is(TokenType::Whitespace) ||
          (scope.depth == 0 && (t.is(TokenType::Cdo) || t.is(TokenType::Cdc)))) {
        ++i;
      } else if (t.is(TokenType::AtKeyword)) {
        atRule(tokens, i, scope);
      } else {
        const size_t start = i;
        while (i < tokens.size() && !tokens[i].is(TokenType::OpenCurly)) i += tokens[i].skip;
        if (i >= tokens.size()) return;
        styleRule(tokens.subspan(start, i - start), blockContents(tokens, i), scope);
        i += tokens[i].skip;
        importsAllowed_ = false;
      }
    }
  }

  // Declarations and nested rules.
  void blockContent(Tokens tokens, const Scope& scope) {
    DeclarationBlock block;
    const auto flush = [&] {
      if (block.list.empty()) return;
      block.list.shrink_to_fit();
      rules_.styles.push_back({scope.selectors, std::move(block), scope.condition, scope.layer});
      block = {};
    };
    for (size_t i = 0; i < tokens.size();) {
      const Token& t = tokens[i];
      if (t.is(TokenType::Whitespace) || t.is(TokenType::Semicolon)) {
        ++i;
      } else if (t.is(TokenType::AtKeyword)) {
        flush();
        atRule(tokens, i, scope);
      } else {
        size_t end = i;
        const bool custom = isDeclarationOfCustomProperty(tokens.subspan(i));
        while (end < tokens.size() && !tokens[end].is(TokenType::Semicolon) &&
               (custom || !tokens[end].is(TokenType::OpenCurly))) {
          end += tokens[end].skip;
        }
        if (end < tokens.size() && tokens[end].is(TokenType::OpenCurly)) {
          flush();
          styleRule(tokens.subspan(i, end - i), blockContents(tokens, end), scope);
          i = end + tokens[end].skip;
        } else {
          declaration(tokens.subspan(i, end - i), block);
          i = end;
        }
      }
    }
    flush();
  }

  void declaration(Tokens tokens, DeclarationBlock& block) {
    if (!tokens[0].is(TokenType::Ident)) return;
    size_t i = 1;
    if (i < tokens.size() && tokens[i].is(TokenType::Whitespace)) ++i;
    if (i >= tokens.size() || !tokens[i].is(TokenType::Colon)) return;
    parseDeclaration(tokens[0].text, tokens.subspan(i + 1), context_, block);
  }

 private:
  static bool isDeclarationOfCustomProperty(Tokens tokens) {
    if (tokens.empty() || !tokens[0].is(TokenType::Ident) || !tokens[0].text.starts_with("--")) {
      return false;
    }
    size_t i = 1;
    if (i < tokens.size() && tokens[i].is(TokenType::Whitespace)) ++i;
    return i < tokens.size() && tokens[i].is(TokenType::Colon);
  }

  void styleRule(Tokens prelude, Tokens content, const Scope& scope) {
    if (scope.depth >= kMaxRuleDepth || isDeclarationOfCustomProperty(prelude)) return;
    Scope inner = scope;
    inner.selectors = parseSelectorList(prelude, scope.selectors);
    if (!inner.selectors) return;
    ++inner.depth;
    blockContent(content, inner);
  }

  // Moves past the rule, which ends with a block or a semicolon.
  void atRule(Tokens tokens, size_t& i, const Scope& scope) {
    const std::string name = toAsciiLower(tokens[i].text);
    const size_t start = ++i;
    while (i < tokens.size() && !tokens[i].is(TokenType::OpenCurly) &&
           !tokens[i].is(TokenType::Semicolon)) {
      i += tokens[i].skip;
    }
    const Tokens prelude = tokens.subspan(start, i - start);
    const size_t end = i;
    const bool hasBlock = i < tokens.size() && tokens[i].is(TokenType::OpenCurly);
    if (i < tokens.size()) i += tokens[i].skip;

    if (name == "charset") return;
    if (name == "import") {
      if (hasBlock || !importsAllowed_ || scope.depth > 0) return;
      const size_t endOffset = end < tokens.size() ? tokens[end].start : source_.size();
      return importRule(prelude, endOffset);
    }
    if (name == "layer") return layerRule(prelude, hasBlock ? blockContents(tokens, end) : Tokens(),
                                          hasBlock, scope);
    importsAllowed_ = false;
    if (!hasBlock || scope.depth >= kMaxRuleDepth) return;
    if (name == "keyframes" || name == "-webkit-keyframes" || name == "-moz-keyframes") return keyframesRule(prelude, blockContents(tokens, end), scope);
    if (name == "font-face") return fontFaceRule(blockContents(tokens, end), scope);
    if (name == "property") {
      if (scope.selectors) return;
      const std::string which = propertyRuleName(prelude);
      auto rule = which.empty() ? nullptr : parsePropertyRule(which, blockContents(tokens, end), context_);
      if (rule) rules_.properties.push_back({std::move(rule), scope.condition, scope.layer});
      return;
    }
    Scope inner = scope;
    ++inner.depth;
    if (name == "media") {
      inner.condition = static_cast<int>(rules_.conditions.size());
      rules_.conditions.push_back({MediaQueryList::parse(prelude), scope.condition});
    } else if (name != "supports" || !evaluateSupports(prelude)) {
      return;
    }
    group(blockContents(tokens, end), inner);
  }

  void group(Tokens content, const Scope& scope) {
    if (scope.selectors) {
      blockContent(content, scope);
    } else {
      ruleList(content, scope);
    }
  }

  void keyframesRule(Tokens prelude, Tokens content, const Scope& scope) {
    Reader c(prelude);
    if (c.done() || (!c.peek()->is(TokenType::Ident) && !c.peek()->is(TokenType::String))) return;
    KeyframesRule rule;
    rule.name = c.peek()->text;
    const std::string folded = c.peek()->is(TokenType::Ident) ? toAsciiLower(rule.name) : "";
    c.next();
    if (!c.done() || folded == "none" || wideKeyword(prelude) != Wide::None || folded == "default") return;
    for (size_t i = 0; i < content.size();) {
      if (content[i].is(TokenType::Whitespace)) {
        ++i;
        continue;
      }
      const size_t start = i;
      while (i < content.size() && !content[i].is(TokenType::OpenCurly)) i += content[i].skip;
      if (i >= content.size()) break;
      Keyframe frame;
      if (parseOffsets(content.subspan(start, i - start), frame.offsets)) {
        DeclarationBlock block;
        eachStatement(blockContents(content, i), [&](Tokens t) { declaration(t, block); });
        for (Declaration& d : block.list) {
          if (d.important || (d.prop != Prop::Custom && !isOfKeyframe(d.prop))) continue;
          frame.block.add(std::move(d));
        }
        rule.frames.push_back(std::move(frame));
      }
      i += content[i].skip;
    }
    rules_.keyframes.push_back({std::make_shared<const KeyframesRule>(std::move(rule)), scope.condition, scope.layer});
  }
  static bool isOfKeyframe(Prop p) {
    return p == Prop::AnimationTimingFunction || p == Prop::AnimationComposition || isAnimatable(p);
  }
  static bool parseOffsets(Tokens tokens, std::vector<double>& out) {
    for (const Tokens part : splitCommas(tokens)) {
      Reader c(part);
      ParseContext context;
      Value v;
      if (c.done()) return false;
      if (c.peek()->is(TokenType::Ident)) {
        const std::string word = toAsciiLower(c.peek()->text);
        if (word != "from" && word != "to") return false;
        out.push_back(word == "to" ? 1 : 0);
        c.next();
      } else if (parseNumeric(c, kPercent, context, v) && v.kind == Value::Kind::Numeric && v.number >= 0 && v.number <= 100) {
        out.push_back(v.number / 100);
      } else {
        return false;
      }
      if (!c.done()) return false;
    }
    return !out.empty();
  }
  void fontFaceRule(Tokens content, const Scope& scope) {
    FontFaceRule rule;
    eachDeclaration(content, [&](std::string_view name, Tokens value) {
      setDescriptor(rule, toAsciiLower(name), value, context_);
    });
    if (rule.family.empty() || rule.text("src").empty()) return;
    rules_.fontFaces.push_back({std::make_shared<const FontFaceRule>(std::move(rule)), scope.condition, scope.layer});
  }

  // For rules that hold neither rules nor properties.
  template <typename Use>
  static void eachDeclaration(Tokens tokens, Use use) {
    for (size_t i = 0; i < tokens.size();) {
      size_t end = i;
      while (end < tokens.size() && !tokens[end].is(TokenType::Semicolon)) end += tokens[end].skip;
      Reader c(tokens.subspan(i, end - i));
      if (!c.done() && c.peek()->is(TokenType::Ident)) {
        const std::string_view name = c.peek()->text;
        c.next();
        if (c.consume(TokenType::Colon)) use(name, c.rest());
      }
      i = std::min(end + 1, tokens.size());
    }
  }

  void importRule(Tokens prelude, size_t endOffset) {
    Reader c(prelude);
    std::string url;
    if (!c.done() && c.peek()->is(TokenType::String)) {
      url = context_.resolve ? (*context_.resolve)(c.peek()->text) : std::string(c.peek()->text);
      c.next();
    } else if (!parseUrl(c, context_, url)) {
      return;
    }
    if (url.empty()) return;
    std::string media;
    if (!c.done()) {
      const size_t from = c.peek()->start;
      media = source_.substr(from, endOffset - from);
      while (!media.empty() && dom::isHtmlSpace(media.back())) media.pop_back();
    }
    rules_.imports.push_back({std::move(url), std::move(media)});
  }

  void layerRule(Tokens prelude, Tokens content, bool hasBlock, const Scope& scope) {
    const auto add = [&](LayerName name) {
      rules_.layers.push_back({std::move(name), scope.layer, scope.condition});
      return static_cast<int>(rules_.layers.size()) - 1;
    };
    if (!hasBlock) {
      std::vector<LayerName> names;
      for (const Tokens part : splitCommas(prelude)) {
        auto name = parseLayerName(part);
        if (!name) return;
        names.push_back(std::move(*name));
      }
      for (LayerName& name : names) add(std::move(name));
      return;
    }
    importsAllowed_ = false;
    std::optional<LayerName> name = LayerName();
    if (!trimSpace(prelude).empty()) name = parseLayerName(prelude);
    if (!name || scope.depth >= kMaxRuleDepth) return;
    Scope inner = scope;
    ++inner.depth;
    inner.layer = add(std::move(*name));
    group(content, inner);
  }

  Stylesheet::Rules& rules_;
  const std::string& source_;
  ParseContext context_;
  bool importsAllowed_ = true;
};

}  // namespace

Stylesheet::Stylesheet() : rules_(std::make_unique<Rules>()) {}
Stylesheet::~Stylesheet() = default;

const std::vector<Stylesheet::Import>& Stylesheet::imports() const { return rules_->imports; }

std::shared_ptr<const Stylesheet> Stylesheet::parse(std::string_view utf8,
                                                    const UrlResolver& resolve) {
  if (utf8.starts_with("\xef\xbb\xbf")) utf8.remove_prefix(3);
  std::shared_ptr<Stylesheet> sheet(new Stylesheet());
  const TokenList list = tokenize(utf8);
  sheet->text_ = list.texts[0];
  SheetParser(*sheet->rules_, list, resolve ? &resolve : nullptr, false).ruleList(list.tokens, {});
  return sheet;
}

std::shared_ptr<const Stylesheet::Rules> parseBuiltIn(std::string_view source) {
  auto rules = std::make_shared<Stylesheet::Rules>();
  const TokenList list = tokenize(source);
  SheetParser(*rules, list, nullptr, true).ruleList(list.tokens, {});
  return rules;
}

std::shared_ptr<const DeclarationBlock> parseInlineStyle(std::string_view source,
                                                         const UrlResolver& resolve) {
  auto block = std::make_shared<DeclarationBlock>();
  const TokenList list = tokenize(source);
  Stylesheet::Rules unused;
  SheetParser parser(unused, list, resolve ? &resolve : nullptr, false);
  // Nested rules are not supported here; they are skipped like bad input.
  eachStatement(list.tokens, [&](Tokens t) { parser.declaration(t, *block); });
  return block;
}

}  // namespace twb::css
