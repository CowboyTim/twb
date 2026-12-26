#include "css/rule_tree.h"

#include <algorithm>

#include "base/strings.h"
#include "css/media.h"
#include "css/parser.h"
#include "css/rule_text.h"
#include "css/selector.h"

namespace twb::css {

using Kind = RuleNode::Kind;

namespace {

constexpr int kMaxDepth = 32;

std::string layerText(const LayerName& name) {
  std::string out;
  for (const Atom& part : name) out += (out.empty() ? "" : ".") + escapeIdentifier(part.str());
  return out;
}

// "from" is written as a number. Empty if it is not valid.
std::string keyText(Tokens tokens) {
  std::string out;
  for (const Tokens part : splitCommas(tokens)) {
    const Tokens key = trimSpace(part);
    if (key.size() != 1) return "";
    std::string one;
    if (isIdent(key[0], "from")) {
      one = "0%";
    } else if (isIdent(key[0], "to")) {
      one = "100%";
    } else if (key[0].is(TokenType::Percentage) && key[0].number >= 0 && key[0].number <= 100) {
      one = serialize(key[0].number) + "%";
    } else {
      return "";
    }
    out += (out.empty() ? "" : ", ") + one;
  }
  return out;
}

// The name of keyframes. Empty if it is not valid.
std::string keyframesName(Tokens tokens) {
  tokens = trimSpace(tokens);
  if (tokens.size() != 1) return "";
  if (tokens[0].is(TokenType::String)) return std::string(tokens[0].text);
  const std::string folded = toAsciiLower(tokens[0].text);
  if (!tokens[0].is(TokenType::Ident) || folded == "none" || folded == "default" || wideKeyword(tokens) != Wide::None) return "";
  return std::string(tokens[0].text);
}

}  // namespace

class TreeParser {
 public:
  explicit TreeParser(std::string_view source) : list_(tokenize(source)), source_(list_.texts[0]->source) {}

  Tokens tokens() const { return list_.tokens; }

  // Appends the rules to those of `parent`. `isStyle` allows declarations among them.
  void rules(Tokens in, RuleNode& parent, bool isStyle, int depth) {
    bool allowsImports = true, allowsNamespaces = true;
    std::string declarations;
    const auto flush = [&] {
      if (declarations.empty()) return;
      if (parent.kind == Kind::Style && parent.rules_.empty()) {
        parent.declarations_ += declarations;
      } else {
        // Something that is not valid makes no difference between them.
        if (!parent.rules_.empty() && parent.rules_.back()->kind == Kind::Declarations) {
          declarations = parent.rules_.back()->source_ + declarations;
          parent.rules_.pop_back();
        }
        auto rule = std::make_shared<RuleNode>(Kind::Declarations);
        rule->declarations_ = declarations;
        rule->source_ = declarations;
        if (!rule->style().text().empty()) add(parent, std::move(rule));
      }
      declarations.clear();
    };
    for (size_t i = 0; i < in.size();) {
      const Token& t = in[i];
      if (t.is(TokenType::Whitespace) || (isStyle && t.is(TokenType::Semicolon)) ||
          (parent.kind == Kind::Sheet && (t.is(TokenType::Cdo) || t.is(TokenType::Cdc)))) {
        ++i;
        continue;
      }
      const size_t start = i;
      const bool isAt = t.is(TokenType::AtKeyword);
      const bool isCustom = isStyle && isCustomDeclaration(in.subspan(i));
      while (i < in.size() && (isCustom || !in[i].is(TokenType::OpenCurly)) && !((isAt || isStyle) && in[i].is(TokenType::Semicolon))) {
        i += in[i].skip;
      }
      const bool hasBlock = i < in.size() && in[i].is(TokenType::OpenCurly);
      if (!hasBlock && !isAt) {
        if (!isStyle) return;
        declarations += slice(in, start, i) + ";";
        continue;
      }
      const size_t block = i;
      if (i < in.size()) i += in[i].skip;
      flush();
      std::shared_ptr<RuleNode> rule = one(in.subspan(start, block - start), hasBlock ? blockContents(in, block) : Tokens(), hasBlock, parent, isStyle, depth);
      const bool isImport = rule && rule->kind == Kind::Import;
      if (rule) {
        if (isImport && !allowsImports) continue;
        if ((isImport || rule->kind == Kind::Namespace) && parent.kind != Kind::Sheet) continue;
        if (rule->kind == Kind::Namespace && !allowsNamespaces) continue;
        rule->source_ = slice(in, start, i);
        // Something may be missing at the end of the text.
        if (i >= in.size() && (hasBlock ? in[i - 1].start >= source_.size() : !in[i - 1].is(TokenType::Semicolon))) rule->isChanged_ = true;
        if (rule->isChanged_) markAround(parent);
      }
      if (rule ? !isImport && rule->kind != Kind::Layers : !isIgnored(t)) allowsImports = false;
      if (rule ? !isImport && rule->kind != Kind::Namespace && rule->kind != Kind::Layers : !isIgnored(t)) allowsNamespaces = false;
      if (rule) add(parent, std::move(rule));
    }
    flush();
  }

  std::shared_ptr<RuleNode> single(const RuleNode& parent) {
    const Tokens in = trimSpace(tokens());
    if (in.empty()) return nullptr;
    size_t i = 0;
    const bool isAt = in[0].is(TokenType::AtKeyword);
    while (i < in.size() && !in[i].is(TokenType::OpenCurly) && !(isAt && in[i].is(TokenType::Semicolon))) i += in[i].skip;
    const bool hasBlock = i < in.size() && in[i].is(TokenType::OpenCurly);
    if (!hasBlock && !isAt) return nullptr;
    if (i < in.size() && i + in[i].skip != in.size()) return nullptr;  // there is more
    auto rule = one(in.first(i), hasBlock ? blockContents(in, i) : Tokens(), hasBlock, parent, parent.isWithin(Kind::Style), 0);
    if (rule) rule->isChanged_ = true;
    return rule;
  }

 private:
  static void add(RuleNode& parent, std::shared_ptr<RuleNode> rule) {
    rule->parent_ = &parent;
    parent.rules_.push_back(std::move(rule));
  }
  static void markAround(RuleNode& parent) { parent.isChanged_ = true; }
  static bool isIgnored(const Token& t) { return isName(t, TokenType::AtKeyword, "charset"); }
  static bool isCustomDeclaration(Tokens in) {
    if (!in[0].is(TokenType::Ident) || !in[0].text.starts_with("--")) return false;
    const Tokens after = trimSpace(in.subspan(1));
    return !after.empty() && after[0].is(TokenType::Colon);
  }

  std::string slice(Tokens in, size_t from, size_t to) const { return sourceText(list_, in.subspan(from, to - from)); }

  std::shared_ptr<RuleNode> one(Tokens prelude, Tokens content, bool hasBlock, const RuleNode& parent, bool isStyle, int depth) {
    if (depth >= kMaxDepth) return nullptr;
    const auto make = [&](Kind kind, std::string text) {
      auto rule = std::make_shared<RuleNode>(kind);
      rule->prelude_ = std::move(text);
      return rule;
    };
    if (parent.kind == Kind::Keyframes) {
      const std::string key = keyText(prelude);
      if (key.empty() || !hasBlock) return nullptr;
      auto rule = make(Kind::Keyframe, key);
      rule->declarations_ = textOf(content);
      return rule;
    }
    if (prelude.empty()) return nullptr;
    if (!prelude[0].is(TokenType::AtKeyword)) {
      // What the parent selects is not known here, but only whether there is one matters.
      static const auto kAny = std::make_shared<const SelectorList>();
      if (!parseSelectorList(prelude, isStyle ? kAny : nullptr)) return nullptr;
      auto rule = make(Kind::Style, selectorText(prelude, isStyle));
      rules(content, *rule, true, depth + 1);
      return rule;
    }
    const std::string name = toAsciiLower(prelude[0].text);
    prelude = trimSpace(prelude.subspan(1));
    if (isStyle && (name == "font-face" || name == "property" || name.ends_with("keyframes"))) return nullptr;
    if (name == "import") return hasBlock ? nullptr : import(prelude);
    if (name == "namespace") return hasBlock ? nullptr : space(prelude);
    if (name == "layer") return layer(prelude, content, hasBlock, isStyle, depth);
    if (!hasBlock) return nullptr;
    std::shared_ptr<RuleNode> rule;
    if (name == "media") {
      rule = make(Kind::Media, mediaText(textOf(prelude)));
    } else if (name == "supports") {
      if (prelude.empty()) return nullptr;
      rule = make(Kind::Supports, textOf(prelude));
    } else if (name == "font-face") {
      rule = make(Kind::FontFace, "");
      eachDeclaration(content, [&](std::string_view descriptor, Tokens value) {
        ParseContext context;
        context.text = list_.texts[0];
        setDescriptor(rule->fontFace_, toAsciiLower(descriptor), value, context);
      });
      return rule;
    } else if (name == "property") {
      const std::string which = propertyRuleName(prelude);
      ParseContext context;
      context.text = list_.texts[0];
      auto property = which.empty() ? nullptr : parsePropertyRule(which, content, context);
      if (!property) return nullptr;
      rule = make(Kind::Property, which);
      rule->property_ = std::move(property);
      return rule;
    } else if (name == "keyframes" || name == "-webkit-keyframes" || name == "-moz-keyframes") {
      const std::string which = keyframesName(prelude);
      if (which.empty()) return nullptr;
      rule = make(Kind::Keyframes, which);
      rules(content, *rule, false, depth + 1);
      return rule;
    } else {
      return nullptr;
    }
    rules(content, *rule, isStyle, depth + 1);
    return rule;
  }

  std::shared_ptr<RuleNode> import(Tokens prelude) {
    auto rule = std::make_shared<RuleNode>(Kind::Import);
    Reader c(prelude);
    if (!address(c, rule->url)) return nullptr;
    if (c.consumeIdent("layer")) {
      rule->layer = "";
    } else if (!c.done() && isFunction(*c.peek(), "layer")) {
      if (const auto name = parseLayerName(c.contents())) {
        rule->layer = layerText(*name);
        c.next();
      }
    }
    if (!c.done() && isFunction(*c.peek(), "supports")) {
      rule->supports = textOf(trimSpace(c.contents()));
      c.next();
    }
    if (!c.done()) rule->media = mediaText(textOf(c.rest()));
    return rule;
  }
  std::shared_ptr<RuleNode> space(Tokens prelude) {
    auto rule = std::make_shared<RuleNode>(Kind::Namespace);
    Reader c(prelude);
    if (!c.done() && c.peek()->is(TokenType::Ident)) {
      rule->prefix = c.peek()->text;
      c.next();
    }
    return address(c, rule->url) && c.done() ? rule : nullptr;
  }
  std::shared_ptr<RuleNode> layer(Tokens prelude, Tokens content, bool hasBlock, bool isStyle, int depth) {
    std::string names;
    for (const Tokens part : splitCommas(prelude)) {
      if (hasBlock && trimSpace(prelude).empty()) break;
      const auto name = parseLayerName(part);
      if (!name || (hasBlock && !names.empty())) return nullptr;
      names += (names.empty() ? "" : ", ") + layerText(*name);
    }
    auto rule = std::make_shared<RuleNode>(hasBlock ? Kind::LayerBlock : Kind::Layers);
    rule->prelude_ = names;
    if (hasBlock) rules(content, *rule, isStyle, depth + 1);
    return rule;
  }

  bool address(Reader& c, std::string& out) const {
    if (c.done()) return false;
    if (c.peek()->is(TokenType::String)) {
      out = c.peek()->text;
      c.next();
      return true;
    }
    ParseContext context;
    context.text = list_.texts[0];
    return parseUrl(c, context, out);
  }

  template <typename Use>
  static void eachDeclaration(Tokens in, Use use) {
    for (size_t i = 0; i < in.size();) {
      size_t end = i;
      while (end < in.size() && !in[end].is(TokenType::Semicolon)) end += in[end].skip;
      Reader c(in.subspan(i, end - i));
      if (!c.done() && c.peek()->is(TokenType::Ident)) {
        const std::string_view name = c.peek()->text;
        c.next();
        if (c.consume(TokenType::Colon)) use(name, c.rest());
      }
      i = std::min(end + 1, in.size());
    }
  }

  std::string textOf(Tokens in) const { return sourceText(list_, in); }

  const TokenList list_;
  const std::string& source_;
};

std::shared_ptr<RuleNode> RuleNode::parseSheet(const std::string& source) {
  auto root = std::make_shared<RuleNode>(Kind::Sheet);
  TreeParser p(source);
  p.rules(p.tokens(), *root, false, 0);
  root->source_ = source;
  return root;
}

std::shared_ptr<RuleNode> RuleNode::parseRule(std::string_view source, const RuleNode& parent) { return TreeParser(source).single(parent); }

std::shared_ptr<RuleNode> RuleNode::parseDeclarations(std::string_view source) {
  auto rule = std::make_shared<RuleNode>(Kind::Declarations);
  rule->style_ = InlineStyle::parse(source);
  rule->isChanged_ = true;
  return rule->style_->text().empty() ? nullptr : rule;
}

void RuleNode::changed() {
  for (RuleNode* n = this; n; n = n->parent_) {
    n->isChanged_ = true;
    ++n->changes_;
  }
}

void RuleNode::insert(size_t at, std::shared_ptr<RuleNode> rule) {
  rule->parent_ = this;
  rules_.insert(rules_.begin() + static_cast<ptrdiff_t>(at), std::move(rule));
  changed();
}
void RuleNode::remove(size_t at) {
  rules_[at]->parent_ = nullptr;
  rules_.erase(rules_.begin() + static_cast<ptrdiff_t>(at));
  changed();
}
void RuleNode::clear() {
  for (const auto& r : rules_) r->parent_ = nullptr;
  rules_.clear();
  changed();
}

bool RuleNode::isWithin(Kind k) const {
  for (const RuleNode* n = this; n; n = n->parent_) {
    if (n->kind == k) return true;
  }
  return false;
}

const InlineStyle& RuleNode::style() const {
  if (!style_) {
    style_ = InlineStyle::parse(declarations_);
    declarations_ = {};
  }
  return *style_;
}
void RuleNode::setStyle(InlineStyle style) {
  style_ = std::move(style);
  declarations_ = {};
  changed();
}

bool RuleNode::setDescriptor(std::string_view name, std::string_view value) {
  const std::string lower = toAsciiLower(name);
  if (value.empty()) {
    if (std::erase_if(fontFace_.texts, [&](const auto& t) { return t.first == lower; }) == 0) return false;
  } else if (!css::setDescriptor(fontFace_, lower, value, nullptr)) {
    return false;
  }
  changed();
  return true;
}

void RuleNode::clearDescriptors() {
  fontFace_ = {};
  changed();
}

void RuleNode::setMedia(std::string text) {
  media = std::move(text);
  changed();
}

bool RuleNode::setPrelude(std::string_view text) {
  const TokenList list = tokenize(text);
  const Tokens tokens = trimSpace(list.tokens);
  std::string next;
  if (kind == Kind::Style) {
    static const auto kAny = std::make_shared<const SelectorList>();
    if (std::any_of(tokens.begin(), tokens.end(), [](const Token& t) { return t.is(TokenType::OpenCurly); })) return false;
    const bool isNested = parent_ && parent_->isWithin(Kind::Style);
    if (!parseSelectorList(tokens, isNested ? kAny : nullptr)) return false;
    next = selectorText(tokens, isNested);
  } else if (kind == Kind::Keyframe) {
    next = keyText(tokens);
    if (next.empty()) return false;
  } else if (kind == Kind::Media) {
    next = mediaText(text);
  } else if (kind == Kind::Keyframes) {
    next = text;
  } else {
    return false;
  }
  if (next == prelude_) return true;
  prelude_ = std::move(next);
  changed();
  return true;
}

std::string RuleNode::write(bool isSource) const {
  const auto child = [&](const RuleNode& r) { return isSource ? r.source() : r.text(); };
  const auto line = [&](const RuleNode& r) {
    const std::string own = child(r);
    return own.empty() ? own : "  " + own + "\n";
  };
  const auto block = [&](const std::string& start) {
    std::string out = start + " {\n";
    for (const auto& r : rules_) out += line(*r);
    return out + "}";
  };
  switch (kind) {
    case Kind::Sheet: {
      std::string out;
      for (const auto& r : rules_) out += child(*r) + "\n";
      return out;
    }
    case Kind::Style: {
      const std::string own = style().text();
      if (rules_.empty()) return prelude_ + " { " + own + (own.empty() ? "}" : " }");
      std::string out = prelude_ + " {\n" + (own.empty() ? "" : "  " + own + "\n");
      for (const auto& r : rules_) out += line(*r);
      return out + "}";
    }
    case Kind::Keyframe: {
      const std::string own = style().text();
      return prelude_ + " { " + own + (own.empty() ? "}" : " }");
    }
    case Kind::Declarations: return style().text();
    case Kind::Import:
      return "@import url(" + quoted(url) + ")" + (!layer ? "" : layer->empty() ? " layer" : " layer(" + *layer + ")") +
             (supports ? " supports(" + *supports + ")" : "") + (media.empty() ? "" : " " + media) + ";";
    case Kind::Namespace: return "@namespace " + (prefix.empty() ? "" : escapeIdentifier(prefix) + " ") + "url(" + quoted(url) + ");";
    case Kind::Media: return block(prelude_.empty() ? "@media" : "@media " + prelude_);
    case Kind::Supports: return block("@supports " + prelude_);
    case Kind::LayerBlock: return block(prelude_.empty() ? "@layer" : "@layer " + prelude_);
    case Kind::Layers: return "@layer " + prelude_ + ";";
    case Kind::Keyframes: {
      const TokenList list = tokenize(escapeIdentifier(prelude_));
      const bool isWord = keyframesName(list.tokens) == prelude_ && !prelude_.empty();
      return block("@keyframes " + (isWord ? escapeIdentifier(prelude_) : quoted(prelude_)));
    }
    case Kind::FontFace: {
      std::string out = "@font-face { ";
      for (const auto& [name, value] : fontFace_.texts) out += name + ": " + (name == "font-family" ? quoted(value) : value) + "; ";
      return out + "}";
    }
    case Kind::Property: {
      const PropertyRule& p = *property_;
      std::string out = "@property " + escapeIdentifier(prelude_) + " { syntax: " + quoted(p.syntaxText) + "; inherits: " + (p.inherits ? "true" : "false") + "; ";
      if (p.initial) out += "initial-value: " + p.initialText + "; ";
      return out + "}";
    }
  }
  return "";
}

// ---- Sheets ----

const std::shared_ptr<RuleNode>& SheetModel::tree() {
  if (!root_) root_ = RuleNode::parseSheet(sheet_ ? sheet_->source() : "");
  return root_;
}

void SheetModel::replace(const std::string& source) {
  RuleNode& tree = root();
  // Imports are not for sheets that scripts make.
  const auto fresh = RuleNode::parseSheet(source);
  tree.clear();
  for (const auto& r : fresh->rules()) {
    if (r->kind != Kind::Import) tree.insert(tree.rules().size(), r);
  }
}

std::shared_ptr<const Stylesheet> SheetModel::sheet() {
  if (root_ && changes_ != root_->changes()) {
    changes_ = root_->changes();
    sheet_ = Stylesheet::parse(root_->source(), resolve_);
  }
  return sheet_;
}

}  // namespace twb::css
