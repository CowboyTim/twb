#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/custom_elements.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "html/parser.h"
#include "html/serialize.h"
#include "html/xml_parser.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;
using dom::NodeType;

std::vector<std::string> splitSpaces(std::string_view s) {
  std::vector<std::string> out;
  for (size_t at = 0; at < s.size();) {
    while (at < s.size() && dom::isHtmlSpace(s[at])) ++at;
    size_t end = at;
    while (end < s.size() && !dom::isHtmlSpace(s[end])) ++end;
    if (end > at) out.emplace_back(s.substr(at, end - at));
    at = end;
  }
  return out;
}

// ---- Selectors ----

namespace {

std::shared_ptr<const css::SelectorList> parseSelectors(Context& c, const std::string& text) {
  static thread_local std::unordered_map<std::string, std::shared_ptr<const css::SelectorList>> cache;
  const auto it = cache.find(text);
  if (it != cache.end()) return it->second;
  const css::TokenList tokens = css::tokenize(text);
  auto list = css::parseSelectorList(tokens.tokens, nullptr);
  if (!list) return c.throwDom("SyntaxError", "'" + text + "' is not a valid selector");
  if (cache.size() >= 1000) cache.clear();
  cache.emplace(text, list);
  return list;
}

css::MatchContext matchContext(Context& c, const Node& scope) {
  css::MatchContext m;
  const dom::Document& d = scope.document();
  m.root = d.documentElement();
  m.quirks = d.quirksMode == dom::QuirksMode::Full;
  m.interaction.focus = &d == &c.document() ? c.client().focused() : nullptr;
  m.interaction.showsFocus = m.interaction.focus && c.client().showsFocus();
  m.scope = dom::asElement(&scope);
  m.shadow = scope.shadowTree();
  return m;
}

bool matchesAny(const css::SelectorList& list, const Element& e, const css::MatchContext& m) {
  return std::any_of(list.begin(), list.end(), [&](const css::Selector& s) {
    return s.pseudo == css::PseudoTarget::None && css::matches(s, e, m);
  });
}

}  // namespace

Element* ParentNode_querySelector(Context& c, Node& self, const std::string& selectors) {
  const auto list = parseSelectors(c, selectors);
  if (!list) return nullptr;
  const css::MatchContext m = matchContext(c, self);
  for (Node* n = self.next(&self); n; n = n->next(&self)) {
    if (Element* e = dom::asElement(n); e && matchesAny(*list, *e, m)) return e;
  }
  return nullptr;
}
Collection* ParentNode_querySelectorAll(Context& c, Node& self, const std::string& selectors) {
  const auto list = parseSelectors(c, selectors);
  if (!list) return nullptr;
  const css::MatchContext m = matchContext(c, self);
  std::vector<Node*> found;
  for (Node* n = self.next(&self); n; n = n->next(&self)) {
    if (const Element* e = dom::asElement(n); e && matchesAny(*list, *e, m)) found.push_back(n);
  }
  return makeStaticList(c, found);
}
Element* Element_closest(Context& c, Element& self, const std::string& selectors) {
  const auto list = parseSelectors(c, selectors);
  if (!list) return nullptr;
  const css::MatchContext m = matchContext(c, self);
  for (Element* e = &self; e; e = e->parentElement()) {
    if (matchesAny(*list, *e, m)) return e;
  }
  return nullptr;
}
bool Element_matches(Context& c, Element& self, const std::string& selectors) {
  const auto list = parseSelectors(c, selectors);
  return list && matchesAny(*list, self, matchContext(c, self));
}
bool Element_webkitMatchesSelector(Context& c, Element& self, const std::string& selectors) { return Element_matches(c, self, selectors); }

// ---- Lists by name ----

Collection* byTagName(Context& c, Node& root, const std::string& name) {
  const Atom exact(name), lower(toAsciiLower(name));
  const bool isHtml = root.document().isHtml, isAll = name == "*";
  return elementsBelow(c, root, [=](const Element& e) {
    if (isAll) return true;
    const Atom& wanted = isHtml && e.ns() == dom::Namespace::Html ? lower : exact;
    return e.prefix().empty() ? e.name() == wanted : e.prefix().str() + ":" + e.name().str() == wanted.str();
  });
}
Collection* byTagNameNs(Context& c, Node& root, const std::optional<std::string>& uri, const std::string& name) {
  return elementsBelow(c, root, [uri = uri.value_or(""), name](const Element& e) {
    return (uri == "*" || e.nsUri() == uri) && (name == "*" || e.name() == name);
  });
}
Collection* byClassName(Context& c, Node& root, const std::string& names) {
  std::vector<std::string> wanted = splitSpaces(names);
  const bool isQuirky = root.document().quirksMode == dom::QuirksMode::Full;
  return elementsBelow(c, root, [wanted = std::move(wanted), isQuirky](const Element& e) {
    return !wanted.empty() && std::all_of(wanted.begin(), wanted.end(), [&](const std::string& w) {
      return std::any_of(e.classes().begin(), e.classes().end(), [&](const Atom& a) {
        return isQuirky ? equalsIgnoreAsciiCase(a.str(), w) : a == w;
      });
    });
  });
}

// ---- Attributes ----

namespace {

std::string attributeName(const Element& e, const std::string& name) {
  return e.ns() == dom::Namespace::Html && e.document().isHtml ? toAsciiLower(name) : name;
}
const dom::Attribute* find(const Element& e, std::string_view name) {
  for (const dom::Attribute& a : e.attributes()) {
    if (a.name == name) return &a;
  }
  return nullptr;
}
const dom::Attribute* findNs(const Element& e, const std::optional<std::string>& uri, std::string_view local) {
  for (const dom::Attribute& a : e.attributes()) {
    if (a.localName() == local && a.ns() == uri.value_or("")) return &a;
  }
  return nullptr;
}
Attr* attrFor(Context& c, Element& e, const dom::Attribute* a) {
  if (!a) return nullptr;
  NamedNodeMap* map = attributesOf(c, e);
  for (Attr* known : map->attrs) {
    if (known->attribute.name == a->name && known->attribute.ns() == a->ns()) return known;
  }
  Attr* made = c.make<Attr>(Id::Attr, *a);
  made->owner = map->owner;
  map->attrs.push_back(made);
  return made;
}
// The object lives on by itself.
void detach(Context& c, Element& e, const Attr* attr, const std::string& value) {
  auto& attrs = attributesOf(c, e)->attrs;
  for (Attr* a : attrs) {
    if (a != attr) continue;
    a->attribute.value = value;
    a->owner = nullptr;
  }
  std::erase(attrs, attr);
}
void removeKnown(Context& c, Element& e, const dom::Attribute* a) {
  if (!a) return;
  const std::string name = a->name.str(), value = a->value;
  if (e.wrapper) {
    for (Attr* known : std::vector<Attr*>(attributesOf(c, e)->attrs)) {
      if (known->attribute.name == a->name) detach(c, e, known, value);
    }
  }
  e.removeAttribute(name);
}
Attr* setAttr(Context& c, Element& e, Attr* attr) {
  const std::string value = trustedAttribute(c, e, attr->attribute.ns(), attr->attribute.localName().str(), attr->value());
  if (c.vm().hasException()) return nullptr;
  if (attr->owner && attr->element() != &e) return c.throwDom("InUseAttributeError", "the attribute belongs to another element");
  const dom::Attribute* old = findNs(e, std::string(attr->attribute.ns()), attr->attribute.localName().str());
  Attr* before = attrFor(c, e, old);
  if (before == attr) return attr;
  attr->attribute.value = value;
  if (before) detach(c, e, before, old->value);
  dom::Attribute a = attr->attribute;
  e.setAttribute(a);
  attr->owner = c.wrap(e);
  attributesOf(c, e)->attrs.push_back(attr);
  return before;
}

}  // namespace

std::optional<std::string> Element_namespaceURI(Context&, Element& self) {
  return self.nsUri().empty() ? std::nullopt : std::optional(std::string(self.nsUri()));
}
std::optional<std::string> Element_prefix(Context&, Element& self) { return self.prefix().empty() ? std::nullopt : std::optional(self.prefix().str()); }
std::string Element_localName(Context&, Element& self) { return self.name().str(); }
std::string Element_tagName(Context&, Element& self) {
  std::string name = self.prefix().empty() ? self.name().str() : self.prefix().str() + ":" + self.name().str();
  if (self.ns() == dom::Namespace::Html && self.document().isHtml) {
    for (char& ch : name) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 32) : ch;
  }
  return name;
}
DOMTokenList* Element_classList(Context& c, Element& self) { return tokenList(c, self, "class"); }
bool Element_hasAttributes(Context&, Element& self) { return !self.attributes().empty(); }
NamedNodeMap* attributesOf(Context& c, Element& e) {
  return c.part(e, "attributes", [&] { return c.make<NamedNodeMap>(Id::NamedNodeMap, c.wrap(e)); });
}
NamedNodeMap* Element_attributes(Context& c, Element& self) { return attributesOf(c, self); }
Value Element_getAttributeNames(Context& c, Element& self) {
  std::vector<std::string> names;
  for (const dom::Attribute& a : self.attributes()) names.push_back(a.name.str());
  return toArray(c, names);
}
std::optional<std::string> Element_getAttribute(Context&, Element& self, const std::string& name) {
  const std::string* v = self.attribute(attributeName(self, name));
  return v ? std::optional(*v) : std::nullopt;
}
std::optional<std::string> Element_getAttributeNS(Context&, Element& self, const std::optional<std::string>& uri, const std::string& name) {
  const dom::Attribute* a = findNs(self, uri, name);
  return a ? std::optional(a->value) : std::nullopt;
}
namespace {
// What is no TrustedHTML or the like becomes text at once, before anything is checked.
bool isAttributeValue(Context& c, Value& v) {
  if (objectOf<TrustedText>(c, v, Id::TrustedHTML) || objectOf<TrustedText>(c, v, Id::TrustedScript) || objectOf<TrustedText>(c, v, Id::TrustedScriptURL)) {
    return true;
  }
  v = js::toString(c.vm(), v);
  return !c.vm().hasException();
}
}  // namespace
void Element_setAttribute(Context& c, Element& self, const std::string& name, Value value) {
  if (!isAttributeValue(c, value)) return;
  if (!isValidName(name)) return domError(c, "InvalidCharacterError", "'" + name + "' is no valid name");
  const std::string own = attributeName(self, name);
  const std::string checked = trustedAttribute(c, self, "", own, value);
  if (!c.vm().hasException()) self.setAttribute(Atom(own), checked);
}
void Element_setAttributeNS(Context& c, Element& self, const std::optional<std::string>& uri, const std::string& name, Value value) {
  if (!isAttributeValue(c, value)) return;
  QualifiedName q;
  if (!splitName(c, uri, name, q)) return;
  const std::string checked = trustedAttribute(c, self, q.uri, q.local, value);
  if (c.vm().hasException()) return;
  const dom::Attribute* old = findNs(self, uri, q.local);
  self.setAttribute(dom::Attribute{old ? old->name : Atom(name), checked, old ? old->prefix : Atom(q.prefix), Atom(q.uri)});
}
void Element_removeAttribute(Context& c, Element& self, const std::string& name) { removeKnown(c, self, find(self, attributeName(self, name))); }
void Element_removeAttributeNS(Context& c, Element& self, const std::optional<std::string>& uri, const std::string& name) {
  removeKnown(c, self, findNs(self, uri, name));
}
bool Element_toggleAttribute(Context& c, Element& self, const std::string& name, const std::optional<bool>& force) {
  if (!isValidName(name)) return c.throwDom("InvalidCharacterError", "'" + name + "' is no valid name");
  const std::string own = attributeName(self, name);
  if (!self.hasAttribute(own)) {
    if (force && !*force) return false;
    self.setAttribute(Atom(own), "");
    return true;
  }
  if (force && *force) return true;
  removeKnown(c, self, find(self, own));
  return false;
}
bool Element_hasAttribute(Context&, Element& self, const std::string& name) { return self.hasAttribute(attributeName(self, name)); }
bool Element_hasAttributeNS(Context&, Element& self, const std::optional<std::string>& uri, const std::string& name) { return findNs(self, uri, name) != nullptr; }
Attr* Element_getAttributeNode(Context& c, Element& self, const std::string& name) { return attrFor(c, self, find(self, attributeName(self, name))); }
Attr* Element_getAttributeNodeNS(Context& c, Element& self, const std::optional<std::string>& uri, const std::string& name) {
  return attrFor(c, self, findNs(self, uri, name));
}
Attr* Element_setAttributeNode(Context& c, Element& self, Attr* attr) { return setAttr(c, self, attr); }
Attr* Element_setAttributeNodeNS(Context& c, Element& self, Attr* attr) { return setAttr(c, self, attr); }
Attr* Element_removeAttributeNode(Context& c, Element& self, Attr* attr) {
  if (attr->element() != &self) return c.throwDom("NotFoundError", "the element has no such attribute");
  removeKnown(c, self, find(self, attr->attribute.name.str()));
  return attr;
}
Attr* Document_createAttribute(Context& c, dom::Document& self, const std::string& name) {
  if (!isValidName(name)) return c.throwDom("InvalidCharacterError", "'" + name + "' is no valid name");
  return c.make<Attr>(Id::Attr, dom::Attribute{Atom(self.isHtml ? toAsciiLower(name) : name), "", Atom()});
}
Attr* Document_createAttributeNS(Context& c, dom::Document&, const std::optional<std::string>& uri, const std::string& name) {
  QualifiedName q;
  if (!splitName(c, uri, name, q)) return nullptr;
  return c.make<Attr>(Id::Attr, dom::Attribute{Atom(name), "", Atom(q.prefix), Atom(q.uri)});
}

std::string Attr::value() const { return owner ? element()->attributeOrEmpty(attribute.name.str()) : attribute.value; }
std::optional<std::string> Attr_namespaceURI(Context&, Attr& self) {
  return self.attribute.ns().empty() ? std::nullopt : std::optional(std::string(self.attribute.ns()));
}
std::optional<std::string> Attr_prefix(Context&, Attr& self) { return self.attribute.prefix.empty() ? std::nullopt : std::optional(self.attribute.prefix.str()); }
std::string Attr_localName(Context&, Attr& self) { return self.attribute.localName().str(); }
std::string Attr_name(Context&, Attr& self) { return self.attribute.name.str(); }
std::string Attr_nodeName(Context&, Attr& self) { return self.attribute.name.str(); }
uint32_t Attr_nodeType(Context&, Attr&) { return 2; }
std::string Attr_value(Context&, Attr& self) { return self.value(); }
void Attr_set_value(Context& c, Attr& self, const std::string& text) {
  std::string value = text;
  if (self.owner) {
    value = trustedAttribute(c, *self.element(), self.attribute.ns(), self.attribute.localName().str(), text);
    if (c.vm().hasException()) return;
  }
  // The policy of the page may have taken it off the element.
  if (!self.owner) {
    self.attribute.value = value;
    return;
  }
  dom::Attribute a = self.attribute;
  a.value = value;
  self.element()->setAttribute(std::move(a));
}
std::string Attr_nodeValue(Context&, Attr& self) { return self.value(); }
void Attr_set_nodeValue(Context& c, Attr& self, const std::string& value) { Attr_set_value(c, self, value); }
std::string Attr_textContent(Context&, Attr& self) { return self.value(); }
void Attr_set_textContent(Context& c, Attr& self, const std::string& value) { Attr_set_value(c, self, value); }
Element* Attr_ownerElement(Context&, Attr& self) { return self.element(); }
dom::Document* Attr_ownerDocument(Context& c, Attr& self) { return self.owner ? &self.element()->document() : &c.document(); }
bool Attr_specified(Context&, Attr&) { return true; }

Value NamedNodeMap::at(Context& c, uint32_t i) { return toJs(c, attrFor(c, element(), &element().attributes()[i])); }
Value NamedNodeMap::named(Context& c, String* name) {
  const Attr* a = attrFor(c, element(), find(element(), attributeName(element(), name->toUtf8())));
  return a ? Value(a) : Value::empty();
}
void NamedNodeMap::names(Context& c, ValueList& out) {
  for (const dom::Attribute& a : element().attributes()) out.push(c.vm().string(a.name.str()));
}
uint32_t NamedNodeMap_length(Context& c, NamedNodeMap& self) { return self.size(c); }
Attr* NamedNodeMap_item(Context& c, NamedNodeMap& self, uint32_t index) {
  return index < self.size(c) ? attrFor(c, self.element(), &self.element().attributes()[index]) : nullptr;
}
Attr* NamedNodeMap_getNamedItem(Context& c, NamedNodeMap& self, const std::string& name) { return Element_getAttributeNode(c, self.element(), name); }
Attr* NamedNodeMap_getNamedItemNS(Context& c, NamedNodeMap& self, const std::optional<std::string>& uri, const std::string& name) {
  return Element_getAttributeNodeNS(c, self.element(), uri, name);
}
Attr* NamedNodeMap_setNamedItem(Context& c, NamedNodeMap& self, Attr* attr) { return setAttr(c, self.element(), attr); }
Attr* NamedNodeMap_setNamedItemNS(Context& c, NamedNodeMap& self, Attr* attr) { return setAttr(c, self.element(), attr); }
Attr* NamedNodeMap_removeNamedItem(Context& c, NamedNodeMap& self, const std::string& name) {
  Attr* a = NamedNodeMap_getNamedItem(c, self, name);
  return a ? Element_removeAttributeNode(c, self.element(), a) : c.throwDom("NotFoundError", "there is no attribute '" + name + "'");
}
Attr* NamedNodeMap_removeNamedItemNS(Context& c, NamedNodeMap& self, const std::optional<std::string>& uri, const std::string& name) {
  Attr* a = NamedNodeMap_getNamedItemNS(c, self, uri, name);
  return a ? Element_removeAttributeNode(c, self.element(), a) : c.throwDom("NotFoundError", "there is no attribute '" + name + "'");
}

// ---- Token lists ----

DOMTokenList* tokenList(Context& c, Element& e, const char* attribute) {
  return c.part(e, attribute, [&] { return c.make<DOMTokenList>(Id::DOMTokenList, c.wrap(e), attribute); });
}
std::vector<std::string> DOMTokenList::tokens() const {
  std::vector<std::string> out;
  for (std::string& s : splitSpaces(element().attributeOrEmpty(attribute))) {
    if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(std::move(s));
  }
  return out;
}
Value DOMTokenList::at(Context& c, uint32_t i) { return toJs(c, tokens()[i]); }

namespace {

bool checkToken(Context& c, const std::string& token) {
  if (token.empty()) return c.throwDom("SyntaxError", "the token is empty"), false;
  if (std::any_of(token.begin(), token.end(), dom::isHtmlSpace)) return c.throwDom("InvalidCharacterError", "the token has white space"), false;
  return true;
}
void store(DOMTokenList& list, const std::vector<std::string>& tokens) {
  std::string all;
  for (const std::string& t : tokens) all += (all.empty() ? "" : " ") + t;
  if (all.empty() && !list.element().hasAttribute(list.attribute)) return;
  list.element().setAttribute(Atom(list.attribute), all);
}
bool readTokens(Context& c, std::span<const Value> values, std::vector<std::string>& out) {
  for (const Value v : values) {
    out.push_back(toText(c.vm(), v));
    if (c.vm().hasException()) return false;
  }
  return std::all_of(out.begin(), out.end(), [&](const std::string& t) { return checkToken(c, t); });
}

}  // namespace

uint32_t DOMTokenList_length(Context& c, DOMTokenList& self) { return self.size(c); }
std::optional<std::string> DOMTokenList_item(Context&, DOMTokenList& self, uint32_t index) {
  const auto all = self.tokens();
  return index < all.size() ? std::optional(all[index]) : std::nullopt;
}
bool DOMTokenList_contains(Context&, DOMTokenList& self, const std::string& token) {
  const auto all = self.tokens();
  return std::find(all.begin(), all.end(), token) != all.end();
}
void DOMTokenList_add(Context& c, DOMTokenList& self, std::span<const Value> tokens) {
  std::vector<std::string> added, all = self.tokens();
  if (!readTokens(c, tokens, added)) return;
  for (const std::string& t : added) {
    if (std::find(all.begin(), all.end(), t) == all.end()) all.push_back(t);
  }
  store(self, all);
}
void DOMTokenList_remove(Context& c, DOMTokenList& self, std::span<const Value> tokens) {
  std::vector<std::string> removed, all = self.tokens();
  if (!readTokens(c, tokens, removed)) return;
  std::erase_if(all, [&](const std::string& t) { return std::find(removed.begin(), removed.end(), t) != removed.end(); });
  store(self, all);
}
bool DOMTokenList_toggle(Context& c, DOMTokenList& self, const std::string& token, const std::optional<bool>& force) {
  if (!checkToken(c, token)) return false;
  auto all = self.tokens();
  const auto it = std::find(all.begin(), all.end(), token);
  if (it != all.end()) {
    if (force && *force) return true;
    all.erase(it);
    store(self, all);
    return false;
  }
  if (force && !*force) return false;
  all.push_back(token);
  store(self, all);
  return true;
}
bool DOMTokenList_replace(Context& c, DOMTokenList& self, const std::string& token, const std::string& with) {
  if (token.empty() || with.empty()) return c.throwDom("SyntaxError", "the token is empty");
  if (!checkToken(c, token) || !checkToken(c, with)) return false;
  auto all = self.tokens();
  const auto it = std::find(all.begin(), all.end(), token);
  if (it == all.end()) return false;
  *it = with;
  std::vector<std::string> unique;
  for (const std::string& t : all) {
    if (std::find(unique.begin(), unique.end(), t) == unique.end()) unique.push_back(t);
  }
  store(self, unique);
  return true;
}
bool DOMTokenList_supports(Context& c, DOMTokenList& self, const std::string& token) {
  if (std::string_view(self.attribute) != "rel") return c.vm().throwTypeError("this list does not know what is supported");
  return equalsIgnoreAsciiCase(token, "stylesheet");
}
std::string DOMTokenList_value(Context&, DOMTokenList& self) { return self.element().attributeOrEmpty(self.attribute); }
void DOMTokenList_set_value(Context&, DOMTokenList& self, const std::string& value) { self.element().setAttribute(Atom(self.attribute), value); }

// ---- data-* ----

namespace {
std::optional<std::string> dataName(const std::string& property) {
  std::string out = "data-";
  for (size_t i = 0; i < property.size(); ++i) {
    const char ch = property[i];
    if (ch == '-' && i + 1 < property.size() && property[i + 1] >= 'a' && property[i + 1] <= 'z') return std::nullopt;
    if (ch >= 'A' && ch <= 'Z') out += '-';
    out += asciiLower(ch);
  }
  return out;
}
}  // namespace

Value Dataset::named(Context& c, String* name) {
  const auto own = dataName(name->toUtf8());
  const std::string* v = own ? element().attribute(*own) : nullptr;
  return v ? toJs(c, *v) : Value::empty();
}
void Dataset::setNamed(Context& c, String* name, Value v) {
  const std::string value = toText(c.vm(), v);
  if (c.vm().hasException()) return;
  const auto own = dataName(name->toUtf8());
  if (!own) return domError(c, "SyntaxError", "a dash cannot come before a lower case letter");
  if (!isValidName(*own)) return domError(c, "InvalidCharacterError", "this is no valid name");
  element().setAttribute(Atom(*own), value);
}
void Dataset::removeNamed(Context&, String* name) {
  if (const auto own = dataName(name->toUtf8())) element().removeAttribute(*own);
}
void Dataset::names(Context& c, ValueList& out) {
  for (const dom::Attribute& a : element().attributes()) {
    const std::string& s = a.name.str();
    if (!s.starts_with("data-") || std::any_of(s.begin(), s.end(), [](char ch) { return ch >= 'A' && ch <= 'Z'; })) continue;
    std::string name;
    for (size_t i = 5; i < s.size(); ++i) {
      if (s[i] == '-' && i + 1 < s.size() && s[i + 1] >= 'a' && s[i + 1] <= 'z') {
        name += static_cast<char>(s[++i] - 32);
      } else {
        name += s[i];
      }
    }
    out.push(c.vm().string(name));
  }
}

// ---- Markup ----

Collection* Element_getElementsByTagName(Context& c, Element& self, const std::string& name) { return byTagName(c, self, name); }
Collection* Element_getElementsByTagNameNS(Context& c, Element& self, const std::optional<std::string>& uri, const std::string& name) {
  return byTagNameNs(c, self, uri, name);
}
Collection* Element_getElementsByClassName(Context& c, Element& self, const std::string& names) { return byClassName(c, self, names); }

namespace {

// Where the adjacent functions insert: a parent, and the node after it.
struct Place {
  Node *parent = nullptr, *before = nullptr;
};
bool placeFor(Context& c, Element& e, const std::string& where, Place& out) {
  if (equalsIgnoreAsciiCase(where, "beforebegin")) {
    out = {e.parent(), &e};
  } else if (equalsIgnoreAsciiCase(where, "afterbegin")) {
    out = {&e, e.firstChild()};
  } else if (equalsIgnoreAsciiCase(where, "beforeend")) {
    out = {&e, nullptr};
  } else if (equalsIgnoreAsciiCase(where, "afterend")) {
    out = {e.parent(), e.nextSibling()};
  } else {
    return c.throwDom("SyntaxError", "'" + where + "' is no place"), false;
  }
  return true;
}

// Null after an exception.
}  // namespace

dom::DocumentFragment* parsedIn(Context& c, Element& around, const std::string& text) {
  if (around.document().isHtml) {
    dom::DocumentFragment& f = html::parseFragment(around, text, {.scripting = true});
    if (!around.templateContents() && !around.isInTemplate()) c.customReactions().upgradeWithin(f);
    return &f;
  }
  dom::DocumentFragment& f = around.document().createFragment();
  html::XmlParser parser(around, f);
  parser.write(text);
  parser.finish();
  return parser.error() ? c.throwDom("SyntaxError", parser.error()->message) : &f;
}
std::string textOf(const Node& n, bool includesSelf) {
  return n.document().isHtml ? html::serialize(n, includesSelf) : html::serializeXml(n, includesSelf);
}

namespace {
Node& contentsOf(Element& e) { return e.templateContents() ? static_cast<Node&>(*e.templateContents()) : e; }

}  // namespace

Element* Element_insertAdjacentElement(Context& c, Element& self, const std::string& where, Element* element) {
  Place p;
  if (!placeFor(c, self, where, p) || !p.parent) return nullptr;
  return static_cast<Element*>(insert(c, *p.parent, *element, p.before));
}
void Element_insertAdjacentText(Context& c, Element& self, const std::string& where, const std::string& data) {
  Place p;
  if (placeFor(c, self, where, p) && p.parent) insert(c, *p.parent, self.document().createText(data), p.before);
}
void Element_insertAdjacentHTML(Context& c, Element& self, const std::string& where, const std::string& html) {
  Place p;
  if (!placeFor(c, self, where, p)) return;
  Element* around = dom::asElement(p.parent);
  if (!around && p.parent != &self) return domError(c, "NoModificationAllowedError", "the element has no parent");
  if (around->isHtml("html") && self.document().isHtml) around = &self.document().createElement("body");
  if (dom::DocumentFragment* f = parsedIn(c, *around, html)) insert(c, *p.parent, *f, p.before);
}
std::string Element_innerHTML(Context&, Element& self) { return textOf(self, false); }
void Element_set_innerHTML(Context& c, Element& self, const std::string& value) {
  Node& to = contentsOf(self);
  dom::DocumentFragment* const f = parsedIn(c, self, value);
  if (!f) return;
  if (&f->document() != &to.document()) to.document().adopt(*f);
  to.replaceChildren(f);
}
std::string Element_outerHTML(Context&, Element& self) { return textOf(self, true); }
void Element_set_outerHTML(Context& c, Element& self, const std::string& value) {
  Node* parent = self.parent();
  if (!parent) return;
  if (parent->type() == NodeType::Document) return domError(c, "NoModificationAllowedError", "this is the document's element");
  Element* around = dom::asElement(parent);
  if (!around) around = &self.document().createElement("body");
  if (dom::DocumentFragment* f = parsedIn(c, *around, value)) parent->replaceChild(*f, self);
}

// ---- Geometry ----

bool Element_checkVisibility(Context& c, Element& self, Value options) {
  VM& vm = c.vm();
  const auto asks = [&](const char* name, const char* other) {
    const bool first = toBoolean(member(vm, options, name));
    return (!vm.hasException() && toBoolean(member(vm, options, other))) || first;
  };
  const bool withOpacity = asks("checkOpacity", "opacityProperty");
  if (vm.hasException()) return false;
  const bool withVisibility = asks("checkVisibilityCSS", "visibilityProperty");
  if (vm.hasException() || !self.isConnected()) return false;
  const Element* top = nullptr;
  for (const Element* e = &self; e; e = e->flatParent()) {
    const auto style = c.client().style(*e, std::nullopt);
    if (!style || style->display == css::Display::None || (withOpacity && style->opacity == 0)) return false;
    if (e == &self && (style->display == css::Display::Contents || (withVisibility && style->visibility != css::Visibility::Visible))) return false;
    top = e;
  }
  return top == self.document().documentElement();  // else it is a child of a host that isn't in any slot
}
DOMRect* Element_getBoundingClientRect(Context& c, Element& self) { return makeRect(c, c.client().metrics(self).border); }
RectList* Element_getClientRects(Context& c, Element& self) {
  const Metrics m = c.client().metrics(self);
  auto* out = c.make<RectList>(Id::DOMRectList);
  if (m.hasBox) out->rects.push_back(makeRect(c, m.border));
  return out;
}
void Element_scrollIntoView(Context& c, Element& self, Value options) {
  VM& vm = c.vm();
  constexpr std::string_view kNames[] = {"start", "center", "end", "nearest"};
  ScrollTo to[] = {ScrollTo::Nearest, options.isObject() || toBoolean(options) || options.isUndefined() ? ScrollTo::Start : ScrollTo::End};
  const char* const members[] = {"inline", "block"};
  for (size_t i = 0; i < 2 && options.isObject(); ++i) {
    const Value v = member(vm, options, members[i]);
    if (vm.hasException()) return;
    if (v.isUndefined()) continue;
    const std::string name = toText(vm, v);
    if (vm.hasException()) return;
    const auto it = std::find(std::begin(kNames), std::end(kNames), name);
    if (it == std::end(kNames)) {
      vm.throwTypeError("that is not a place to scroll to");
      return;
    }
    to[i] = static_cast<ScrollTo>(it - std::begin(kNames));
  }
  c.client().scrollIntoView(self, to[0], to[1]);
}

namespace {
bool isScroller(Context& c, const Element& e) {
  const Element* s = Document_scrollingElement(c, c.document());
  return s == &e;
}
int32_t rounded(float f) { return static_cast<int32_t>(std::lround(f)); }
}  // namespace

void Element_scroll(Context& c, Element& self, Value x, Value y) { scroll(c, isScroller(c, self) ? nullptr : &self, x, y, false); }
void Element_scrollTo(Context& c, Element& self, Value x, Value y) { Element_scroll(c, self, x, y); }
void Element_scrollBy(Context& c, Element& self, Value x, Value y) { scroll(c, isScroller(c, self) ? nullptr : &self, x, y, true); }

namespace {
std::pair<float, float> scrolledTo(Context& c, const Element& e) { return isScroller(c, e) ? c.client().scrollPosition() : c.client().scrollPosition(e); }
}  // namespace
double Element_scrollTop(Context& c, Element& self) { return static_cast<double>(scrolledTo(c, self).second); }
double Element_scrollLeft(Context& c, Element& self) { return static_cast<double>(scrolledTo(c, self).first); }
void Element_set_scrollTop(Context& c, Element& self, double value) { Element_scroll(c, self, {}, Value::number(value)); }
void Element_set_scrollLeft(Context& c, Element& self, double value) { Element_scroll(c, self, Value::number(value), {}); }
int32_t Element_scrollWidth(Context& c, Element& self) { return rounded(c.client().metrics(self).scrollWidth); }
int32_t Element_scrollHeight(Context& c, Element& self) { return rounded(c.client().metrics(self).scrollHeight); }
int32_t Element_clientTop(Context& c, Element& self) { return rounded(c.client().metrics(self).clientTop); }
int32_t Element_clientLeft(Context& c, Element& self) { return rounded(c.client().metrics(self).clientLeft); }
int32_t Element_clientWidth(Context& c, Element& self) {
  return isScroller(c, self) ? rounded(c.client().viewport().width) : rounded(c.client().metrics(self).clientWidth);
}
int32_t Element_clientHeight(Context& c, Element& self) {
  return isScroller(c, self) ? rounded(c.client().viewport().height) : rounded(c.client().metrics(self).clientHeight);
}
void Element_setPointerCapture(Context&, Element&, int32_t) {}
void Element_releasePointerCapture(Context&, Element&, int32_t) {}
bool Element_hasPointerCapture(Context&, Element&, int32_t) { return false; }

}  // namespace twb::bindings
