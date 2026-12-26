// What text looks like: bold, colours, links and so on.

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/editor.h"
#include "css/font_face.h"
#include "css/serialize.h"

namespace twb::bindings {

using css::Prop;
using dom::asElement;
using dom::asText;
using dom::lengthOf;

namespace {

constexpr int kMaxDepth = 200;

// Those that restoring a look goes through.
constexpr Look kRecorded[] = {Look::Subscript, Look::Bold, Look::FontName, Look::FontSize, Look::ForeColor,
                              Look::HiliteColor, Look::Italic, Look::Strikethrough, Look::Underline};
constexpr Look kToggles[] = {Look::Bold, Look::Italic, Look::Strikethrough, Look::Subscript, Look::Superscript, Look::Underline};
constexpr Look kValued[] = {Look::FontName, Look::FontSize, Look::ForeColor, Look::HiliteColor};

struct Property {
  Prop prop;
  const char* name;  // null if there is none for this
};
Property propertyOf(Look k) {
  switch (k) {
    case Look::BackColor:
    case Look::HiliteColor: return {Prop::BackgroundColor, "background-color"};
    case Look::Bold: return {Prop::FontWeight, "font-weight"};
    case Look::FontName: return {Prop::FontFamily, "font-family"};
    case Look::FontSize: return {Prop::FontSize, "font-size"};
    case Look::ForeColor: return {Prop::Color, "color"};
    case Look::Italic: return {Prop::FontStyle, "font-style"};
    default: return {Prop::Color, nullptr};
  }
}
bool isColor(Look k) { return k == Look::BackColor || k == Look::ForeColor || k == Look::HiliteColor; }

bool isOn(Look k, const Editor::Value& v) {
  if (!v) return false;
  switch (k) {
    case Look::Bold: return *v == "bold" || *v == "600" || *v == "700" || *v == "800" || *v == "900";
    case Look::Italic: return *v == "italic" || *v == "oblique";
    case Look::Strikethrough: return *v == "line-through";
    case Look::Subscript: return *v == "subscript";
    case Look::Superscript: return *v == "superscript";
    case Look::Underline: return *v == "underline";
    default: return false;
  }
}

std::optional<gfx::Color> colorOf(const std::string& s) {
  if (equalsIgnoreAsciiCase(s, "currentcolor")) return std::nullopt;
  const auto style = css::parseOnto(Prop::Color, s, css::initialStyle());
  return style ? std::optional(style->color) : std::nullopt;
}

// "#rrggbb" if nothing shines through.
std::string simpleColor(const std::string& s) {
  const auto c = colorOf(s);
  if (!c || c->a != 255) return "";
  char out[8];
  std::snprintf(out, sizeof out, "#%02x%02x%02x", static_cast<unsigned>(c->r), static_cast<unsigned>(c->g), static_cast<unsigned>(c->b));
  return out;
}

// ---- The sizes 1 to 7 of <font> ----

constexpr std::string_view kSizes[] = {"x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large"};
constexpr int kPixels[] = {10, 13, 16, 18, 24, 32, 48};

int sizeByName(std::string_view s) {  // or 0
  const auto it = std::find(std::begin(kSizes), std::end(kSizes), s);
  return it == std::end(kSizes) ? 0 : static_cast<int>(it - std::begin(kSizes)) + 1;
}

// "3", "+1", "-2.5"
std::string sizeName(std::string_view s) {
  while (!s.empty() && dom::isHtmlSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && dom::isHtmlSpace(s.back())) s.remove_suffix(1);
  const char sign = !s.empty() && (s[0] == '+' || s[0] == '-') ? s[0] : 0;
  if (sign) s.remove_prefix(1);
  size_t i = 0;
  int n = 0;
  const auto digits = [&] {
    const size_t from = i;
    for (; i < s.size() && isAsciiDigit(s[i]); ++i) {
    }
    return i > from;
  };
  if (!digits()) return "";
  for (size_t at = 0; at < i; ++at) n = std::min(100, n * 10 + s[at] - '0');
  if (i < s.size() && s[i] == '.' && (++i, !digits())) return "";
  if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
    ++i;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    if (!digits()) return "";
  }
  if (i != s.size()) return "";
  if (sign == '+') n += 3;
  if (sign == '-') n = 3 - n;
  return std::string(kSizes[std::clamp(n, 1, 7) - 1]);
}

// The nearest of them to any size; empty if it is none.
std::string legacySize(const std::string& size) {
  if (const std::string name = sizeName(size); !name.empty()) return std::to_string(sizeByName(name));
  if (size == "xxx-large") return "7";
  const auto style = css::parseOnto(Prop::FontSize, size, css::initialStyle());
  if (!style) return "";
  const int px = static_cast<int>(style->fontSize);
  for (int i = 0; i < 6; ++i) {
    if (px < (kPixels[i] + kPixels[i + 1]) / 2.0) return std::to_string(i + 1);
  }
  return "7";
}

bool isPixelsOf(const std::string& pixels, const std::string& name) {
  const int i = sizeByName(name);
  return i && pixels == std::to_string(kPixels[i - 1]) + "px";
}

// With nothing but what is there for the look.
bool isModifiable(const dom::Node* n) {
  if (!isOne(n, {"a", "b", "em", "font", "i", "s", "span", "strike", "strong", "sub", "sup", "u"})) return false;
  const dom::Element& e = *asElement(n);
  for (const dom::Attribute& a : e.attributes()) {
    if (a.name == "style" || (e.isHtml("a") && a.name == "href")) continue;
    if (e.isHtml("font") && (a.name == "color" || a.name == "face" || a.name == "size")) continue;
    return false;
  }
  return true;
}

// ... and only one such thing.
bool isSimple(const dom::Node* n) {
  if (!isModifiable(n)) return false;
  const dom::Element& e = *asElement(n);
  if (e.attributes().empty()) return true;
  if (e.attributes().size() > 1) return false;
  if (!e.hasAttribute("style")) return true;
  const auto names = styleNames(e);
  if (names.empty()) return true;
  const bool isDecoration = std::all_of(names.begin(), names.end(), [](const std::string& s) { return s.starts_with("text-decoration"); });
  if (isDecoration) {
    if (!isOne(n, {"a", "font", "s", "span", "strike", "u"})) return false;
    const std::string v = styleText(e, "text-decoration");
    return v == "line-through" || v == "underline" || v == "overline" || v == "none";
  }
  if (names.size() != 1) return false;
  if (isOne(n, {"b", "strong"})) return names[0] == "font-weight";
  if (isOne(n, {"i", "em"})) return names[0] == "font-style";
  return isOne(n, {"a", "font", "span"});
}

}  // namespace

// ---- What is selected ----

bool Editor::isInSelection(Node* n, int depth) {
  if (!n || range_->isCollapsed() || depth > kMaxDepth) return false;
  if (const auto it = known_.find(n); it != known_.end()) return it->second;
  const Position a = start(), b = end();
  const auto isIn = [&] {
    if (!n->parent()) return false;
    if (dom::compare({n, 0}, a) > 0 && dom::compare(endOf(*n), b) < 0) return true;
    if (asText(n)) return (n == a.node && lengthOf(*n) != a.offset) || (n == b.node && b.offset != 0);
    if (!n->firstChild()) return false;
    if (asText(a.node) && n->contains(*a.node) && a.offset != 0) return false;
    if (asText(b.node) && n->contains(*b.node) && b.offset != lengthOf(*b.node)) return false;
    for (Node* c = n->firstChild(); c; c = c->nextSibling()) {
      if (!isInSelection(c, depth + 1)) return false;
    }
    return true;
  };
  return known_[n] = isIn();
}

Editor::Nodes Editor::selected(const Test& is) {
  Nodes out;
  if (range_->isCollapsed()) return out;
  known_.clear();
  Node* n = start().node;
  while (isInSelection(n->parent())) n = n->parent();
  for (Node* const stop = end().node->nextSkippingChildren(nullptr); n && n != stop; n = n->next(nullptr)) {
    if (isInSelection(n)) out.push_back(n);
  }
  known_.clear();
  std::erase_if(out, [&](Node* one) { return !is(one); });
  return out;
}

bool Editor::isFormattable(Node* n) { return dom::isInEditing(n) && (asText(n) || isOne(n, {"img", "br"})) && isVisible(n); }
Editor::Nodes Editor::formattable() {
  return selected([this](Node* n) { return isFormattable(n); });
}

// ---- Values ----

bool Editor::areEqual(Look k, const Value& a, const Value& b) {
  if (!a || !b) return !a && !b;
  if (isColor(k)) {
    const auto x = colorOf(*a), y = colorOf(*b);
    return x && y ? x->r == y->r && x->g == y->g && x->b == y->b && x->a == y->a : !x && !y;
  }
  if (*a == *b) return true;
  const auto is = [&](const char* name, const char* number) { return (*a == name && *b == number) || (*a == number && *b == name); };
  return k == Look::Bold && (is("bold", "700") || is("normal", "400"));
}

bool Editor::areAlike(Look k, const Value& a, const Value& b) {
  if (areEqual(k, a, b)) return true;
  return k == Look::FontSize && a && b && (isPixelsOf(*a, *b) || isPixelsOf(*b, *a));
}

Editor::Value Editor::effective(Node* n, Look k) {
  if (n && !asElement(n)) n = n->parent();
  if (!asElement(n)) return std::nullopt;
  switch (k) {
    case Look::CreateLink:
    case Look::Unlink:
      for (; n; n = n->parent()) {
        if (isOne(n, {"a"}) && asElement(n)->hasAttribute("href")) return *asElement(n)->attribute("href");
      }
      return std::nullopt;
    case Look::BackColor:
    case Look::HiliteColor:
      for (; asElement(n->parent()); n = n->parent()) {
        if (const css::ComputedStyle* s = styleOf(n); s && s->backgroundColor.a != 0) break;
      }
      break;
    case Look::Subscript:
    case Look::Superscript: {
      bool isSub = false, isSup = false;
      for (; isInline(n); n = n->parent()) {
        isSub |= isOne(n, {"sub"});
        isSup |= isOne(n, {"sup"});
      }
      return isSub && isSup ? Value("mixed") : isSub ? Value("subscript") : isSup ? Value("superscript") : std::nullopt;
    }
    case Look::Strikethrough:
    case Look::Underline:
      for (; asElement(n); n = n->parent()) {
        const css::ComputedStyle* const s = styleOf(n);
        if (s && k == Look::Underline && s->textDecoration.underline) return "underline";
        if (s && k == Look::Strikethrough && s->textDecoration.lineThrough) return "line-through";
      }
      return std::nullopt;
    default: break;
  }
  const css::ComputedStyle* const s = styleOf(n);
  return s ? css::serialize(propertyOf(k).prop, *s) : "";
}

Editor::Value Editor::specified(Node* n, Look k) {
  Element* const e = asElement(n);
  if (!e) return std::nullopt;
  if (k == Look::BackColor || k == Look::HiliteColor) {
    const css::ComputedStyle* const s = styleOf(e);
    if (s && s->display != css::Display::Inline) return std::nullopt;
  }
  switch (k) {
    case Look::CreateLink:
    case Look::Unlink: return e->isHtml("a") && e->hasAttribute("href") ? Value(*e->attribute("href")) : std::nullopt;
    case Look::Subscript:
    case Look::Superscript: return e->isHtml("sup") ? Value("superscript") : e->isHtml("sub") ? Value("subscript") : std::nullopt;
    case Look::Strikethrough:
    case Look::Underline: {
      const std::string line = k == Look::Underline ? "underline" : "line-through";
      if (const std::string s = styleText(*e, "text-decoration"); !s.empty()) return s.find(line) != std::string::npos ? Value(line) : std::nullopt;
      return (k == Look::Underline ? isOne(e, {"u"}) : isOne(e, {"s", "strike"})) ? Value(line) : std::nullopt;
    }
    default: break;
  }
  if (std::string s = styleText(*e, propertyOf(k).name); !s.empty()) return s;
  if (e->isHtml("font")) {
    if (k == Look::ForeColor && e->hasAttribute("color")) return *e->attribute("color");
    if (k == Look::FontName && e->hasAttribute("face")) return *e->attribute("face");
    if (k == Look::FontSize && e->hasAttribute("size")) {
      if (std::string name = sizeName(*e->attribute("size")); !name.empty()) return name;
    }
  }
  if (k == Look::Bold && isOne(e, {"b", "strong"})) return "bold";
  if (k == Look::Italic && isOne(e, {"i", "em"})) return "italic";
  return std::nullopt;
}

// Brings the element that has the value to the outside.
void Editor::reorder(Node* n, Look k, const Value& v) {
  Node* candidate = n;
  while (isModifiable(candidate) && candidate->firstChild() && candidate->firstChild() == candidate->lastChild() && isModifiable(candidate->firstChild()) &&
         (!isSimple(candidate) || !areEqual(k, specified(candidate, k), v))) {
    candidate = candidate->firstChild();
  }
  if (!candidate || candidate == n || !isSimple(candidate) || !areEqual(k, specified(candidate, k), v) || !areAlike(k, effective(candidate, k), v)) return;
  while (Node* child = candidate->firstChild()) move(*child, *candidate->parent(), candidate);
  n->parent()->insertBefore(*candidate, n->nextSibling());
  move(*n, *candidate, nullptr);
}

std::vector<Editor::Known> Editor::record(const Nodes& nodes) {
  std::vector<Known> out;
  for (Node* n : nodes) {
    for (const Look k : kRecorded) {
      Value v;
      for (Node* p = asElement(n) ? n : n->parent(); asElement(p) && !v; p = p->parent()) v = specified(p, k);
      out.push_back({n, k, v});
    }
  }
  return out;
}

void Editor::restore(const std::vector<Known>& values) {
  for (const auto& [n, k, v] : values) {
    Node* p = asElement(n) ? n : n->parent();
    while (asElement(p) && !specified(p, k)) p = p->parent();
    if (!asElement(p)) p = nullptr;
    if (!v && p) {
      pushDown(n, k, std::nullopt);
    } else if (p ? !areEqual(k, specified(p, k), v) : v.has_value()) {
      force(n, k, v);
    }
  }
}

Editor::Nodes Editor::clear(Element& e, Look k) {
  if (!dom::isInEditing(&e) || !specified(&e, k)) return {};
  if (isSimple(&e)) {
    const Nodes children = childrenOf(e);
    removeUnwrapped(e);
    return children;
  }
  if (k == Look::Strikethrough || k == Look::Underline) {
    const std::string line = k == Look::Underline ? "underline" : "line-through";
    std::string s = styleText(e, "text-decoration");
    if (const size_t at = s.find(line); at != std::string::npos) {
      s.erase(at, line.size());
      if (std::all_of(s.begin(), s.end(), dom::isHtmlSpace)) s.clear();
      setStyleText(e, "text-decoration", s);
    }
  }
  if (const char* name = propertyOf(k).name) setStyleText(e, name, "");
  dropEmptyStyle(e);
  if (e.isHtml("font")) {
    if (k == Look::ForeColor) e.removeAttribute("color");
    if (k == Look::FontName) e.removeAttribute("face");
    if (k == Look::FontSize) e.removeAttribute("size");
  }
  if (e.isHtml("a") && (k == Look::CreateLink || k == Look::Unlink)) e.removeAttribute("href");
  if (!specified(&e, k)) return {};
  return {rename(&e, "span")};
}

// Takes the value from what is around the node, and gives it to all else in there.
void Editor::pushDown(Node* n, Look k, const Value& v) {
  if (!asElement(n->parent()) || areAlike(k, effective(n, k), v)) return;
  Nodes around;
  for (Node* p = n->parent(); asElement(p) && dom::isInEditing(p) && !areAlike(k, effective(p, k), v); p = p->parent()) around.push_back(p);
  if (around.empty()) return;
  Value passed = specified(around.back(), k);
  if (!passed && v) return;
  if (v && !areAlike(k, effective(around.back()->parent(), k), v)) {
    // It would be the same all around it. What gives inline text a size or colour is cut in two, though.
    if (k != Look::FontSize && k != Look::FontName && k != Look::ForeColor) return;
    while (isSameHost(n, n->parent()) && isSimple(n->parent()) && specified(n->parent(), k)) {
      Node* const from = n->parent();
      splitParent({n});
      if (n->parent() == from) return;
    }
    return;
  }
  while (!around.empty()) {
    Node* const p = around.back();
    around.pop_back();
    const Nodes children = childrenOf(*p);
    if (const Value own = specified(p, k)) {
      passed = own;
      clear(*asElement(p), k);
    }
    // <strong> stays <strong>.
    const bool isKept = isOne(p, {"em", "s", "strong"}) || (isOne(p, {"strike"}) && !memory_.usesCss);
    const std::string name = specified(p, k) && isKept ? asElement(p)->name().str() : "";
    for (Node* child : children) {
      if (child == n || (!around.empty() && child == around.back())) continue;
      if (const Value own = specified(child, k); own && !areEqual(k, passed, own)) continue;
      force(child, k, passed, name);
    }
  }
}

// The element that says it.
std::string Editor::elementFor(Look k, const std::string& v) const {
  if (k == Look::CreateLink || k == Look::Unlink) return "a";
  if (k == Look::Subscript || k == Look::Superscript) return v == "subscript" ? "sub" : "sup";
  if (k == Look::FontSize && sizeByName(v) && (!memory_.usesCss || v == "xxx-large")) return "font";
  if (memory_.usesCss) return "span";
  if (k == Look::Bold && (v == "bold" || v == "700")) return "b";
  if (k == Look::Italic && v == "italic") return "i";
  if (k == Look::Strikethrough && v == "line-through") return "s";
  if (k == Look::Underline && v == "underline") return "u";
  if ((k == Look::ForeColor && !simpleColor(v).empty()) || k == Look::FontName) return "font";
  return "span";
}

void Editor::force(Node* n, Look k, const Value& v, std::string_view name, int depth) {
  if (!n->parent() || !v || depth > kMaxDepth) return;
  const auto forceChildren = [&] {
    Nodes children = childrenOf(*n);
    std::erase_if(children, [&](Node* child) {
      const Value own = specified(child, k);
      return own && !areEqual(k, v, own);
    });
    for (Node* child : children) force(child, k, v, name, depth + 1);
  };
  const std::string wanted = name.empty() ? elementFor(k, *v) : std::string(name);
  const bool maySpan = isAllowedIn(n, "span");
  if (maySpan) {
    reorder(n->previousSibling(), k, v);
    reorder(n->nextSibling(), k, v);
    wrap({n}, [&](Node* s) { return isOne(s, {wanted}) && isSimple(s) && areEqual(k, specified(s, k), v) && areAlike(k, effective(s, k), v); }, nullptr);
  }
  if (isInvisible(n) || areAlike(k, effective(n, k), v)) return;
  if (!maySpan) return forceChildren();
  Element* const parent = &create(wanted);
  if (wanted == "font") {
    if (k == Look::ForeColor) parent->setAttribute(Atom("color"), simpleColor(*v));
    if (k == Look::FontName) parent->setAttribute(Atom("face"), *v);
    if (k == Look::FontSize) parent->setAttribute(Atom("size"), std::to_string(sizeByName(*v)));
  }
  if (k == Look::CreateLink || k == Look::Unlink) {
    parent->setAttribute(Atom("href"), *v);
    for (Node* p = n->parent(); p; p = p->parent()) {
      if (isOne(p, {"a"})) p = rename(p, "span");
    }
  }
  n->parent()->insertBefore(*parent, n);
  if (const char* property = propertyOf(k).name; property && !areAlike(k, effective(parent, k), v)) setStyleText(*parent, property, *v);
  if ((k == Look::Strikethrough || k == Look::Underline) && isOn(k, v) && !isOn(k, effective(parent, k))) setStyleText(*parent, "text-decoration", *v);
  move(*n, *parent, nullptr);
  if (asElement(n) && !areEqual(k, effective(n, k), v) && !areAlike(k, effective(n, k), v)) {
    // It says something else itself.
    move(*n, *parent->parent(), parent);
    parent->remove();
    forceChildren();
  }
}

void Editor::setLook(Look k, const Value& v) {
  if (formattable().empty()) {
    if (std::find(std::begin(kToggles), std::end(kToggles), k) != std::end(kToggles)) setStateOverride(k, isOn(k, v));
    if (k == Look::Subscript) setStateOverride(Look::Superscript, std::nullopt);
    if (k == Look::Superscript) setStateOverride(Look::Subscript, std::nullopt);
    if (!v || k == Look::CreateLink || isColor(k) || k == Look::FontName || k == Look::FontSize) setValueOverride(k, v);
    return;
  }
  // Only whole texts from here on.
  if (dom::Text* t = asText(start().node); t && dom::isInEditing(t) && start().offset != 0 && start().offset != lengthOf(*t)) {
    const uint32_t at = start().offset, to = end().offset;
    const bool isSame = end().node == t;
    dom::Text& rest = t->split(dom::byteOffset(start()));
    select({&rest, 0}, isSame ? Position{&rest, to - at} : end());
  }
  if (dom::Text* t = asText(end().node); t && dom::isInEditing(t) && end().offset != 0 && end().offset != lengthOf(*t)) {
    const Position a = start(), b = end();
    t->split(dom::byteOffset(b));
    select(a, b);
  }
  for (Node* n : selected([](Node* one) { return asElement(one) && dom::isInEditing(one); })) clear(*asElement(n), k);
  // As all browsers do it for this command.
  const std::string_view name = k == Look::Strikethrough && !memory_.usesCss ? "strike" : "";
  for (Node* n : selected([](Node* one) { return dom::isInEditing(one); })) {
    pushDown(n, k, v);
    if (isAllowedIn(n, "span")) force(n, k, v, name);
  }
}

// ---- Commands ----

bool Editor::lookState(Look k) {
  const Nodes nodes = formattable();
  if (nodes.empty()) return isOn(k, effective(start().node, k));
  return std::all_of(nodes.begin(), nodes.end(), [&](Node* n) { return isOn(k, effective(n, k)); });
}

std::string Editor::lookValue(Look k) {
  const Nodes nodes = formattable();
  const std::string v = effective(nodes.empty() ? start().node : nodes[0], k).value_or("");
  return k == Look::FontSize ? legacySize(v) : v;
}

std::string Editor::legacySizeOf(const std::string& size) { return legacySize(size); }

bool Editor::isLookMixed(Look k, bool isToggle) {
  const Nodes nodes = k == Look::HiliteColor ? selected([this](Node* n) { return asText(n) && dom::isInEditing(n) && isVisible(n); }) : formattable();
  if (nodes.empty()) return false;
  const Value first = effective(nodes[0], k);
  return std::any_of(nodes.begin(), nodes.end(), [&](Node* n) {
    const Value v = effective(n, k);
    if ((k == Look::Subscript || k == Look::Superscript) && v == "mixed") return true;
    return isToggle ? isOn(k, v) != isOn(k, first) : v != first;
  });
}

bool Editor::runLook(Look k, std::string value) {
  switch (k) {
    case Look::BackColor:
    case Look::ForeColor:
    case Look::HiliteColor: {
      const bool isHex = (value.size() == 3 || value.size() == 6) && std::all_of(value.begin(), value.end(), [](char ch) { return isAsciiDigit(ch) || (asciiLower(ch) >= 'a' && asciiLower(ch) <= 'f'); });
      if (isHex) value = "#" + value;
      if (!colorOf(value)) return false;
      setLook(k, value);
      return true;
    }
    case Look::Bold: setLook(k, stateOverride(k).value_or(lookState(k)) ? "normal" : "bold"); return true;
    case Look::Italic: setLook(k, stateOverride(k).value_or(lookState(k)) ? "normal" : "italic"); return true;
    case Look::Strikethrough: setLook(k, stateOverride(k).value_or(lookState(k)) ? std::nullopt : Value("line-through")); return true;
    case Look::Underline: setLook(k, stateOverride(k).value_or(lookState(k)) ? std::nullopt : Value("underline")); return true;
    case Look::Subscript:
    case Look::Superscript: {
      const bool isSet = stateOverride(k).value_or(lookState(k));
      setLook(k, std::nullopt);
      if (!isSet) setLook(k, k == Look::Subscript ? "subscript" : "superscript");
      return true;
    }
    case Look::CreateLink:
      if (value.empty()) return false;
      for (Node* n : selected([](Node*) { return true; })) {
        for (Node* p = n->parent(); p; p = p->parent()) {
          if (isOne(p, {"a"}) && dom::isInEditing(p) && asElement(p)->hasAttribute("href")) asElement(p)->setAttribute(Atom("href"), value);
        }
      }
      setLook(k, value);
      return true;
    case Look::FontName: setLook(k, value); return true;
    case Look::FontSize: {
      std::string name = sizeName(value);
      if (name.empty()) return false;
      setLook(k, std::move(name));
      return true;
    }
    case Look::Unlink: unlink(); return true;
  }
  return false;
}

void Editor::unlink() {
  const auto isLink = [](Node* n) { return isOne(n, {"a"}) && asElement(n)->hasAttribute("href"); };
  Nodes links;
  for (Node* n : ancestorsOf(start().node)) {
    if (isLink(n)) links.push_back(n);
  }
  Node* const stop = end().node->nextSkippingChildren(nullptr);
  for (Node* n = start().node; n && n != stop; n = n->next(nullptr)) {
    if (isLink(n) && (n->contains(*end().node) || n == start().node || dom::compare(endOf(*n), end()) < 0)) links.push_back(n);
  }
  for (Node* n : links) {
    if (!dom::isInEditing(n)) continue;
    // Only its style is of use without the address.
    const std::string style = asElement(n)->attributeOrEmpty("style");
    asElement(n)->removeAttribute("href");
    if (asElement(n)->hasAttribute("id")) continue;
    if (style.empty()) {
      removeUnwrapped(*n);
      continue;
    }
    Element& e = *asElement(rename(n, "span"));
    const std::vector<dom::Attribute> all(e.attributes().begin(), e.attributes().end());
    for (const dom::Attribute& one : all) {
      if (one.name != "style") e.removeAttribute(one.name.str());
    }
  }
}

void Editor::removeFormat() {
  const auto isCandidate = [](Node* n) {
    return dom::isInEditing(n) && isOne(n, {"abbr", "acronym", "b", "bdi", "bdo", "big", "blink", "cite", "code", "dfn", "em", "font", "i", "ins", "kbd",
                                            "mark", "nobr", "q", "s", "samp", "small", "span", "strike", "strong", "sub", "sup", "tt", "u", "var"});
  };
  for (Node* n : selected(isCandidate)) removeUnwrapped(*n);
  if (dom::Text* t = asText(start().node); t && dom::isInEditing(t) && start().offset != 0 && start().offset != lengthOf(*t)) {
    const uint32_t at = start().offset, to = end().offset;
    const bool isSame = end().node == t;
    dom::Text& rest = t->split(dom::byteOffset(start()));
    select({&rest, 0}, isSame ? Position{&rest, to - at} : end());
  }
  if (dom::Text* t = asText(end().node); t && dom::isInEditing(t) && end().offset != 0 && end().offset != lengthOf(*t)) {
    const Position a = start(), b = end();
    t->split(dom::byteOffset(b));
    select(a, b);
  }
  for (Node* n : selected([](Node* one) { return dom::isInEditing(one); })) {
    while (isCandidate(n->parent()) && isSameHost(n->parent(), n)) {
      Node* const from = n->parent();
      splitParent({n});
      if (n->parent() == from) break;
    }
  }
  for (const Look k : kRecorded) setLook(k, std::nullopt);
}

// ---- What comes next ----

void Editor::checkPlace() {
  if (memory_.place && memory_.place->start() == start() && memory_.place->end() == end()) return;
  memory_.states.clear();
  memory_.values.clear();
  memory_.place = std::make_unique<dom::LiveRange>(document_);
  memory_.place->set(start(), end());
}

std::optional<bool> Editor::stateOverride(Look k) {
  checkPlace();
  const auto it = memory_.states.find(k);
  return it == memory_.states.end() ? std::nullopt : std::optional(it->second);
}
Editor::Value Editor::valueOverride(Look k) {
  checkPlace();
  const auto it = memory_.values.find(k);
  return it == memory_.values.end() ? std::nullopt : Value(it->second);
}
void Editor::setStateOverride(Look k, std::optional<bool> v) {
  checkPlace();
  if (v) {
    memory_.states[k] = *v;
  } else {
    memory_.states.erase(k);
  }
}
void Editor::setValueOverride(Look k, const Value& v) {
  checkPlace();
  const auto set = [&](Look one) {
    if (v) {
      memory_.values[one] = *v;
    } else {
      memory_.values.erase(one);
    }
  };
  set(k);
  if (k == Look::BackColor) set(Look::HiliteColor);
  if (k == Look::HiliteColor) set(Look::BackColor);
}

std::vector<Editor::Override> Editor::overrides() {
  std::vector<Override> out;
  if (const Value v = valueOverride(Look::CreateLink)) out.push_back({Look::CreateLink, std::nullopt, v});
  for (const Look k : kToggles) {
    if (const auto s = stateOverride(k)) out.push_back({k, s, std::nullopt});
  }
  for (const Look k : kValued) {
    if (const Value v = valueOverride(k)) out.push_back({k, std::nullopt, v});
  }
  return out;
}

std::vector<Editor::Override> Editor::looks() {
  std::vector<Override> out;
  const Nodes nodes = formattable();
  if (nodes.empty()) return out;
  out.push_back({Look::CreateLink, std::nullopt, effective(nodes[0], Look::CreateLink)});
  for (const Look k : kToggles) out.push_back({k, isOn(k, effective(nodes[0], k)), std::nullopt});
  for (const Look k : kValued) out.push_back({k, std::nullopt, effective(nodes[0], k)});
  return out;
}

void Editor::restore(const std::vector<Override>& looks) {
  Nodes nodes = formattable();
  if (nodes.empty()) {
    for (const auto& [k, s, v] : looks) {
      if (s) setStateOverride(k, *s);
      if (v) setValueOverride(k, v);
    }
    return;
  }
  Node* n = nodes[0];
  for (const auto& [k, s, v] : looks) {
    if (s) {
      if (stateOverride(k).value_or(lookState(k)) == *s) continue;
      runLook(k, "");
    } else if (!v) {
      continue;
    } else if (k == Look::CreateLink) {
      const Value now = valueOverride(k);
      if ((now ? now : effective(n, k)) == v) continue;
      runLook(k, *v);
    } else if (k == Look::FontSize) {
      const Value now = valueOverride(k);
      if (now ? now == v : areAlike(k, effective(n, k), v)) continue;
      runLook(k, legacySize(*v));
    } else {
      const Value now = valueOverride(k);
      if (areEqual(k, now ? now : Value(lookValue(k)), v)) continue;
      runLook(k, *v);
    }
    nodes = formattable();
    if (!nodes.empty()) n = nodes[0];
  }
}

}  // namespace twb::bindings
