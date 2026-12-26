#include "css/variables.h"

#include <algorithm>
#include <functional>
#include <optional>

namespace twb::css {
namespace {

// Guards against values that double in size with every reference. The second
// limit is for all custom properties of one element.
constexpr size_t kMaxTokens = 1 << 14;
constexpr size_t kMaxTotalTokens = 1 << 18;
constexpr int kMaxFallbackDepth = 16;
constexpr int kMaxChain = 6;

bool isReference(const Token& t) { return isFunction(t, "var") || isFunction(t, "env"); }

bool before(const Atom& a, const Atom& b) {
  return std::less<const void*>()(&a.str(), &b.str());
}

struct Reference {
  const Token* name = nullptr;
  std::optional<Tokens> fallback;
};

// `tokens` are the arguments.
std::optional<Reference> parseReference(Tokens tokens, bool isVar) {
  Reference r;
  Reader c(tokens);
  if (c.done() || !c.peek()->is(TokenType::Ident)) return std::nullopt;
  if (isVar && (!c.peek()->text.starts_with("--") || c.peek()->text.size() == 2)) {
    return std::nullopt;
  }
  r.name = c.peek();
  c.next();
  if (!isVar) {  // env() takes indices
    while (!c.done() && c.peek()->is(TokenType::Number)) c.next();
  }
  if (c.done()) return r;
  if (!c.peek()->is(TokenType::Comma)) return std::nullopt;
  r.fallback = c.rest().subspan(1);
  return r;
}

// Gives the value of a custom property, or null.
using Lookup = std::function<const TokenList*(const Atom&)>;

class Substitution {
 public:
  Substitution(const Lookup& lookup, TokenList& out) : lookup_(lookup), out_(out) {}

  bool run(const TokenList& value) {
    keep(value);
    if (!append(value.tokens, 0)) return false;
    matchBlocks(out_.tokens);
    return true;
  }

 private:
  void keep(const TokenList& list) {
    for (const auto& text : list.texts) {
      if (std::find(out_.texts.begin(), out_.texts.end(), text) == out_.texts.end()) {
        out_.texts.push_back(text);
      }
    }
  }

  bool append(Tokens tokens, int depth) {
    if (depth > kMaxFallbackDepth) return false;
    for (size_t i = 0; i < tokens.size();) {
      const Token& t = tokens[i];
      if (!isReference(t)) {
        ++i;  // into blocks, too
        // The parsers rely on there being one white space token at most.
        if (t.is(TokenType::Whitespace) && !out_.tokens.empty() &&
            out_.tokens.back().is(TokenType::Whitespace)) {
          continue;
        }
        if (out_.tokens.size() >= kMaxTokens) return false;
        out_.tokens.push_back(t);
        continue;
      }
      const bool isVar = isFunction(t, "var");
      const auto r = parseReference(blockContents(tokens, i), isVar);
      if (!r) return false;
      i += t.skip;
      if (isVar) {
        if (const TokenList* v = lookup_(Atom(r->name->text))) {
          if (out_.tokens.size() + v->tokens.size() > kMaxTokens) return false;
          keep(*v);
          out_.tokens.insert(out_.tokens.end(), v->tokens.begin(), v->tokens.end());
          continue;
        }
      } else if (r->name->text.starts_with("safe-area-inset-")) {
        Token zero;
        zero.type = TokenType::Dimension;
        zero.text = "px";
        out_.tokens.push_back(zero);
        continue;
      }
      if (!r->fallback || !append(*r->fallback, depth + 1)) return false;
    }
    return true;
  }

  const Lookup& lookup_;
  TokenList& out_;
};

// Evaluates properties that refer to each other, dependencies first. This is
// Tarjan's algorithm for strongly connected components, which finds both the
// order and the cycles, with an explicit stack so that chains may be long.
class Resolver {
 public:
  // `parent`: all those of the parent; `start`: what is there without any declaration.
  Resolver(const CustomProperties* parent, const CustomProperties* start, std::span<const CustomDeclaration> declared, const CustomContext& context)
      : parent_(parent), start_(start), declared_(declared), context_(context), items_(declared.size()) {}

  bool usesFont() const { return usesFont_; }

  std::vector<CustomProperties::Entry> run() {
    for (size_t i = 0; i < items_.size(); ++i) {
      if (!items_[i].order) visit(i);
    }
    std::vector<CustomProperties::Entry> out;
    out.reserve(items_.size());
    for (size_t i = 0; i < items_.size(); ++i) {
      out.push_back({declared_[i].name, std::move(items_[i].value)});
    }
    return out;
  }

 private:
  struct Item {
    size_t order = 0;  // of the visit, from 1
    size_t lowest = 0;
    bool open = false;  // its component is not complete yet
    bool cyclic = false;
    CustomProperties::Value value;
  };
  struct Frame {
    size_t item;
    size_t token = 0;
  };

  std::optional<size_t> indexOf(const Atom& name) const {
    const auto it = std::lower_bound(
        declared_.begin(), declared_.end(), name,
        [](const CustomDeclaration& d, const Atom& n) { return before(d.name, n); });
    if (it == declared_.end() || !(it->name == name)) return std::nullopt;
    return static_cast<size_t>(it - declared_.begin());
  }

  // The next property that the item refers to. References in unused fallbacks
  // count as well.
  std::optional<size_t> nextDependency(Frame& f) const {
    const RawValue* raw = declared_[f.item].value.get();
    if (!raw || !raw->hasReferences) return std::nullopt;
    const Tokens tokens = raw->list.tokens;
    while (f.token < tokens.size()) {
      const size_t i = f.token++;
      if (!isFunction(tokens[i], "var")) continue;
      const auto r = parseReference(blockContents(tokens, i), true);
      if (!r) continue;
      if (const auto d = indexOf(Atom(r->name->text))) return d;
    }
    return std::nullopt;
  }

  void open(size_t i) {
    items_[i].order = items_[i].lowest = ++counter_;
    items_[i].open = true;
    component_.push_back(i);
    frames_.push_back({i});
  }

  void visit(size_t start) {
    open(start);
    while (!frames_.empty()) {
      const size_t i = frames_.back().item;
      if (const auto d = nextDependency(frames_.back())) {
        if (!items_[*d].order) {
          open(*d);
        } else if (items_[*d].open) {
          items_[i].lowest = std::min(items_[i].lowest, items_[*d].order);
          if (*d == i) items_[i].cyclic = true;
        }
        continue;
      }
      frames_.pop_back();
      if (!frames_.empty()) {
        Item& previous = items_[frames_.back().item];
        previous.lowest = std::min(previous.lowest, items_[i].lowest);
      }
      if (items_[i].lowest == items_[i].order) close(i);
    }
  }

  // Everything opened since `first` depends on each other.
  void close(size_t first) {
    const bool isCycle = component_.back() != first || items_[first].cyclic;
    size_t i;
    do {
      i = component_.back();
      evaluate(i, isCycle);
      component_.pop_back();
      items_[i].open = false;
    } while (i != first);
  }

  void evaluate(size_t i, bool isCycle) {
    const CustomDeclaration& d = declared_[i];
    const PropertyRule* const rule = context_.registry.find(d.name);
    CustomProperties::Value& out = items_[i].value;
    const auto inherit = [&] { out = parent_ ? parent_->share(d.name) : rule ? initialOf(d.name) : nullptr; };
    const auto unset = [&] { !rule || rule->inherits ? inherit() : void(out = initialOf(d.name)); };
    if (d.computed) {
      out = d.computed;
      return;
    }
    if (!d.value) {
      d.isInherit ? inherit() : void(out = rule ? initialOf(d.name) : nullptr);
      return;
    }
    if (!isCycle) out = substituted(*d.value);
    if (out) {
      switch (wideKeyword(trimSpace(out->tokens))) {
        case Wide::None: break;
        case Wide::Initial: out = rule ? initialOf(d.name) : nullptr; return;
        case Wide::Inherit: return inherit();
        default: return unset();
      }
    }
    if (!rule || rule->syntax.isUniversal()) return;
    if (out) out = typed(*rule, *out);
    if (!out) unset();
  }

  CustomProperties::Value initialOf(const Atom& name) const {
    const auto& all = context_.registry.initial();
    return all ? all->share(name) : nullptr;
  }

  // Null if it does not fit.
  CustomProperties::Value typed(const PropertyRule& rule, const TokenList& list) {
    ParseContext context;  // addresses were resolved before
    if (!list.texts.empty()) context.text = list.texts[0];
    const auto terms = rule.syntax.read(list.tokens, context);
    if (!terms) return nullptr;
    usesFont_ = usesFont_ || dependsOnFont(*terms);
    return tokensOf(computeValue(*terms, context_.lengths));
  }

  CustomProperties::Value substituted(const RawValue& raw) {
    // Shares ownership with the stylesheet's value.
    if (!raw.hasReferences) return CustomProperties::Value(raw.shared_from_this(), &raw.list);
    if (total_ >= kMaxTotalTokens) return nullptr;
    const Lookup lookup = [this](const Atom& name) {
      const auto d = indexOf(name);
      return d ? items_[*d].value.get() : start_ ? start_->find(name) : nullptr;
    };
    auto result = std::make_shared<TokenList>();
    if (!Substitution(lookup, *result).run(raw.list)) return nullptr;
    total_ += result->tokens.size();
    return result;
  }

  const CustomProperties* parent_;
  const CustomProperties* start_;
  std::span<const CustomDeclaration> declared_;
  const CustomContext& context_;
  std::vector<Item> items_;
  std::vector<Frame> frames_;
  std::vector<size_t> component_;
  size_t counter_ = 0;
  size_t total_ = 0;
  bool usesFont_ = false;
};

}  // namespace

bool containsReferences(Tokens value) {
  return std::any_of(value.begin(), value.end(), isReference);
}

std::shared_ptr<const RawValue> makeRaw(Prop prop, std::string_view name, Tokens value,
                                        const ParseContext& context) {
  auto raw = std::make_shared<RawValue>();
  raw->property = prop;
  if (prop == Prop::Custom) raw->name = Atom(name);
  bool hasUrl = false;
  for (size_t i = 0; i < value.size(); ++i) {
    const Token& t = value[i];
    if (t.is(TokenType::BadString) || t.is(TokenType::BadUrl) || t.unmatched) return nullptr;
    if (isReference(t)) {
      if (!parseReference(blockContents(value, i), isFunction(t, "var"))) return nullptr;
      raw->hasReferences = true;
    }
    hasUrl = hasUrl || t.is(TokenType::Url) || isFunction(t, "url") || isFunction(t, "src");
  }
  for (size_t i = 0; i < value.size(); i += value[i].skip) {
    if (value[i].isDelim('!') || value[i].is(TokenType::Semicolon)) return nullptr;
  }
  raw->list.tokens.assign(value.begin(), value.end());
  if (context.text) raw->list.texts.push_back(context.text);
  if (hasUrl && context.resolve) {
    // The value may end up in a document or sheet with another base URL.
    auto urls = std::make_shared<TokenText>();
    std::vector<Token>& tokens = raw->list.tokens;
    for (size_t i = 0; i < tokens.size(); ++i) {
      if (isFunction(tokens[i], "url") || isFunction(tokens[i], "src")) {
        if (i + 1 >= tokens.size()) break;
        ++i;
        if (tokens[i].is(TokenType::Whitespace) && i + 1 < tokens.size()) ++i;
        if (!tokens[i].is(TokenType::String)) continue;
      } else if (!tokens[i].is(TokenType::Url)) {
        continue;
      }
      if (tokens[i].text.empty()) continue;
      tokens[i].text = urls->unescaped.emplace_back((*context.resolve)(tokens[i].text));
    }
    raw->list.texts.push_back(std::move(urls));
  }
  return raw;
}

const CustomProperties::Entry* CustomProperties::findOwn(const Atom& name) const {
  const auto it = std::lower_bound(entries_.begin(), entries_.end(), name,
                                   [](const Entry& e, const Atom& n) { return before(e.name, n); });
  return it != entries_.end() && it->name == name ? &*it : nullptr;
}

const TokenList* CustomProperties::find(const Atom& name) const {
  for (const CustomProperties* p = this; p; p = p->parent_.get()) {
    if (const Entry* e = p->findOwn(name)) return e->value.get();
  }
  return nullptr;
}
CustomProperties::Value CustomProperties::share(const Atom& name) const {
  for (const CustomProperties* p = this; p; p = p->parent_.get()) {
    if (const Entry* e = p->findOwn(name)) return e->value;
  }
  return nullptr;
}

std::shared_ptr<const CustomProperties> CustomProperties::extend(
    std::shared_ptr<const CustomProperties> parent, std::vector<Entry> declared) {
  auto result = std::make_shared<CustomProperties>();
  const auto byName = [](const Entry& a, const Entry& b) { return before(a.name, b.name); };
  std::sort(declared.begin(), declared.end(), byName);
  result->entries_ = std::move(declared);
  // Some sheets set the same properties on every element. Dropping what is
  // hidden keeps the chain short then.
  while (parent && std::all_of(parent->entries_.begin(), parent->entries_.end(),
                               [&](const Entry& e) { return result->findOwn(e.name); })) {
    parent = parent->parent_;
  }
  if (parent && parent->depth_ + 1 >= kMaxChain) {
    for (const CustomProperties* p = parent.get(); p; p = p->parent_.get()) {
      std::vector<Entry> merged;
      std::set_union(result->entries_.begin(), result->entries_.end(), p->entries_.begin(),
                     p->entries_.end(), std::back_inserter(merged), byName);
      result->entries_ = std::move(merged);
    }
    parent = nullptr;
  }
  result->depth_ = parent ? parent->depth_ + 1 : 0;
  result->parent_ = std::move(parent);
  return result;
}

bool substitute(const TokenList& value, const CustomProperties* properties, TokenList& out) {
  const Lookup lookup = [&](const Atom& name) {
    return properties ? properties->find(name) : nullptr;
  };
  return Substitution(lookup, out).run(value);
}

std::shared_ptr<const CustomProperties> computeCustomProperties(
    const std::shared_ptr<const CustomProperties>& parent, std::span<const CustomDeclaration> declared,
    const CustomContext& context, bool& usesFont) {
  std::vector<CustomDeclaration> sorted(declared.begin(), declared.end());
  std::sort(sorted.begin(), sorted.end(),
            [](const auto& a, const auto& b) { return before(a.name, b.name); });
  auto start = parent ? CustomProperties::inheritedFrom(parent) : context.registry.initial();
  Resolver resolver(parent.get(), start.get(), sorted, context);
  auto entries = resolver.run();
  usesFont = usesFont || resolver.usesFont();
  std::vector<CustomProperties::Entry> inherited;
  if (!context.registry.isEmpty()) {
    const auto isInherited = [&](const CustomProperties::Entry& e) {
      const PropertyRule* const rule = context.registry.find(e.name);
      return !rule || rule->inherits;
    };
    if (!std::all_of(entries.begin(), entries.end(), isInherited)) {
      std::copy_if(entries.begin(), entries.end(), std::back_inserter(inherited), isInherited);
      auto forChildren = inherited.empty() ? start : CustomProperties::extend(start, std::move(inherited));
      if (!forChildren) forChildren = std::make_shared<CustomProperties>();
      const auto all = std::const_pointer_cast<CustomProperties>(CustomProperties::extend(std::move(start), std::move(entries)));
      all->inheritable_ = std::move(forChildren);
      return all;
    }
  }
  return CustomProperties::extend(std::move(start), std::move(entries));
}

}  // namespace twb::css
