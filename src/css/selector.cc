#include "css/selector.h"

#include <algorithm>
#include <charconv>
#include <iterator>

#include "base/strings.h"

namespace twb::css {
namespace {

using dom::Element;

// These bound the recursion when matching: it goes at most once through each
// simple selector.
constexpr uint32_t kMaxComplexity = 1024;
constexpr int kMaxNesting = 16;

constexpr uint32_t kIdUnit = 1u << 20, kClassUnit = 1u << 10, kTypeUnit = 1;

uint32_t addSpecificity(uint32_t a, uint32_t b) {
  uint32_t out = 0;
  for (const uint32_t shift : {0u, 10u, 20u}) {
    out |= std::min((a >> shift & 1023) + (b >> shift & 1023), 1023u) << shift;
  }
  return out;
}

struct PseudoName {
  std::string_view name;
  SimpleKind kind;
};
constexpr PseudoName kPseudoClasses[] = {
    {"root", SimpleKind::Root},
    {"scope", SimpleKind::Scope},
    {"empty", SimpleKind::Empty},
    {"first-child", SimpleKind::FirstChild},
    {"last-child", SimpleKind::LastChild},
    {"only-child", SimpleKind::OnlyChild},
    {"first-of-type", SimpleKind::FirstOfType},
    {"last-of-type", SimpleKind::LastOfType},
    {"only-of-type", SimpleKind::OnlyOfType},
    {"link", SimpleKind::Link},
    {"any-link", SimpleKind::Link},
    {"-webkit-any-link", SimpleKind::Link},
    // Styles may not depend on the browsing history, which could leak it.
    {"visited", SimpleKind::Never},
    {"hover", SimpleKind::Hover},
    {"active", SimpleKind::Active},
    {"focus", SimpleKind::Focus},
    {"focus-visible", SimpleKind::Focus},
    {"focus-within", SimpleKind::FocusWithin},
    {"checked", SimpleKind::Checked},
    {"disabled", SimpleKind::Disabled},
    {"enabled", SimpleKind::Enabled},
    {"required", SimpleKind::Required},
    {"optional", SimpleKind::Optional},
    {"placeholder-shown", SimpleKind::PlaceholderShown},
    {"read-only", SimpleKind::ReadOnly},
    {"read-write", SimpleKind::ReadWrite},
    {"indeterminate", SimpleKind::Indeterminate},
    {"default", SimpleKind::Default},
    {"open", SimpleKind::Open},
    // No custom element is ever defined, but pages hide those that are not
    // until their script has run.
    {"defined", SimpleKind::Universal},
    // States that cannot occur yet.
    {"target", SimpleKind::Never},
    {"valid", SimpleKind::Never},
    {"invalid", SimpleKind::Never},
    {"user-valid", SimpleKind::Never},
    {"user-invalid", SimpleKind::Never},
    {"in-range", SimpleKind::Never},
    {"out-of-range", SimpleKind::Never},
    {"autofill", SimpleKind::Never},
    {"-webkit-autofill", SimpleKind::Never},
    {"fullscreen", SimpleKind::Never},
    {"modal", SimpleKind::Never},
    {"popover-open", SimpleKind::Never},
    {"playing", SimpleKind::Never},
    {"paused", SimpleKind::Never},
    {"host", SimpleKind::Never},
};

bool isKnownPseudoElement(std::string_view name) {
  constexpr std::string_view kNames[] = {
      "marker",      "selection", "placeholder", "backdrop",       "file-selector-button",
      "first-line",  "cue",       "first-letter", "target-text",   "spelling-error",
      "grammar-error", "details-content"};
  return std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames) ||
         name.starts_with("-webkit-");
}

// Attributes whose values are compared without regard to case on HTML
// elements, from the HTML standard's section on case-sensitivity of selectors.
bool hasCaselessValue(std::string_view name) {
  constexpr std::string_view kNames[] = {
      "accept",   "accept-charset", "align",     "alink",     "axis",     "bgcolor",
      "charset",  "checked",        "clear",     "codetype",  "color",    "compact",
      "declare",  "defer",          "dir",       "direction", "disabled", "enctype",
      "face",     "frame",          "hreflang",  "http-equiv", "lang",    "language",
      "link",     "media",          "method",    "multiple",  "nohref",   "noresize",
      "noshade",  "nowrap",         "readonly",  "rel",       "rev",      "rules",
      "scope",    "scrolling",      "selected",  "shape",     "target",   "text",
      "type",     "valign",         "valuetype", "vlink"};
  return std::binary_search(std::begin(kNames), std::end(kNames), name);
}

// ---- Parsing ----

bool parseNth(Tokens tokens, int32_t& a, int32_t& b) {
  // The tokenizer splits "2n-1" in many ways. Put it together again.
  std::string s;
  for (const Token& t : tokens) {
    switch (t.type) {
      case TokenType::Number:
      case TokenType::Dimension:
        if (!t.isInteger) return false;
        if (t.hasSign && t.number >= 0) s += '+';
        s += std::to_string(static_cast<int64_t>(std::clamp(t.number, -1e9, 1e9)));
        s += t.text;
        break;
      case TokenType::Ident: s += t.text; break;
      case TokenType::Whitespace: s += ' '; break;
      case TokenType::Delim: s += t.delim; break;
      default: return false;
    }
    if (s.size() > 64) return false;
  }
  s = toAsciiLower(s);
  std::string_view in = s;
  const auto skipSpace = [&] {
    while (!in.empty() && in[0] == ' ') in.remove_prefix(1);
  };
  const auto digits = [&](int32_t& out) {
    const auto r = std::from_chars(in.data(), in.data() + in.size(), out);
    if (in.empty() || !isAsciiDigit(in[0]) || r.ec != std::errc()) return false;
    in.remove_prefix(static_cast<size_t>(r.ptr - in.data()));
    return true;
  };
  while (!in.empty() && in.back() == ' ') in.remove_suffix(1);
  skipSpace();
  if (in == "even" || in == "odd") {
    a = 2;
    b = in == "odd";
    return true;
  }
  int32_t sign = 1;
  if (!in.empty() && (in[0] == '+' || in[0] == '-')) {
    sign = in[0] == '-' ? -1 : 1;
    in.remove_prefix(1);
  }
  int32_t n = 1;
  const bool hasNumber = digits(n);
  if (in.empty()) {
    a = 0;
    b = sign * n;
    return hasNumber;
  }
  if (in[0] != 'n') return false;
  in.remove_prefix(1);
  a = sign * n;
  b = 0;
  skipSpace();
  if (in.empty()) return true;
  if (in[0] != '+' && in[0] != '-') return false;
  sign = in[0] == '-' ? -1 : 1;
  in.remove_prefix(1);
  skipSpace();
  if (!digits(n)) return false;
  b = sign * n;
  return in.empty();
}

class SelectorParser {
 public:
  explicit SelectorParser(const std::shared_ptr<const SelectorList>& parent) : parent_(parent) {}

  enum class Mode { Rule, Inner, Relative };

  std::shared_ptr<const SelectorList> list(Tokens tokens, Mode mode, bool forgiving, int depth) {
    if (depth > kMaxNesting) return nullptr;
    auto out = std::make_shared<SelectorList>();
    for (const Tokens part : splitCommas(tokens)) {
      Selector s;
      if (complex(trimSpace(part), mode, depth, s)) {
        out->push_back(std::move(s));
      } else if (!forgiving) {
        return nullptr;
      }
    }
    return out;
  }

 private:
  static bool isCombinator(const Token& t, Combinator& out) {
    if (t.isDelim('>')) {
      out = Combinator::Child;
    } else if (t.isDelim('+')) {
      out = Combinator::NextSibling;
    } else if (t.isDelim('~')) {
      out = Combinator::SubsequentSibling;
    } else {
      return false;
    }
    return true;
  }

  // Adds the cost and specificity of a selector list used as an argument.
  static void include(const SelectorList& list, bool specificity, Selector& s) {
    uint32_t highest = 0;
    for (const Selector& inner : list) {
      highest = std::max(highest, inner.specificity);
      s.complexity += inner.complexity;
      s.usesHover = s.usesHover || inner.usesHover;
    }
    if (specificity) s.specificity = addSpecificity(s.specificity, highest);
  }

  SimpleSelector nesting(Selector& s) const {
    SimpleSelector simple;
    simple.kind = SimpleKind::Nesting;
    if (parent_) {
      simple.kind = SimpleKind::Is;
      simple.list = parent_;
      include(*parent_, true, s);
    }
    ++s.complexity;
    return simple;
  }

  bool complex(Tokens tokens, Mode mode, int depth, Selector& s) {
    if (tokens.empty()) return false;
    std::vector<Compound>& compounds = s.compounds;  // left to right for now
    Combinator combinator = Combinator::None;
    size_t i = 0;
    const auto skipSpace = [&] {
      const size_t start = i;
      while (i < tokens.size() && tokens[i].is(TokenType::Whitespace)) ++i;
      return i > start;
    };
    const bool nested = mode == Mode::Rule && parent_;
    if (nested || mode == Mode::Relative) {
      const bool leading = isCombinator(tokens[0], combinator);
      const bool explicitNesting =
          std::any_of(tokens.begin(), tokens.end(), [](const Token& t) { return t.isDelim('&'); });
      if (leading) {
        ++i;
        skipSpace();
      } else {
        combinator = Combinator::Descendant;
      }
      if (leading || mode == Mode::Relative || !explicitNesting) {
        Compound first;
        if (mode == Mode::Relative) {
          first.simples.emplace_back().kind = SimpleKind::Anchor;
        } else {
          first.simples.push_back(nesting(s));
        }
        compounds.push_back(std::move(first));
      } else {
        combinator = Combinator::None;
      }
    }
    while (true) {
      Compound c;
      c.combinator = combinator;
      if (s.pseudo != PseudoTarget::None || !compound(tokens, i, mode, depth, s, c)) return false;
      compounds.push_back(std::move(c));
      if (s.complexity > kMaxComplexity) return false;
      const bool space = skipSpace();
      if (i >= tokens.size()) break;
      if (isCombinator(tokens[i], combinator)) {
        ++i;
        skipSpace();
      } else if (space) {
        combinator = Combinator::Descendant;
      } else {
        return false;
      }
    }
    std::reverse(compounds.begin(), compounds.end());
    return true;
  }

  bool compound(Tokens tokens, size_t& i, Mode mode, int depth, Selector& s, Compound& out) {
    const size_t start = i;
    bool onlyNesting = true;
    while (i < tokens.size()) {
      const Token& t = tokens[i];
      SimpleSelector simple;
      if (t.is(TokenType::Ident) || t.isDelim('*') || t.isDelim('|')) {
        if (!onlyNesting || !typeSelector(tokens, i, s, simple)) return false;
        out.simples.push_back(std::move(simple));
        onlyNesting = false;
        continue;
      }
      if (t.isDelim('&')) {
        ++i;
        out.simples.push_back(nesting(s));
        continue;
      }
      onlyNesting = false;
      if (t.is(TokenType::Hash)) {
        if (!t.isId) return false;
        simple.kind = SimpleKind::Id;
        simple.name = Atom(t.text);
        s.specificity = addSpecificity(s.specificity, kIdUnit);
        ++i;
      } else if (t.isDelim('.')) {
        if (i + 1 >= tokens.size() || !tokens[i + 1].is(TokenType::Ident)) return false;
        simple.kind = SimpleKind::Class;
        simple.name = Atom(tokens[i + 1].text);
        s.specificity = addSpecificity(s.specificity, kClassUnit);
        i += 2;
      } else if (t.is(TokenType::OpenSquare)) {
        if (!attribute(blockContents(tokens, i), simple)) return false;
        s.specificity = addSpecificity(s.specificity, kClassUnit);
        i += t.skip;
      } else if (t.is(TokenType::Colon)) {
        if (!pseudo(tokens, i, mode, depth, s, simple)) return false;
      } else {
        break;
      }
      ++s.complexity;
      out.simples.push_back(std::move(simple));
    }
    return i > start;
  }

  // At a name, "*" or "|". Only the prefix that means any namespace is known.
  static bool typeSelector(Tokens tokens, size_t& i, Selector& s, SimpleSelector& out) {
    const auto isBar = [&](size_t at) { return at < tokens.size() && tokens[at].isDelim('|'); };
    if (isBar(i)) return false;
    if (isBar(i + 1)) {
      if (!tokens[i].isDelim('*')) return false;
      i += 2;
    }
    if (i >= tokens.size()) return false;
    if (tokens[i].is(TokenType::Ident)) {
      out.kind = SimpleKind::Type;
      out.name = Atom(tokens[i].text);
      out.lowerName = foldCase(out.name);
      s.specificity = addSpecificity(s.specificity, kTypeUnit);
    } else if (!tokens[i].isDelim('*')) {
      return false;
    }
    ++s.complexity;
    ++i;
    return true;
  }

  static bool attribute(Tokens tokens, SimpleSelector& out) {
    tokens = trimSpace(tokens);
    out.kind = SimpleKind::Attribute;
    if (tokens.size() > 2 && tokens[0].isDelim('*') && tokens[1].isDelim('|')) {
      tokens = tokens.subspan(2);
    }
    if (tokens.empty() || !tokens[0].is(TokenType::Ident)) return false;
    out.name = Atom(tokens[0].text);
    out.lowerName = foldCase(out.name);
    out.ignoreHtmlCase = hasCaselessValue(out.lowerName.str());
    tokens = trimSpace(tokens.subspan(1));
    if (tokens.empty()) return true;
    if (!tokens[0].is(TokenType::Delim)) return false;
    out.match = AttributeMatch::Equals;
    if (!tokens[0].isDelim('=')) {
      switch (tokens[0].delim) {
        case '~': out.match = AttributeMatch::Includes; break;
        case '|': out.match = AttributeMatch::Dash; break;
        case '^': out.match = AttributeMatch::Prefix; break;
        case '$': out.match = AttributeMatch::Suffix; break;
        case '*': out.match = AttributeMatch::Substring; break;
        default: return false;
      }
      tokens = tokens.subspan(1);
      if (tokens.empty() || !tokens[0].isDelim('=')) return false;
    }
    tokens = trimSpace(tokens.subspan(1));
    if (tokens.empty() || !(tokens[0].is(TokenType::Ident) || tokens[0].is(TokenType::String))) {
      return false;
    }
    out.value = tokens[0].text;
    tokens = trimSpace(tokens.subspan(1));
    if (tokens.empty()) return true;
    if (tokens.size() != 1) return false;
    if (isIdent(tokens[0], "i")) {
      out.ignoreCase = true;
    } else if (isIdent(tokens[0], "s")) {
      out.ignoreHtmlCase = false;
    } else {
      return false;
    }
    return true;
  }

  // At the colon.
  bool pseudo(Tokens tokens, size_t& i, Mode mode, int depth, Selector& s, SimpleSelector& out) {
    ++i;
    bool element = i < tokens.size() && tokens[i].is(TokenType::Colon);
    if (element) ++i;
    if (i >= tokens.size()) return false;
    const Token& t = tokens[i];
    const bool function = t.is(TokenType::Function);
    if (!function && !t.is(TokenType::Ident)) return false;
    const std::string name = toAsciiLower(t.text);
    const Tokens arguments = function ? blockContents(tokens, i) : Tokens();
    i += t.skip;
    // Four pseudo-elements predate the second colon.
    if (!element && !function) {
      element = name == "before" || name == "after" || name == "first-line" ||
                name == "first-letter";
    }
    if (element) {
      if (mode != Mode::Rule || s.pseudo != PseudoTarget::None) return false;
      if (function) {
        if (name != "slotted" && name != "part" && name != "highlight" && name != "cue") {
          return false;
        }
        s.pseudo = PseudoTarget::Unknown;
      } else if (name == "before") {
        s.pseudo = PseudoTarget::Before;
      } else if (name == "after") {
        s.pseudo = PseudoTarget::After;
      } else if (isKnownPseudoElement(name)) {
        s.pseudo = PseudoTarget::Unknown;
      } else {
        return false;
      }
      s.specificity = addSpecificity(s.specificity, kTypeUnit);
      return true;  // `out` matches anything
    }
    // States of the pseudo-element itself are not tracked.
    if (s.pseudo != PseudoTarget::None) s.pseudo = PseudoTarget::Unknown;
    if (!function) {
      const auto it = std::find_if(std::begin(kPseudoClasses), std::end(kPseudoClasses),
                                   [&](const PseudoName& p) { return p.name == name; });
      if (it == std::end(kPseudoClasses)) return false;
      out.kind = it->kind;
      if (out.kind == SimpleKind::Hover) s.usesHover = true;
      s.specificity = addSpecificity(s.specificity, kClassUnit);
      return true;
    }
    return functional(name, arguments, mode, depth, s, out);
  }

  bool functional(const std::string& name, Tokens arguments, Mode mode, int depth, Selector& s,
                  SimpleSelector& out) {
    const bool where = name == "where";
    if (where || name == "is" || name == "matches" || name == "-webkit-any" ||
        name == "-moz-any" || name == "not" || name == "has") {
      const bool has = name == "has";
      out.kind = has ? SimpleKind::Has : name == "not" ? SimpleKind::Not : SimpleKind::Is;
      // :has() must not occur in itself at any depth.
      if (has && mode == Mode::Relative) return false;
      if (mode == Mode::Relative) {
        for (const Token& t : arguments) {
          if (isFunction(t, "has")) return false;
        }
      }
      out.list = list(arguments, has ? Mode::Relative : Mode::Inner,
                      out.kind == SimpleKind::Is, depth + 1);
      if (!out.list) return false;
      include(*out.list, !where, s);
      return true;
    }
    if (name == "nth-child" || name == "nth-last-child" || name == "nth-of-type" ||
        name == "nth-last-of-type") {
      out.kind = name == "nth-child"        ? SimpleKind::NthChild
                 : name == "nth-last-child" ? SimpleKind::NthLastChild
                 : name == "nth-of-type"    ? SimpleKind::NthOfType
                                            : SimpleKind::NthLastOfType;
      const auto of = std::find_if(arguments.begin(), arguments.end(),
                                   [](const Token& t) { return isIdent(t, "of"); });
      const auto length = static_cast<size_t>(of - arguments.begin());
      if (!parseNth(arguments.first(length), out.a, out.b)) return false;
      s.specificity = addSpecificity(s.specificity, kClassUnit);
      if (of != arguments.end()) {
        if (out.kind != SimpleKind::NthChild && out.kind != SimpleKind::NthLastChild) return false;
        out.list = list(arguments.subspan(length + 1), Mode::Inner, false, depth + 1);
        if (!out.list) return false;
        include(*out.list, true, s);
      }
      return true;
    }
    if (name == "lang") {
      out.kind = SimpleKind::Lang;
      for (const Tokens part : splitCommas(arguments)) {
        const Tokens p = trimSpace(part);
        if (p.size() != 1 || !(p[0].is(TokenType::Ident) || p[0].is(TokenType::String))) {
          return false;
        }
        if (!out.value.empty()) out.value += ',';
        out.value += p[0].text;
      }
      s.specificity = addSpecificity(s.specificity, kClassUnit);
      return true;
    }
    if (name == "dir") {
      const Tokens p = trimSpace(arguments);
      if (p.size() != 1 || !p[0].is(TokenType::Ident)) return false;
      out.kind = isIdent(p[0], "ltr")   ? SimpleKind::DirLtr
                 : isIdent(p[0], "rtl") ? SimpleKind::DirRtl
                                        : SimpleKind::Never;
      s.specificity = addSpecificity(s.specificity, kClassUnit);
      return true;
    }
    if (name == "host" || name == "host-context") {
      out.kind = SimpleKind::Never;
      s.specificity = addSpecificity(s.specificity, kClassUnit);
      return true;
    }
    return false;
  }

  const std::shared_ptr<const SelectorList>& parent_;
};

// ---- Matching ----

bool matchesAttribute(const std::string& value, const SimpleSelector& s, bool ignoreCase) {
  const std::string_view v = value, want = s.value;
  const auto equal = [&](std::string_view a, std::string_view b) {
    return ignoreCase ? equalsIgnoreAsciiCase(a, b) : a == b;
  };
  switch (s.match) {
    case AttributeMatch::Exists: return true;
    case AttributeMatch::Equals: return equal(v, want);
    case AttributeMatch::Includes:
      if (want.empty()) return false;
      for (size_t i = 0; i < v.size();) {
        while (i < v.size() && dom::isHtmlSpace(v[i])) ++i;
        size_t end = i;
        while (end < v.size() && !dom::isHtmlSpace(v[end])) ++end;
        if (equal(v.substr(i, end - i), want)) return true;
        i = end;
      }
      return false;
    case AttributeMatch::Dash:
      return equal(v.substr(0, want.size()), want) &&
             (v.size() == want.size() || (v.size() > want.size() && v[want.size()] == '-'));
    case AttributeMatch::Prefix: return !want.empty() && equal(v.substr(0, want.size()), want);
    case AttributeMatch::Suffix:
      return !want.empty() && v.size() >= want.size() &&
             equal(v.substr(v.size() - want.size()), want);
    case AttributeMatch::Substring: {
      if (want.empty()) return false;
      if (!ignoreCase) return v.find(want) != std::string_view::npos;
      return std::search(v.begin(), v.end(), want.begin(), want.end(), [](char a, char b) {
               return asciiLower(a) == asciiLower(b);
             }) != v.end();
    }
  }
  return false;
}

bool sameType(const Element& a, const Element& b) {
  return a.name() == b.name() && a.ns() == b.ns();
}

bool isLink(const Element& e) {
  if (e.ns() == dom::Namespace::Html) {
    return (e.name() == "a" || e.name() == "area") && e.hasAttribute("href");
  }
  return e.ns() == dom::Namespace::Svg && e.name() == "a" &&
         (e.hasAttribute("href") || e.hasAttribute("xlink:href"));
}

bool isInputOf(const Element& e, std::initializer_list<std::string_view> types) {
  if (!e.isHtml("input")) return false;
  const std::string* type = e.attribute("type");
  return std::any_of(types.begin(), types.end(), [&](std::string_view t) {
    return type ? equalsIgnoreAsciiCase(*type, t) : t.empty();
  });
}

bool isTextInput(const Element& e) {
  return e.isHtml("input") &&
         !isInputOf(e, {"hidden", "checkbox", "radio", "button", "submit", "reset", "image", "file",
                        "color", "range"});
}

bool canBeDisabled(const Element& e) {
  for (const std::string_view n :
       {"input", "button", "select", "textarea", "option", "optgroup", "fieldset"}) {
    if (e.isHtml(n)) return true;
  }
  return false;
}

bool isDisabled(const Element& e) {
  if (!canBeDisabled(e)) return false;
  if (e.hasAttribute("disabled")) return true;
  if (e.isHtml("option")) {
    const Element* p = e.parentElement();
    return p && p->isHtml("optgroup") && p->hasAttribute("disabled");
  }
  if (e.isHtml("optgroup")) return false;
  // Controls in the first <legend> of a disabled <fieldset> stay enabled.
  const Element* child = &e;
  for (const Element* p = e.parentElement(); p; child = p, p = p->parentElement()) {
    if (!p->isHtml("fieldset") || !p->hasAttribute("disabled")) continue;
    const Element* legend = p->firstElementChild();
    while (legend && !legend->isHtml("legend")) legend = legend->nextElement();
    if (legend != child) return true;
  }
  return false;
}

bool isReadWrite(const Element& e) {
  if (isTextInput(e) || e.isHtml("textarea")) {
    return !e.hasAttribute("readonly") && !isDisabled(e);
  }
  for (const Element* p = &e; p; p = p->parentElement()) {
    if (const std::string* v = p->attribute("contenteditable")) {
      return !equalsIgnoreAsciiCase(*v, "false");
    }
  }
  return false;
}

bool isChecked(const Element& e) {
  return (isInputOf(e, {"checkbox", "radio"}) && e.hasAttribute("checked")) ||
         (e.isHtml("option") && e.hasAttribute("selected"));
}

bool matchesLanguage(const Element& e, std::string_view ranges) {
  const std::string* language = nullptr;
  for (const Element* p = &e; p && !language; p = p->parentElement()) {
    language = p->attribute("lang");
    if (!language) language = p->attribute("xml:lang");
  }
  if (!language || language->empty()) return false;
  while (true) {
    const size_t comma = ranges.find(',');
    const std::string_view range = ranges.substr(0, comma);
    const std::string_view l = *language;
    if (range == "*" ||
        (!range.empty() && equalsIgnoreAsciiCase(l.substr(0, range.size()), range) &&
         (l.size() == range.size() || l[range.size()] == '-'))) {
      return true;
    }
    if (comma == std::string_view::npos) return false;
    ranges.remove_prefix(comma + 1);
  }
}

bool isEmpty(const Element& e) {
  for (const dom::Node* n = e.firstChild(); n; n = n->nextSibling()) {
    if (n->type() == dom::NodeType::Element) return false;
    if (const dom::Text* t = dom::asText(n); t && !t->data.empty()) return false;
  }
  return true;
}

class Matcher {
 public:
  explicit Matcher(const MatchContext& c) : c_(c) {}

  bool matchesSelector(const Selector& s, const Element& e) const {
    return match(s, 0, e) == Result::Match;
  }

 private:
  // Why a match failed, which tells the callers what is pointless to try. It
  // makes the search linear for common selectors.
  enum class Result { Match, Fails, FailsForSiblings, FailsForAncestors };

  Result match(const Selector& s, size_t i, const Element& e) const {
    const Compound& compound = s.compounds[i];
    for (const SimpleSelector& simple : compound.simples) {
      if (!matchSimple(simple, e)) return Result::Fails;
    }
    if (i + 1 == s.compounds.size()) return Result::Match;
    switch (compound.combinator) {
      case Combinator::Child: {
        const Element* p = e.parentElement();
        return p ? match(s, i + 1, *p) : Result::FailsForAncestors;
      }
      case Combinator::NextSibling: {
        const Element* p = e.previousElement();
        return p ? match(s, i + 1, *p) : Result::FailsForSiblings;
      }
      case Combinator::SubsequentSibling:
        for (const Element* p = e.previousElement(); p; p = p->previousElement()) {
          if (const Result r = match(s, i + 1, *p); r != Result::Fails) return r;
        }
        return Result::FailsForSiblings;
      default:
        for (const Element* p = e.parentElement(); p; p = p->parentElement()) {
          const Result r = match(s, i + 1, *p);
          if (r == Result::Match || r == Result::FailsForAncestors) return r;
        }
        return Result::FailsForAncestors;
    }
  }

  bool matchList(const SelectorList& list, const Element& e) const {
    return std::any_of(list.begin(), list.end(), [&](const Selector& s) {
      return s.pseudo == PseudoTarget::None && matchesSelector(s, e);
    });
  }

  bool sameName(const Atom& a, const Atom& b) const {
    return a == b || (c_.quirks && equalsIgnoreAsciiCase(a.str(), b.str()));
  }

  bool matchNth(const SimpleSelector& s, const Element& e, bool ofType, bool fromEnd) const {
    if (s.list && !matchList(*s.list, e)) return false;
    int64_t index = 1;
    for (const Element* p = fromEnd ? e.nextElement() : e.previousElement(); p;
         p = fromEnd ? p->nextElement() : p->previousElement()) {
      if ((!ofType || sameType(*p, e)) && (!s.list || matchList(*s.list, *p))) ++index;
      if (s.a == 0 && index > s.b) return false;
    }
    const int64_t difference = index - s.b;
    if (s.a == 0) return difference == 0;
    return difference % s.a == 0 && difference / s.a >= 0;
  }

  static bool isFirst(const Element& e, bool ofType) {
    const Element* p = e.previousElement();
    while (ofType && p && !sameType(*p, e)) p = p->previousElement();
    return !p;
  }
  static bool isLast(const Element& e, bool ofType) {
    const Element* p = e.nextElement();
    while (ofType && p && !sameType(*p, e)) p = p->nextElement();
    return !p;
  }

  bool matchHas(const Selector& s, const Element& e) const {
    MatchContext context = c_;
    context.anchor = &e;
    const Matcher inner(context);
    // The compound next to the anchor tells where to look.
    const Combinator first = s.compounds[s.compounds.size() - 2].combinator;
    const auto searchTree = [&](const Element& root, bool includeRoot) {
      if (includeRoot && inner.matchesSelector(s, root)) return true;
      for (const dom::Node* n = root.firstChild(); n; n = n->next(&root)) {
        if (const Element* d = dom::asElement(n); d && inner.matchesSelector(s, *d)) return true;
      }
      return false;
    };
    if (first == Combinator::Descendant) return searchTree(e, false);
    if (first == Combinator::Child) {
      if (s.compounds.size() > 2) return searchTree(e, false);
      for (const Element* d = e.firstElementChild(); d; d = d->nextElement()) {
        if (inner.matchesSelector(s, *d)) return true;
      }
      return false;
    }
    for (const Element* d = e.nextElement(); d; d = d->nextElement()) {
      if (s.compounds.size() > 2 ? searchTree(*d, true) : inner.matchesSelector(s, *d)) return true;
      if (first == Combinator::NextSibling && s.compounds.size() == 2) return false;
    }
    return false;
  }

  bool matchSimple(const SimpleSelector& s, const Element& e) const {
    const bool html = e.ns() == dom::Namespace::Html;
    switch (s.kind) {
      case SimpleKind::Universal: return true;
      case SimpleKind::Type: return e.name() == (html ? s.lowerName : s.name);
      case SimpleKind::Id: return !e.id().empty() && sameName(e.id(), s.name);
      case SimpleKind::Class:
        for (const Atom& c : e.classes()) {
          if (sameName(c, s.name)) return true;
        }
        return false;
      case SimpleKind::Attribute: {
        const Atom& name = html ? s.lowerName : s.name;
        for (const dom::Attribute& a : e.attributes()) {
          if (a.name == name) {
            return matchesAttribute(a.value, s, s.ignoreCase || (html && s.ignoreHtmlCase));
          }
        }
        return false;
      }
      case SimpleKind::Anchor: return &e == c_.anchor;
      case SimpleKind::Never: return false;
      case SimpleKind::Nesting:
      case SimpleKind::Scope:
      case SimpleKind::Root: return &e == c_.root;
      case SimpleKind::Empty: return isEmpty(e);
      case SimpleKind::FirstChild: return isFirst(e, false);
      case SimpleKind::LastChild: return isLast(e, false);
      case SimpleKind::OnlyChild: return isFirst(e, false) && isLast(e, false);
      case SimpleKind::FirstOfType: return isFirst(e, true);
      case SimpleKind::LastOfType: return isLast(e, true);
      case SimpleKind::OnlyOfType: return isFirst(e, true) && isLast(e, true);
      case SimpleKind::NthChild: return matchNth(s, e, false, false);
      case SimpleKind::NthLastChild: return matchNth(s, e, false, true);
      case SimpleKind::NthOfType: return matchNth(s, e, true, false);
      case SimpleKind::NthLastOfType: return matchNth(s, e, true, true);
      case SimpleKind::Link: return isLink(e);
      case SimpleKind::Hover: return c_.interaction.hover && e.contains(*c_.interaction.hover);
      case SimpleKind::Active: return c_.interaction.active && e.contains(*c_.interaction.active);
      case SimpleKind::Focus: return &e == c_.interaction.focus;
      case SimpleKind::FocusWithin:
        return c_.interaction.focus && e.contains(*c_.interaction.focus);
      case SimpleKind::Checked:
      case SimpleKind::Default: return isChecked(e);
      case SimpleKind::Disabled: return isDisabled(e);
      case SimpleKind::Enabled: return canBeDisabled(e) && !isDisabled(e);
      case SimpleKind::Required:
      case SimpleKind::Optional:
        return (e.isHtml("input") || e.isHtml("select") || e.isHtml("textarea")) &&
               e.hasAttribute("required") == (s.kind == SimpleKind::Required);
      case SimpleKind::PlaceholderShown: {
        if (!e.hasAttribute("placeholder")) return false;
        if (e.isHtml("textarea")) return isEmpty(e);
        const std::string* value = e.attribute("value");
        return isTextInput(e) && (!value || value->empty());
      }
      case SimpleKind::ReadOnly: return !isReadWrite(e);
      case SimpleKind::ReadWrite: return isReadWrite(e);
      case SimpleKind::Indeterminate: return e.isHtml("progress") && !e.hasAttribute("value");
      case SimpleKind::Open:
        return (e.isHtml("details") || e.isHtml("dialog")) && e.hasAttribute("open");
      case SimpleKind::Lang: return matchesLanguage(e, s.value);
      case SimpleKind::DirLtr: return directionality(e) == Direction::Ltr;
      case SimpleKind::DirRtl: return directionality(e) == Direction::Rtl;
      case SimpleKind::Is: return matchList(*s.list, e);
      case SimpleKind::Not: return !matchList(*s.list, e);
      case SimpleKind::Has:
        return std::any_of(s.list->begin(), s.list->end(),
                           [&](const Selector& r) { return matchHas(r, e); });
    }
    return false;
  }

  const MatchContext& c_;
};

// The direction of the first strongly directional character, if any.
std::optional<Direction> firstStrong(std::string_view s) {
  for (size_t i = 0; i < s.size();) {
    const auto lead = static_cast<unsigned char>(s[i]);
    const size_t length = lead < 0xc0 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (lead < 0x80) {
      const char l = asciiLower(s[i]);
      if (l >= 'a' && l <= 'z') return Direction::Ltr;
    } else if (lead >= 0xc0 && i + length <= s.size()) {
      uint32_t c = lead & (0xff >> (length + 1));
      for (size_t k = 1; k < length; ++k)
        c = c << 6 | (static_cast<unsigned char>(s[i + k]) & 0x3f);
      // Approximate: whole blocks rather than the bidi class of each character.
      if ((c >= 0x590 && c < 0x900) || (c >= 0xfb1d && c < 0xfe00) ||
          (c >= 0xfe70 && c < 0xff00) || (c >= 0x10800 && c < 0x11000) ||
          (c >= 0x1e800 && c < 0x1f000)) {
        return Direction::Rtl;
      }
      const bool neutral = c < 0xc0 || c == 0xd7 || c == 0xf7 || (c >= 0x2000 && c < 0x2c00) ||
                           (c >= 0x3000 && c < 0x3005) || c >= 0x1f000;
      if (!neutral) return Direction::Ltr;
    }
    i += length;
  }
  return std::nullopt;
}

}  // namespace

std::shared_ptr<const SelectorList> parseSelectorList(
    Tokens tokens, const std::shared_ptr<const SelectorList>& parent) {
  return SelectorParser(parent).list(tokens, SelectorParser::Mode::Rule, false, 0);
}

bool matches(const Selector& selector, const Element& element, const MatchContext& context) {
  return Matcher(context).matchesSelector(selector, element);
}

Direction directionality(const Element& element) {
  for (const Element* e = &element; e; e = e->parentElement()) {
    const std::string* dir = e->ns() == dom::Namespace::Html ? e->attribute("dir") : nullptr;
    if (dir && equalsIgnoreAsciiCase(*dir, "ltr")) return Direction::Ltr;
    if (dir && equalsIgnoreAsciiCase(*dir, "rtl")) return Direction::Rtl;
    if (!(dir && equalsIgnoreAsciiCase(*dir, "auto")) && !e->isHtml("bdi")) continue;
    int budget = 1000;  // nodes; the text matters only at the start
    for (const dom::Node* n = e->firstChild(); n && budget-- > 0;) {
      const Element* child = dom::asElement(n);
      const bool skip = child && (child->hasAttribute("dir") || child->isHtml("bdi") ||
                                  child->isHtml("script") || child->isHtml("style"));
      if (const dom::Text* t = dom::asText(n)) {
        if (const auto d = firstStrong(t->data)) return *d;
      }
      n = skip ? n->nextSkippingChildren(e) : n->next(e);
    }
    return Direction::Ltr;
  }
  return Direction::Ltr;
}

Atom foldCase(const Atom& name) {
  const std::string& s = name.str();
  if (std::none_of(s.begin(), s.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) return name;
  return Atom(toAsciiLower(s));
}

void AncestorFilter::build(const Element& element, bool quirks) {
  int depth = 0;
  for (const Element* e = element.parentElement(); e; e = e->parentElement()) {
    // A very deep tree would make this slower than what it saves.
    if (++depth > 64) {
      all_ = true;
      return;
    }
    add(hashType(e->ns() == dom::Namespace::Html ? e->name() : foldCase(e->name())));
    if (!e->id().empty()) add(hashId(quirks ? foldCase(e->id()) : e->id()));
    for (const Atom& c : e->classes()) add(hashClass(quirks ? foldCase(c) : c));
  }
}

std::array<uint32_t, 4> requiredAncestors(const Selector& selector, bool quirks) {
  std::array<uint32_t, 4> out{};
  size_t n = 0;
  for (size_t i = 1; i < selector.compounds.size() && n < out.size(); ++i) {
    const Combinator c = selector.compounds[i - 1].combinator;
    if (c != Combinator::Descendant && c != Combinator::Child) continue;
    for (const SimpleSelector& s : selector.compounds[i].simples) {
      if (n == out.size()) break;
      switch (s.kind) {
        case SimpleKind::Type: out[n++] = AncestorFilter::hashType(s.lowerName); break;
        case SimpleKind::Id:
          out[n++] = AncestorFilter::hashId(quirks ? foldCase(s.name) : s.name);
          break;
        case SimpleKind::Class:
          out[n++] = AncestorFilter::hashClass(quirks ? foldCase(s.name) : s.name);
          break;
        default: break;
      }
    }
  }
  return out;
}

}  // namespace twb::css
