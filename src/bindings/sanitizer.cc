#include "bindings/sanitizer.h"

#include <algorithm>

#include "base/strings.h"
#include "bindings/custom_elements.h"
#include "bindings/glue.h"
#include "html/parser.h"
#include "url/url.h"

namespace twb::bindings {

using namespace js;
using Name = SanitizerConfig::Name;
using Names = SanitizerConfig::Names;
using Rule = SanitizerConfig::Rule;

namespace {

// Lines of a namespace, an element, and the attributes that only this one has.
constexpr std::string_view kDefaultElements =
    "m a href hreflang type;m math;m merror;m mfrac;m mi;m mmultiscripts;m mn;"
    "m mo fence form largeop lspace maxsize minsize movablelimits rspace separator stretchy symmetric;m mover accent;"
    "m mpadded depth height lspace voffset width;m mphantom;m mprescripts;m mroot;m mrow;m ms;m mspace depth height width;m msqrt;"
    "m mstyle;m msub;m msubsup;m msup;m mtable;m mtd columnspan rowspan;m mtext;m mtr;m munder accentunder;"
    "m munderover accent accentunder;m semantics;h a href hreflang type;h abbr;h address;h article;h aside;h b;h bdi;h bdo;"
    "h blockquote cite;h body;h br;h caption;h cite;h code;h col span;h colgroup span;h data value;h dd;h del cite datetime;h dfn;"
    "h div;h dl;h dt;h em;h figcaption;h figure;h footer;h h1;h h2;h h3;h h4;h h5;h h6;h head;h header;h hgroup;h hr;h html;h i;"
    "h ins cite datetime;h kbd;h li value;h main;h mark;h menu;h nav;h ol reversed start type;h p;h pre;h q;h rp;h rt;h ruby;h s;"
    "h samp;h search;h section;h small;h span;h strong;h sub;h sup;h table;h tbody;h td colspan headers rowspan;h tfoot;"
    "h th abbr colspan headers rowspan scope;h thead;h time datetime;h title;h tr;h u;h ul;h var;h wbr;s a href hreflang type;"
    "s circle cx cy pathLength r;s defs;s desc;s ellipse cx cy pathLength rx ry;s foreignObject height width x y;s g;"
    "s line pathLength x1 x2 y1 y2;s marker markerHeight markerUnits markerWidth orient preserveAspectRatio refX refY viewBox;"
    "s metadata;s path d pathLength;s polygon pathLength points;s polyline pathLength points;"
    "s rect height pathLength rx ry width x y;s svg height preserveAspectRatio viewBox width x y;"
    "s text dx dy lengthAdjust rotate textLength x y;s textPath lengthAdjust method path side spacing startOffset textLength;"
    "s title;s tspan dx dy lengthAdjust rotate textLength x y;";
constexpr std::string_view kDefaultAttributes =
    "alignment-baseline baseline-shift clip-path clip-rule color color-interpolation cursor dir direction display "
    "displaystyle dominant-baseline fill fill-opacity fill-rule font-family font-size font-size-adjust font-stretch "
    "font-style font-variant font-weight lang letter-spacing marker-end marker-mid marker-start mathbackground mathcolor "
    "mathsize opacity paint-order pointer-events scriptlevel shape-rendering stop-color stop-opacity stroke stroke-dasharray "
    "stroke-dashoffset stroke-linecap stroke-linejoin stroke-miterlimit stroke-opacity stroke-width text-anchor "
    "text-decoration text-overflow text-rendering title transform transform-origin unicode-bidi vector-effect visibility "
    "white-space word-spacing writing-mode";

template <typename F>
void split(std::string_view s, char separator, F f) {
  while (!s.empty()) {
    const size_t end = std::min(s.find(separator), s.size());
    if (end > 0) f(s.substr(0, end));
    s.remove_prefix(std::min(end + 1, s.size()));
  }
}

Name html(const char* name) { return {std::string(dom::kHtmlUri), name}; }
Name svg(const char* name) { return {std::string(dom::kSvgUri), name}; }

bool isData(const Name& n) { return n.uri.empty() && n.name.starts_with("data-"); }
bool has(const std::optional<Names>& list, const Name& n) { return list && list->contains(n); }
bool drop(std::optional<Names>& list, const Name& n) { return list && list->erase(n) > 0; }
// Without what `other` has too.
void without(std::optional<Names>& list, const std::optional<Names>& other) {
  if (list) std::erase_if(*list, [&](const Name& n) { return has(other, n); });
}
bool overlaps(const std::optional<Names>& a, const std::optional<Names>& b) {
  return a && std::any_of(a->begin(), a->end(), [&](const Name& n) { return has(b, n); });
}

// These hold the rest of what they are in.
bool isReplaceable(const Name& n) { return n != html("html") && n != svg("svg") && n != Name{std::string(dom::kMathMlUri), "math"}; }

}  // namespace

const SanitizerConfig& defaultSanitizer() {
  static const SanitizerConfig config = [] {
    SanitizerConfig c;
    c.elements.emplace();
    c.attributes.emplace();
    c.instructions.emplace();
    c.dataAttributes = false;
    split(kDefaultElements, ';', [&](std::string_view line) {
      Name name{std::string(line[0] == 'h' ? dom::kHtmlUri : line[0] == 's' ? dom::kSvgUri : dom::kMathMlUri), ""};
      Rule rule;
      rule.attributes.emplace();
      split(line.substr(2), ' ', [&](std::string_view word) {
        if (name.name.empty()) {
          name.name = word;
        } else {
          rule.attributes->insert({"", std::string(word)});
        }
      });
      c.elements->emplace(std::move(name), std::move(rule));
    });
    split(kDefaultAttributes, ' ', [&](std::string_view word) { c.attributes->insert({"", std::string(word)}); });
    return c;
  }();
  return config;
}

// ---- Changes ----

bool SanitizerConfig::allowElement(const Name& name, Rule rule) {
  if (!elements) {
    // Attributes for a single element would need a list of those that stay.
    if (rule.attributes || (rule.removeAttributes && !rule.removeAttributes->empty())) return false;
    const bool wasReplaced = drop(replaceElements, name);
    return drop(removeElements, name) || wasReplaced;
  }
  const bool wasReplaced = drop(replaceElements, name);
  if (attributes) {
    without(rule.attributes, attributes);
    if (rule.attributes && dataAttributes.value_or(false)) std::erase_if(*rule.attributes, isData);
    if (rule.removeAttributes) std::erase_if(*rule.removeAttributes, [&](const Name& n) { return !has(attributes, n); });
  } else {
    if (rule.attributes) {
      without(rule.attributes, rule.removeAttributes);
      rule.removeAttributes.reset();
      without(rule.attributes, removeAttributes);
    }
    without(rule.removeAttributes, removeAttributes);
  }
  if (!rule.attributes && !rule.removeAttributes) rule.removeAttributes.emplace();
  const auto it = elements->find(name);
  if (it != elements->end() && it->second == rule) return wasReplaced;
  (*elements)[name] = std::move(rule);
  return true;
}

bool SanitizerConfig::removeElement(const Name& name) {
  const bool wasReplaced = drop(replaceElements, name);
  if (elements) return elements->erase(name) > 0 || wasReplaced;
  return removeElements->insert(name).second || wasReplaced;
}

bool SanitizerConfig::replaceElement(const Name& name) {
  if (!isReplaceable(name) || has(replaceElements, name)) return false;
  drop(removeElements, name);
  if (elements) elements->erase(name);
  if (!replaceElements) replaceElements.emplace();
  replaceElements->insert(name);
  return true;
}

bool SanitizerConfig::allowAttribute(const Name& name) {
  if (!attributes) return drop(removeAttributes, name);
  if ((dataAttributes.value_or(false) && isData(name)) || !attributes->insert(name).second) return false;
  if (elements) {
    for (auto& [element, rule] : *elements) drop(rule.attributes, name);
  }
  return true;
}

bool SanitizerConfig::removeAttribute(const Name& name) {
  bool isChanged = attributes ? drop(attributes, name) : removeAttributes->insert(name).second;
  if (!attributes && !isChanged) return false;
  if (!elements) return isChanged;
  for (auto& [element, rule] : *elements) {
    isChanged |= drop(rule.attributes, name);
    drop(rule.removeAttributes, name);
  }
  return isChanged;
}

bool SanitizerConfig::allowInstruction(const std::string& target) {
  return instructions ? instructions->insert(target).second : removeInstructions->erase(target) > 0;
}
bool SanitizerConfig::removeInstruction(const std::string& target) {
  return instructions ? instructions->erase(target) > 0 : removeInstructions->insert(target).second;
}

bool SanitizerConfig::setDataAttributes(bool isAllowed) {
  if (!attributes || dataAttributes == isAllowed) return false;
  dataAttributes = isAllowed;
  if (!isAllowed) return true;
  std::erase_if(*attributes, isData);
  if (elements) {
    for (auto& [element, rule] : *elements) {
      if (rule.attributes) std::erase_if(*rule.attributes, isData);
      if (rule.removeAttributes) std::erase_if(*rule.removeAttributes, isData);
    }
  }
  return true;
}

bool SanitizerConfig::removeUnsafe(const std::unordered_set<std::string>& handlers) {
  bool isChanged = std::exchange(javascriptUrls, false);
  for (const Name& n : {html("base"), html("embed"), html("frame"), html("iframe"), html("object"), html("script"), svg("script"), svg("use")}) {
    isChanged |= removeElement(n);
  }
  for (const std::string& name : handlers) isChanged |= removeAttribute({"", name});
  return isChanged;
}

// ---- Reading a configuration ----

namespace {

// Those that read return false after an exception.
bool readName(VM& vm, Value v, const char* defaultUri, Name& out);

template <typename F>
bool readList(VM& vm, Value v, F read) {
  if (!v.isObject()) return vm.throwTypeError("this has to be a list"), false;
  return iterate(vm, v, read);
}

bool readNames(VM& vm, Value v, const char* defaultUri, std::optional<Names>& out, bool& isRepeated) {
  if (v.isUndefined()) return true;
  out.emplace();
  return readList(vm, v, [&](Value item) {
    Name n;
    if (!readName(vm, item, defaultUri, n)) return false;
    isRepeated |= !out->insert(std::move(n)).second;
    return true;
  });
}

bool readText(VM& vm, Value v, const char* key, std::string& out) {
  if (v.isObject()) {
    v = member(vm, v, key);
    if (vm.hasException()) return false;
    if (v.isUndefined()) return vm.throwTypeError(std::string("there is no '") + key + "'"), false;
  } else if (v.isNullish()) {
    return vm.throwTypeError(std::string("there is no '") + key + "'"), false;
  }
  out = toText(vm, v);
  return !vm.hasException();
}

bool readRule(VM& vm, Value v, Rule& out, bool& isRepeated) {
  if (!v.isObject()) return true;
  const Value keep = member(vm, v, "attributes");
  if (vm.hasException() || !readNames(vm, keep, "", out.attributes, isRepeated)) return false;
  const Value remove = member(vm, v, "removeAttributes");
  return !vm.hasException() && readNames(vm, remove, "", out.removeAttributes, isRepeated);
}

bool readName(VM& vm, Value v, const char* defaultUri, Name& out) {
  if (!readText(vm, v, "name", out.name)) return false;
  out.uri = defaultUri;
  if (!v.isObject()) return true;
  const Value uri = member(vm, v, "namespace");
  if (vm.hasException() || uri.isUndefined()) return !vm.hasException();
  out.uri = uri.isNull() ? "" : toText(vm, uri);
  return !vm.hasException();
}

bool readTargets(VM& vm, Value v, std::optional<std::set<std::string>>& out, bool& isRepeated) {
  if (v.isUndefined()) return true;
  out.emplace();
  return readList(vm, v, [&](Value item) {
    std::string target;
    if (!readText(vm, item, "target", target)) return false;
    isRepeated |= !out->insert(std::move(target)).second;
    return true;
  });
}

const char* problemOf(const SanitizerConfig& c, bool isRepeated) {
  if (isRepeated) return "something is listed twice";
  if (c.elements && c.removeElements) return "'elements' and 'removeElements' exclude each other";
  if (c.attributes && c.removeAttributes) return "'attributes' and 'removeAttributes' exclude each other";
  if (c.instructions && c.removeInstructions) return "'processingInstructions' and 'removeProcessingInstructions' exclude each other";
  if (c.replaceElements) {
    for (const Name& n : *c.replaceElements) {
      if (!isReplaceable(n)) return "this element cannot be replaced by its children";
      if (has(c.removeElements, n) || (c.elements && c.elements->contains(n))) return "an element cannot be both replaced and in another list";
    }
  }
  if (!c.attributes && c.dataAttributes) return "'dataAttributes' needs 'attributes'";
  const bool isDataAllowed = c.dataAttributes.value_or(false);
  const auto hasData = [](const std::optional<Names>& list) { return list && std::any_of(list->begin(), list->end(), isData); };
  if (isDataAllowed && hasData(c.attributes)) return "all data attributes are allowed already";
  if (!c.elements) return nullptr;
  for (const auto& [name, rule] : *c.elements) {
    if (c.attributes) {
      if (overlaps(rule.attributes, c.attributes)) return "an attribute of an element is allowed for all already";
      if (rule.removeAttributes && !std::includes(c.attributes->begin(), c.attributes->end(), rule.removeAttributes->begin(), rule.removeAttributes->end())) {
        return "an attribute that is removed from an element is not allowed anyway";
      }
      if (isDataAllowed && hasData(rule.attributes)) return "all data attributes are allowed already";
    } else {
      if (rule.attributes && rule.removeAttributes) return "'attributes' and 'removeAttributes' of an element exclude each other";
      if (overlaps(rule.attributes, c.removeAttributes) || overlaps(rule.removeAttributes, c.removeAttributes)) {
        return "an attribute of an element is removed from all already";
      }
    }
  }
  return nullptr;
}

// `isOpen`: what is not mentioned stays.
bool readConfig(VM& vm, Value v, bool isOpen, SanitizerConfig& out) {
  if (!v.isNullish() && !v.isObject()) return vm.throwTypeError("this is no configuration"), false;
  bool isRepeated = false, isRead = true;
  const auto get = [&](const char* name) { return isRead && !vm.hasException() ? member(vm, v, name) : Value(); };
  const auto names = [&](const char* name, const char* uri, std::optional<Names>& list) {
    const Value own = get(name);
    isRead = isRead && !vm.hasException() && readNames(vm, own, uri, list, isRepeated);
  };
  const auto targets = [&](const char* name, std::optional<std::set<std::string>>& list) {
    const Value own = get(name);
    isRead = isRead && !vm.hasException() && readTargets(vm, own, list, isRepeated);
  };
  const auto boolean = [&](const char* name) {
    const Value own = get(name);
    return own.isUndefined() ? std::optional<bool>() : std::optional<bool>(toBoolean(own));
  };
  names("attributes", "", out.attributes);
  out.comments = boolean("comments").value_or(isOpen);
  out.dataAttributes = boolean("dataAttributes");
  const Value elements = get("elements");
  if (isRead && !vm.hasException() && !elements.isUndefined()) {
    out.elements.emplace();
    isRead = readList(vm, elements, [&](Value item) {
      Name n;
      Rule rule;
      if (!readName(vm, item, dom::kHtmlUri.data(), n) || !readRule(vm, item, rule, isRepeated)) return false;
      if (!rule.attributes && !rule.removeAttributes) rule.removeAttributes.emplace();
      isRepeated |= !out.elements->emplace(std::move(n), std::move(rule)).second;
      return true;
    });
  }
  out.javascriptUrls = boolean("javascriptURLs").value_or(isOpen);
  targets("processingInstructions", out.instructions);
  names("removeAttributes", "", out.removeAttributes);
  names("removeElements", dom::kHtmlUri.data(), out.removeElements);
  targets("removeProcessingInstructions", out.removeInstructions);
  names("replaceWithChildrenElements", dom::kHtmlUri.data(), out.replaceElements);
  if (!isRead || vm.hasException()) return false;
  if (!out.elements && !out.removeElements) out.removeElements.emplace();
  if (!out.attributes && !out.removeAttributes) out.removeAttributes.emplace();
  if (!out.instructions && !out.removeInstructions) (isOpen ? out.removeInstructions : out.instructions).emplace();
  if (out.attributes && !out.dataAttributes) out.dataAttributes = isOpen;
  if (const char* problem = problemOf(out, isRepeated)) return vm.throwTypeError(problem), false;
  return true;
}

// The configuration in the options of setHTML() and its relatives.
bool configFrom(Context& c, Value options, bool isSafe, SanitizerConfig& out) {
  VM& vm = c.vm();
  if (!options.isNullish() && !options.isObject()) return vm.throwTypeError("the options are no object"), false;
  const Value own = member(vm, options, "sanitizer");
  if (vm.hasException()) return false;
  if (const auto* s = objectOf<Sanitizer>(c, own, Id::Sanitizer)) {
    out = s->config;
  } else if (own.isUndefined() && !isSafe) {
    if (!readConfig(vm, Value(), true, out)) return false;
  } else if (own.isUndefined()) {
    out = defaultSanitizer();
  } else if (own.isObject() || own.isNull()) {
    if (!readConfig(vm, own, !isSafe, out)) return false;
  } else {
    const std::string preset = toText(vm, own);
    if (vm.hasException()) return false;
    if (preset != "default") return vm.throwTypeError("'" + preset + "' is no sanitizer"), false;
    out = defaultSanitizer();
  }
  if (isSafe) out.removeUnsafe(c.handlerNames());
  return true;
}

// ---- The work ----

bool isJavascriptUrl(const std::string& value) {
  const auto u = url::Url::parse(value);
  return u && u->scheme() == "javascript";
}

// Whether the attribute could lead to a javascript: URL.
bool isJavascript(const dom::Element& e, const Name& attribute, const std::string& value) {
  const bool isLink = attribute.name == "href" && (attribute.uri.empty() || attribute.uri == dom::kXlinkUri);
  const std::string& name = e.name().str();
  switch (e.ns()) {
    case dom::Namespace::Html: {
      if (!attribute.uri.empty()) return false;
      constexpr std::pair<std::string_view, std::string_view> kLeading[] = {
          {"a", "href"}, {"area", "href"}, {"base", "href"}, {"button", "formaction"}, {"form", "action"}, {"iframe", "src"}, {"input", "formaction"}};
      return std::any_of(std::begin(kLeading), std::end(kLeading), [&](const auto& l) { return l.first == name && l.second == attribute.name; }) &&
             isJavascriptUrl(value);
    }
    case dom::Namespace::MathMl: return isLink && isJavascriptUrl(value);
    case dom::Namespace::Svg:
      if (name == "a") return isLink && isJavascriptUrl(value);
      // An animation could set the address of a link later on. Which prefix is that
      // of xlink cannot be known, so none is allowed.
      return attribute.uri.empty() && attribute.name == "attributeName" && (name == "animate" || name == "animateTransform" || name == "set") &&
             value.substr(value.find(':') + 1) == "href";
    case dom::Namespace::Other: break;
  }
  return false;
}

void sanitizeAttributes(dom::Element& e, const SanitizerConfig& c, const Rule* rule) {
  std::vector<std::string> gone;
  for (const dom::Attribute& a : e.attributes()) {
    const Name n{std::string(a.ns()), a.localName().str()};
    bool stays = c.attributes ? c.attributes->contains(n) || (c.dataAttributes.value_or(false) && isData(n)) : !has(c.removeAttributes, n);
    if (rule) {
      if (c.attributes) {
        stays |= has(rule->attributes, n);
      } else if (rule->attributes) {
        stays &= has(rule->attributes, n);
      }
      stays &= !has(rule->removeAttributes, n);
    }
    if (!stays || (!c.javascriptUrls && isJavascript(e, n, a.value))) gone.push_back(a.name.str());
  }
  for (const std::string& name : gone) {
    e.removeAttribute(name);
    if (name != "is" || e.isValue().empty()) continue;
    // Then it is an ordinary one.
    e.setIsValue(Atom());
    if (!dom::isCustomName(e.name().str())) e.customState = dom::CustomState::None;
  }
}

void joinWithPrevious(dom::Node& n) {
  dom::Text* const text = dom::asText(&n);
  dom::Text* const previous = n.previousSibling() ? dom::asText(n.previousSibling()) : nullptr;
  if (!text || !previous) return;
  previous->data += text->data;
  n.remove();
}

}  // namespace

void sanitize(dom::Node& root, const SanitizerConfig& c) {
  // Without recursion, as others decide how deep the tree is. Templates have a tree
  // of their own, which comes later.
  std::vector<dom::Node*> roots{&root};
  while (!roots.empty()) {
    dom::Node* const top = roots.back();
    roots.pop_back();
    const auto after = [&](dom::Node* n) -> dom::Node* {  // the next one that is not in `n`
      for (; n && n != top; n = n->parent()) {
        if (n->nextSibling()) return n->nextSibling();
      }
      return nullptr;
    };
    for (dom::Node* n = top->firstChild(); n;) {
      dom::Element* const e = dom::asElement(n);
      const Name name = e ? Name{std::string(e->nsUri()), e->name().str()} : Name();
      const Rule* rule = nullptr;
      bool stays = true, isReplaced = false;
      if (n->type() == dom::NodeType::Comment) {
        stays = c.comments;
      } else if (n->type() == dom::NodeType::ProcessingInstruction) {
        const std::string& target = static_cast<dom::ProcessingInstruction*>(n)->target;
        stays = c.instructions ? c.instructions->contains(target) : !c.removeInstructions->contains(target);
      } else if (e) {
        if (c.elements) {
          const auto it = c.elements->find(name);
          if (it != c.elements->end()) rule = &it->second;
        }
        isReplaced = has(c.replaceElements, name);
        stays = !isReplaced && (c.elements ? rule != nullptr : !has(c.removeElements, name));
      }
      if (stays) {
        if (e && e->templateContents()) roots.push_back(e->templateContents());
        if (e && e->shadowRoot()) roots.push_back(e->shadowRoot());
        if (e) sanitizeAttributes(*e, c, rule);
        n = n->firstChild() ? n->firstChild() : after(n);
        continue;
      }
      dom::Node& parent = *n->parent();
      dom::Node* const before = n->previousSibling();
      dom::Node* const next = n->nextSibling();
      while (isReplaced && n->firstChild()) {  // they are looked at next
        dom::Node& child = *n->firstChild();
        child.remove();
        parent.insertBefore(child, n);
      }
      n->remove();
      // Text on both sides is one text now, as if there had been nothing between.
      if (next) joinWithPrevious(*next);
      dom::Node* const first = before ? before->nextSibling() : nullptr;
      if (first && first != next) joinWithPrevious(*first);
      n = before ? after(before) : parent.firstChild() ? parent.firstChild() : after(&parent);
    }
  }
}

// ---- What scripts see ----

namespace {

Value nameObject(Context& c, const Name& n) {
  Object* o = c.vm().object();
  put(c, o, "name", c.vm().string(n.name));
  put(c, o, "namespace", n.uri.empty() ? Value::null() : Value(c.vm().string(n.uri)));
  return o;
}
void putNames(Context& c, Object* o, const char* key, const std::optional<Names>& names) {
  if (!names) return;
  Array* list = c.vm().array();
  for (const Name& n : *names) list->push(nameObject(c, n));
  put(c, o, key, list);
}
void putTargets(Context& c, Object* o, const char* key, const std::optional<std::set<std::string>>& targets) {
  if (!targets) return;
  Array* list = c.vm().array();
  for (const std::string& t : *targets) {
    Object* item = c.vm().object();
    put(c, item, "target", c.vm().string(t));
    list->push(item);
  }
  put(c, o, key, list);
}

// Applies `f` to the name that `v` stands for.
template <typename F>
bool change(Context& c, Value v, const char* uri, F f) {
  Name n;
  return readName(c.vm(), v, uri, n) && f(n);
}

// `self` is the element, or the host of the shadow root that gets it.
void setHtml(Context& c, dom::Element& self, dom::Node& to, const std::string& html, Value options, bool isSafe) {
  SanitizerConfig config;
  if (!configFrom(c, options, isSafe, config)) return;
  if (isSafe && self.name() == "script" && (self.ns() == dom::Namespace::Html || self.ns() == dom::Namespace::Svg)) return;
  // In a document where nothing loads or runs, until it is clean.
  dom::Document& inert = c.createDocument();
  inert.quirksMode = self.document().quirksMode;
  dom::Element& around = inert.createElement(self.nsUri(), Atom(), self.name());
  dom::DocumentFragment& f = html::parseFragment(around, html, {.scripting = true, .hasShadows = true});
  sanitize(f, config);
  to.document().adopt(f);
  // What is new comes to life before what it replaces hears that it is gone.
  if (&to != self.templateContents()) Context::of(to).customReactions().upgradeWithin(f);
  to.replaceChildren(&f);
}

dom::Document* parseHtml(Context& c, const std::string& html, Value options, bool isSafe) {
  SanitizerConfig config;
  if (!configFrom(c, options, isSafe, config)) return nullptr;
  dom::Document& d = c.createDocument();
  html::Parser parser(d, {.hasShadows = true});
  parser.write(html);
  parser.finish();
  for (dom::Node* n = &d; n; n = n->next(&d)) {
    if (dom::Element* e = dom::asElement(n)) e->isAlreadyStarted = true;
  }
  sanitize(d, config);
  return &d;
}

}  // namespace

namespace {
dom::Node& contentsOf(dom::Element& e) { return e.templateContents() ? static_cast<dom::Node&>(*e.templateContents()) : e; }
}  // namespace
void Element_setHTML(Context& c, dom::Element& self, const std::string& html, Value options) { setHtml(c, self, contentsOf(self), html, options, true); }
void ShadowRoot_setHTML(Context& c, dom::DocumentFragment& self, const std::string& html, Value options) { setHtml(c, *self.host(), self, html, options, true); }
void ShadowRoot_setHTMLUnsafe(Context& c, dom::DocumentFragment& self, const std::string& html, Value options) { setHtml(c, *self.host(), self, html, options, false); }
void Element_setHTMLUnsafe(Context& c, dom::Element& self, const std::string& html, Value options) { setHtml(c, self, contentsOf(self), html, options, false); }
dom::Document* Document_parseHTML(Context& c, const std::string& html, Value options) { return parseHtml(c, html, options, true); }
dom::Document* Document_parseHTMLUnsafe(Context& c, const std::string& html, Value options) { return parseHtml(c, html, options, false); }

Sanitizer* Sanitizer_new(Context& c, Value config) {
  VM& vm = c.vm();
  auto* s = c.make<Sanitizer>(Id::Sanitizer);
  if (config.isUndefined()) {
    s->config = defaultSanitizer();
  } else if (config.isObject() || config.isNull()) {
    if (!readConfig(vm, config, true, s->config)) return nullptr;
  } else {
    TRY(const std::string preset, toText(vm, config));
    if (preset != "default") return vm.throwTypeError("'" + preset + "' is no sanitizer");
    s->config = defaultSanitizer();
  }
  return s;
}

Value Sanitizer_get(Context& c, Sanitizer& self) {
  const SanitizerConfig& s = self.config;
  Object* o = c.vm().object();
  if (s.elements) {
    Array* list = c.vm().array();
    for (const auto& [name, rule] : *s.elements) {
      const Value e = nameObject(c, name);
      putNames(c, e.asObject(), "attributes", rule.attributes);
      putNames(c, e.asObject(), "removeAttributes", rule.removeAttributes);
      list->push(e);
    }
    put(c, o, "elements", list);
  }
  putNames(c, o, "removeElements", s.removeElements);
  putNames(c, o, "replaceWithChildrenElements", s.replaceElements);
  putTargets(c, o, "processingInstructions", s.instructions);
  putTargets(c, o, "removeProcessingInstructions", s.removeInstructions);
  putNames(c, o, "attributes", s.attributes);
  putNames(c, o, "removeAttributes", s.removeAttributes);
  put(c, o, "comments", s.comments);
  if (s.dataAttributes) put(c, o, "dataAttributes", *s.dataAttributes);
  put(c, o, "javascriptURLs", s.javascriptUrls);
  return o;
}

bool Sanitizer_allowElement(Context& c, Sanitizer& self, Value element) {
  return change(c, element, dom::kHtmlUri.data(), [&](const Name& n) {
    Rule rule;
    bool isRepeated = false;  // which does no harm here
    return readRule(c.vm(), element, rule, isRepeated) && self.config.allowElement(n, std::move(rule));
  });
}
bool Sanitizer_removeElement(Context& c, Sanitizer& self, Value element) {
  return change(c, element, dom::kHtmlUri.data(), [&](const Name& n) { return self.config.removeElement(n); });
}
bool Sanitizer_replaceElementWithChildren(Context& c, Sanitizer& self, Value element) {
  return change(c, element, dom::kHtmlUri.data(), [&](const Name& n) { return self.config.replaceElement(n); });
}
bool Sanitizer_allowAttribute(Context& c, Sanitizer& self, Value attribute) {
  return change(c, attribute, "", [&](const Name& n) { return self.config.allowAttribute(n); });
}
bool Sanitizer_removeAttribute(Context& c, Sanitizer& self, Value attribute) {
  return change(c, attribute, "", [&](const Name& n) { return self.config.removeAttribute(n); });
}
bool Sanitizer_allowProcessingInstruction(Context& c, Sanitizer& self, Value target) {
  std::string t;
  return readText(c.vm(), target, "target", t) && self.config.allowInstruction(t);
}
bool Sanitizer_removeProcessingInstruction(Context& c, Sanitizer& self, Value target) {
  std::string t;
  return readText(c.vm(), target, "target", t) && self.config.removeInstruction(t);
}
bool Sanitizer_setComments(Context&, Sanitizer& self, bool isAllowed) { return std::exchange(self.config.comments, isAllowed) != isAllowed; }
bool Sanitizer_setDataAttributes(Context&, Sanitizer& self, bool isAllowed) { return self.config.setDataAttributes(isAllowed); }
bool Sanitizer_setJavascriptURLs(Context&, Sanitizer& self, bool isAllowed) { return std::exchange(self.config.javascriptUrls, isAllowed) != isAllowed; }
bool Sanitizer_removeUnsafe(Context& c, Sanitizer& self) { return self.config.removeUnsafe(c.handlerNames()); }

}  // namespace twb::bindings
