#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"
#include "css/media.h"
#include "css/rule_text.h"
#include "css/rule_tree.h"

// Stylesheets and their rules as scripts see them.
namespace twb::bindings {

using namespace js;
using css::RuleNode;
using css::SheetModel;
using Kind = RuleNode::Kind;

// ---- What refers to what ----

void StyleDeclaration::trace(Tracer& t) {
  Exotic::trace(t);
  t.visit(owner);
  t.visit(rule);
}
void RuleList::trace(Tracer& t) {
  Exotic::trace(t);
  t.visit(sheet);
  t.visit(parent);
  for (const RuleObject* r : objects) t.visit(r);
}
void SheetObject::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(owner);
  t.visit(import);
  t.visit(rules);
  t.visit(media);
}
void RuleObject::trace(Tracer& t) {
  Exotic::trace(t);
  t.visit(sheet);
  t.visit(parent);
  t.visit(rules);
  t.visit(style);
  t.visit(media);
  t.visit(imported);
}
void MediaListObject::trace(Tracer& t) {
  Exotic::trace(t);
  t.visit(sheet);
  t.visit(rule);
}

namespace {

constexpr const char* kAdopted = "adoptedStyleSheets";

Id idOf(Kind k) {
  switch (k) {
    case Kind::Sheet:
    case Kind::Style: return Id::CSSStyleRule;
    case Kind::Declarations: return Id::CSSNestedDeclarations;
    case Kind::Import: return Id::CSSImportRule;
    case Kind::Namespace: return Id::CSSNamespaceRule;
    case Kind::Media: return Id::CSSMediaRule;
    case Kind::Supports: return Id::CSSSupportsRule;
    case Kind::LayerBlock: return Id::CSSLayerBlockRule;
    case Kind::Layers: return Id::CSSLayerStatementRule;
    case Kind::FontFace: return Id::CSSFontFaceRule;
    case Kind::Keyframes: return Id::CSSKeyframesRule;
    case Kind::Keyframe: return Id::CSSKeyframeRule;
    case Kind::Property: return Id::CSSPropertyRule;
  }
  return Id::CSSRule;
}

// Null, with an exception, if the page may not see what is in it.
RuleList* rulesOf(Context& c, SheetObject& s) {
  if (!s.model->isReadable) {
    domError(c, "SecurityError", "the stylesheet is of another origin");
    return nullptr;
  }
  if (!s.rules) s.rules = c.make<RuleList>(Id::CSSRuleList, s.model->tree(), &s, nullptr);
  return s.rules;
}
RuleList* rulesOf(Context& c, RuleObject& r) {
  if (!r.rules) r.rules = c.make<RuleList>(Id::CSSRuleList, r.node, r.sheet, &r);
  return r.rules;
}
RuleObject* ruleAt(Context& c, RuleList& list, size_t i) {
  if (!list.objects[i]) {
    const auto& node = list.node->rules()[i];
    auto* made = c.make<RuleObject>(idOf(node->kind), node, list.sheet, list.parent);
    list.objects[i] = made;
  }
  return list.objects[i];
}
void detach(RuleList& list, size_t i) {
  if (RuleObject* r = list.objects[i]) r->sheet = nullptr, r->parent = nullptr;
}

uint32_t insertRule(Context& c, RuleList& list, const std::string& text, uint32_t index) {
  RuleNode& node = *list.node;
  const auto& rules = node.rules();
  const auto fail = [&](const char* name, const std::string& message) {
    domError(c, name, message);
    return 0u;
  };
  if (index > rules.size()) return fail("IndexSizeError", "there are only " + std::to_string(rules.size()) + " rules");
  auto rule = RuleNode::parseRule(text, node);
  if (!rule && node.isWithin(Kind::Style)) rule = RuleNode::parseDeclarations(text);
  if (!rule) return fail("SyntaxError", "'" + text.substr(0, 200) + "' is not a valid rule");
  const auto rank = [](const RuleNode& r) { return r.kind == Kind::Import ? 0 : r.kind == Kind::Namespace ? 1 : 2; };
  if (rule->kind == Kind::Import && list.sheet && list.sheet->maker) return fail("SyntaxError", "constructed stylesheets cannot import others");
  if (node.kind != Kind::Sheet && rank(*rule) < 2) return fail("HierarchyRequestError", "this rule must be at the top of a stylesheet");
  for (size_t i = 0; i < rules.size(); ++i) {
    if (rules[i]->kind == Kind::Layers || rule->kind == Kind::Layers) continue;
    if (i < index ? rank(*rules[i]) > rank(*rule) : rank(*rules[i]) < rank(*rule)) {
      return fail("HierarchyRequestError", "the rule cannot be in this place");
    }
  }
  if (rule->kind == Kind::Namespace && std::any_of(rules.begin(), rules.end(), [&](const auto& r) { return rank(*r) == 2; })) {
    return fail("InvalidStateError", "there are other rules already");
  }
  node.insert(index, std::move(rule));
  list.objects.insert(list.objects.begin() + index, nullptr);
  c.client().sheetChanged();
  return index;
}

void deleteRule(Context& c, RuleList& list, uint32_t index) {
  const auto& rules = list.node->rules();
  if (index >= rules.size()) return domError(c, "IndexSizeError", "there are only " + std::to_string(rules.size()) + " rules");
  if (rules[index]->kind == Kind::Namespace &&
      std::any_of(rules.begin(), rules.end(), [](const auto& r) { return r->kind != Kind::Namespace && r->kind != Kind::Import; })) {
    return domError(c, "InvalidStateError", "there are other rules, which may use it");
  }
  detach(list, index);
  list.objects.erase(list.objects.begin() + index);
  list.node->remove(index);
  c.client().sheetChanged();
}

StyleDeclaration* styleOf(Context& c, RuleObject& r) {
  if (!r.style) r.style = c.make<StyleDeclaration>(Id::CSSStyleDeclaration, r);
  return r.style;
}
MediaListObject* mediaOf(Context& c, RuleObject& r) {
  if (!r.media) r.media = c.make<MediaListObject>(Id::MediaList, nullptr, &r);
  return r.media;
}

std::string mediaTextOf(const MediaListObject& m) {
  if (m.rule) return m.rule->node->kind == Kind::Import ? m.rule->node->media : m.rule->node->prelude();
  if (m.sheet->import) return m.sheet->import->node->media;
  if (m.sheet->model->media) return css::mediaText(*m.sheet->model->media);
  const dom::Element* e = m.sheet->owner ? dom::asElement(m.sheet->owner->node) : nullptr;
  return e ? css::mediaText(e->attributeOrEmpty("media")) : "";
}
void setMediaText(Context& c, MediaListObject& m, const std::string& text) {
  RuleObject* const rule = m.rule ? m.rule : m.sheet->import;
  if (!rule) {
    m.sheet->model->media = text;
  } else if (rule->node->kind == Kind::Import) {
    rule->node->setMedia(css::mediaText(text));
  } else {
    rule->node->setPrelude(text);
  }
  c.client().sheetChanged();
}
void setMedia(Context& c, MediaListObject& m, const std::vector<std::string>& queries) {
  std::string all;
  for (const std::string& q : queries) all += (all.empty() ? "" : ", ") + q;
  setMediaText(c, m, all);
}

SheetObject* sheetOf(Context& c, dom::Element& e) {
  const auto model = c.client().sheetOf(e);
  NodeWrapper* const w = c.wrap(e);
  const auto part = std::find_if(w->parts.begin(), w->parts.end(), [](const auto& p) { return p.first == std::string_view("sheet"); });
  if (part != w->parts.end()) {
    auto* const known = static_cast<SheetObject*>(part->second);
    if (known->model == model) return known;
    w->parts.erase(part);
    known->owner = nullptr;
  }
  if (!model) return nullptr;
  auto* const made = c.make<SheetObject>(Id::CSSStyleSheet, model);
  made->owner = w;
  w->parts.emplace_back("sheet", made);
  return made;
}

// Whether a script may replace all of it.
bool isConstructed(Context& c, const SheetObject& s) {
  if (!s.maker) domError(c, "NotAllowedError", "only constructed stylesheets can be replaced");
  return s.maker != nullptr;
}
void replaceAll(Context& c, SheetObject& s, const std::string& text) {
  if (s.rules) {
    for (size_t i = 0; i < s.rules->objects.size(); ++i) detach(*s.rules, i);
  }
  s.model->replace(text);
  if (s.rules) s.rules->objects.assign(s.model->root().rules().size(), nullptr);
  c.client().sheetChanged();
}

}  // namespace

// ---- Media ----

uint32_t MediaListObject::size(Context&) { return static_cast<uint32_t>(css::mediaTexts(mediaTextOf(*this)).size()); }
Value MediaListObject::at(Context& c, uint32_t i) { return c.vm().string(css::mediaTexts(mediaTextOf(*this))[i]); }
std::string MediaList_mediaText(Context&, MediaListObject& self) { return mediaTextOf(self); }
void MediaList_set_mediaText(Context& c, MediaListObject& self, const std::string& value) { setMediaText(c, self, value); }
uint32_t MediaList_length(Context& c, MediaListObject& self) { return self.size(c); }
std::optional<std::string> MediaList_item(Context&, MediaListObject& self, uint32_t index) {
  const auto all = css::mediaTexts(mediaTextOf(self));
  return index < all.size() ? std::optional(all[index]) : std::nullopt;
}
void MediaList_appendMedium(Context& c, MediaListObject& self, const std::string& medium) {
  const auto added = css::mediaTexts(medium);
  auto all = css::mediaTexts(mediaTextOf(self));
  if (added.size() != 1 || std::find(all.begin(), all.end(), added[0]) != all.end()) return;
  all.push_back(added[0]);
  setMedia(c, self, all);
}
void MediaList_deleteMedium(Context& c, MediaListObject& self, const std::string& medium) {
  const auto gone = css::mediaTexts(medium);
  auto all = css::mediaTexts(mediaTextOf(self));
  if (gone.size() != 1) return;
  if (std::erase(all, gone[0]) == 0) return domError(c, "NotFoundError", "'" + medium + "' is not in the list");
  setMedia(c, self, all);
}

// ---- Sheets ----

std::string StyleSheet_type(Context&, SheetObject&) { return "text/css"; }
std::optional<std::string> StyleSheet_href(Context&, SheetObject& self) {
  return self.model->href.empty() ? std::nullopt : std::optional(self.model->href);
}
dom::Element* StyleSheet_ownerNode(Context& c, SheetObject& self) {
  // It may have another one by now.
  dom::Element* const e = self.owner ? dom::asElement(self.owner->node) : nullptr;
  return e && sheetOf(c, *e) == &self ? e : nullptr;
}
SheetObject* StyleSheet_parentStyleSheet(Context&, SheetObject& self) { return self.import ? self.import->sheet : nullptr; }
std::optional<std::string> StyleSheet_title(Context& c, SheetObject& self) {
  const dom::Element* e = StyleSheet_ownerNode(c, self);
  const std::string* title = e ? e->attribute("title") : nullptr;
  return title && !title->empty() ? std::optional(*title) : std::nullopt;
}
MediaListObject* StyleSheet_media(Context& c, SheetObject& self) {
  if (!self.media) self.media = c.make<MediaListObject>(Id::MediaList, &self, nullptr);
  return self.media;
}
bool StyleSheet_disabled(Context&, SheetObject& self) { return self.model->isDisabled; }
void StyleSheet_set_disabled(Context& c, SheetObject& self, bool value) {
  if (std::exchange(self.model->isDisabled, value) != value) c.client().sheetChanged();
}

SheetObject* CSSStyleSheet_new(Context& c, Value options) {
  VM& vm = c.vm();
  url::Url base = c.baseUrl();
  const Value address = member(vm, options, "baseURL");
  if (!vm.hasException() && !address.isUndefined()) {
    const std::string s = toText(vm, address);
    const auto parsed = vm.hasException() ? std::nullopt : c.resolve(s);
    if (!vm.hasException() && !parsed) domError(c, "NotAllowedError", "'" + s + "' is no valid address");
    if (parsed) base = *parsed;
  }
  if (vm.hasException()) return nullptr;
  auto model = std::make_shared<SheetModel>(nullptr, [base](std::string_view u) {
    const auto parsed = url::Url::parse(u, &base);
    return parsed ? parsed->href() : std::string();
  });
  if (const Value media = member(vm, options, "media"); !vm.hasException() && !media.isUndefined()) {
    const auto* list = objectOf<MediaListObject>(c, media, Id::MediaList);
    model->media = list ? mediaTextOf(*list) : toText(vm, media);
  }
  if (vm.hasException()) return nullptr;
  model->isDisabled = toBoolean(member(vm, options, "disabled"));
  if (vm.hasException()) return nullptr;
  auto* const s = c.make<SheetObject>(Id::CSSStyleSheet, std::move(model));
  s->maker = &c;
  return s;
}
RuleObject* CSSStyleSheet_ownerRule(Context&, SheetObject& self) { return self.import; }
RuleList* CSSStyleSheet_cssRules(Context& c, SheetObject& self) { return rulesOf(c, self); }
RuleList* CSSStyleSheet_rules(Context& c, SheetObject& self) { return rulesOf(c, self); }
uint32_t CSSStyleSheet_insertRule(Context& c, SheetObject& self, const std::string& rule, uint32_t index) {
  RuleList* const list = rulesOf(c, self);
  return list ? insertRule(c, *list, rule, index) : 0;
}
void CSSStyleSheet_deleteRule(Context& c, SheetObject& self, uint32_t index) {
  if (RuleList* const list = rulesOf(c, self)) deleteRule(c, *list, index);
}
int32_t CSSStyleSheet_addRule(Context& c, SheetObject& self, const std::string& selector, const std::string& style,
                              const std::optional<uint32_t>& index) {
  if (RuleList* const list = rulesOf(c, self)) insertRule(c, *list, selector + " { " + style + " }", index.value_or(list->size(c)));
  return -1;
}
void CSSStyleSheet_removeRule(Context& c, SheetObject& self, uint32_t index) { CSSStyleSheet_deleteRule(c, self, index); }
Value CSSStyleSheet_replace(Context& c, SheetObject& self, const std::string& text) {
  if (!isConstructed(c, self)) return {};  // which rejects the promise
  replaceAll(c, self, text);
  PromiseObject* const p = newPromise(c.vm());
  resolvePromise(c.vm(), p, &self);
  return p;
}
void CSSStyleSheet_replaceSync(Context& c, SheetObject& self, const std::string& text) {
  if (isConstructed(c, self)) replaceAll(c, self, text);
}

SheetObject* LinkStyle_sheet(Context& c, dom::Element& self) { return sheetOf(c, self); }
bool HTMLStyleElement_disabled(Context& c, dom::Element& self) {
  const SheetObject* s = sheetOf(c, self);
  return s && s->model->isDisabled;
}
void HTMLStyleElement_set_disabled(Context& c, dom::Element& self, bool value) {
  if (SheetObject* s = sheetOf(c, self)) StyleSheet_set_disabled(c, *s, value);
}

// ---- Those of the document ----

std::vector<dom::Element*> SheetList::owners(Context& c) const {
  return c.client().sheetOwners(shadow ? static_cast<const dom::DocumentFragment*>(shadow->node) : nullptr);
}
uint32_t SheetList::size(Context& c) { return isEmpty ? 0 : static_cast<uint32_t>(owners(c).size()); }
Value SheetList::at(Context& c, uint32_t i) { return toJs(c, StyleSheetList_item(c, *this, i)); }
uint32_t StyleSheetList_length(Context& c, SheetList& self) { return self.size(c); }
SheetObject* StyleSheetList_item(Context& c, SheetList& self, uint32_t index) {
  if (self.isEmpty) return nullptr;
  const auto all = self.owners(c);
  return index < all.size() ? sheetOf(c, *all[index]) : nullptr;
}
SheetList* ShadowRoot_styleSheets(Context& c, dom::DocumentFragment& self) {
  return c.part(self, "styleSheets", [&] { return c.make<SheetList>(Id::StyleSheetList, &self.document() != &c.document(), c.wrap(self)); });
}
SheetList* Document_styleSheets(Context& c, dom::Document& self) {
  // Other documents are never shown.
  const bool isShown = &self == &c.document();
  return c.single(isShown ? "styleSheets" : "noStyleSheets", [&] { return c.make<SheetList>(Id::StyleSheetList, !isShown); });
}

namespace {
// The array of those that a document or shadow root uses. Scripts may also change it
// by themselves, which is noticed later.
Array* adoptedOf(Context& c, dom::Node& root) {
  const auto makeArray = [&] { return c.vm().array(); };
  return dom::asShadowRoot(&root) ? c.part(root, kAdopted, makeArray) : c.single(kAdopted, makeArray);
}
}  // namespace

Adopted Context::adoptedSheets() {
  Adopted out;
  const auto add = [&](const dom::DocumentFragment* shadow, const Array& list) {
    if (list.length() == 0) return;
    auto& models = out.emplace_back(shadow, std::vector<std::shared_ptr<SheetModel>>()).second;
    for (const Value& v : list.elements()) {
      if (const auto* s = objectOf<SheetObject>(*this, v, Id::CSSStyleSheet); s && s->maker) models.push_back(s->model);
    }
  };
  if (const auto* list = static_cast<const Array*>(findSingle(kAdopted))) add(nullptr, *list);
  for (dom::DocumentFragment* f : adopting_) {
    if (&f->document() == &document_ && f->isConnected()) add(f, *adoptedOf(*this, *f));
  }
  return out;
}
void Context::setAdopted(dom::Node& root, Value value) {
  Context& c = *this;
  ValueList sheets(vm_);
  const bool isValid = iterate(vm_, value, [&](Value v) {
    const auto* s = objectOf<SheetObject>(c, v, Id::CSSStyleSheet);
    if (!s) return typeError(c, "this is no CSSStyleSheet"), false;
    if (s->maker != &c) return domError(c, "NotAllowedError", "the stylesheet was not constructed for this document"), false;
    sheets.push(v);
    return true;
  });
  if (!isValid || &root.document() != &document_) return;
  Array* const list = adoptedOf(c, root);
  list->setLength(vm_, 0);
  for (size_t i = 0; i < sheets.size(); ++i) list->push(sheets[i]);
  if (dom::DocumentFragment* shadow = dom::asShadowRoot(&root)) adopting_.insert(shadow);
  client_->sheetChanged();
}
Value Document_adoptedStyleSheets(Context& c, dom::Document& self) { return &self == &c.document() ? adoptedOf(c, self) : c.vm().array(); }
void Document_set_adoptedStyleSheets(Context& c, dom::Document& self, Value value) { c.setAdopted(self, value); }
Value ShadowRoot_adoptedStyleSheets(Context& c, dom::DocumentFragment& self) {
  if (&self.document() != &c.document()) return c.vm().array();
  c.watchAdopted(self);
  return adoptedOf(c, self);
}
void ShadowRoot_set_adoptedStyleSheets(Context& c, dom::DocumentFragment& self, Value value) { c.setAdopted(self, value); }

// ---- Rules ----

Value RuleList::at(Context& c, uint32_t i) { return toJs(c, ruleAt(c, *this, i)); }
uint32_t CSSRuleList_length(Context& c, RuleList& self) { return self.size(c); }
RuleObject* CSSRuleList_item(Context& c, RuleList& self, uint32_t index) { return index < self.objects.size() ? ruleAt(c, self, index) : nullptr; }

uint32_t RuleObject::size(Context&) { return static_cast<uint32_t>(node->rules().size()); }
Value RuleObject::at(Context& c, uint32_t i) { return rulesOf(c, *this)->at(c, i); }

uint32_t CSSRule_type(Context&, RuleObject& self) {
  switch (self.node->kind) {
    case Kind::Style: return 1;
    case Kind::Import: return 3;
    case Kind::Media: return 4;
    case Kind::FontFace: return 5;
    case Kind::Keyframes: return 7;
    case Kind::Keyframe: return 8;
    case Kind::Namespace: return 10;
    case Kind::Supports: return 12;
    default: return 0;
  }
}
std::string CSSRule_cssText(Context&, RuleObject& self) { return self.node->text(); }
void CSSRule_set_cssText(Context&, RuleObject&, const std::string&) {}  // as the standard has it
RuleObject* CSSRule_parentRule(Context&, RuleObject& self) { return self.parent; }
SheetObject* CSSRule_parentStyleSheet(Context&, RuleObject& self) { return self.sheet; }

RuleList* CSSGroupingRule_cssRules(Context& c, RuleObject& self) { return rulesOf(c, self); }
uint32_t CSSGroupingRule_insertRule(Context& c, RuleObject& self, const std::string& rule, uint32_t index) {
  return insertRule(c, *rulesOf(c, self), rule, index);
}
void CSSGroupingRule_deleteRule(Context& c, RuleObject& self, uint32_t index) { deleteRule(c, *rulesOf(c, self), index); }

std::string CSSStyleRule_selectorText(Context&, RuleObject& self) { return self.node->prelude(); }
void CSSStyleRule_set_selectorText(Context& c, RuleObject& self, const std::string& value) {
  if (self.node->setPrelude(value)) c.client().sheetChanged();
}
StyleDeclaration* CSSStyleRule_style(Context& c, RuleObject& self) { return styleOf(c, self); }
StyleDeclaration* CSSNestedDeclarations_style(Context& c, RuleObject& self) { return styleOf(c, self); }
StyleDeclaration* CSSFontFaceRule_style(Context& c, RuleObject& self) { return styleOf(c, self); }

std::string CSSPropertyRule_name(Context&, RuleObject& self) { return self.node->prelude(); }
std::string CSSPropertyRule_syntax(Context&, RuleObject& self) { return self.node->property()->syntaxText; }
bool CSSPropertyRule_inherits(Context&, RuleObject& self) { return self.node->property()->inherits; }
std::optional<std::string> CSSPropertyRule_initialValue(Context&, RuleObject& self) {
  const css::PropertyRule& p = *self.node->property();
  return p.initial ? std::optional(p.initialText) : std::nullopt;
}

std::string CSSConditionRule_conditionText(Context&, RuleObject& self) { return self.node->prelude(); }
MediaListObject* CSSMediaRule_media(Context& c, RuleObject& self) { return mediaOf(c, self); }
bool CSSMediaRule_matches(Context& c, RuleObject& self) { return self.sheet && c.client().matchesMedia(self.node->prelude()); }
bool CSSSupportsRule_matches(Context&, RuleObject& self) { return css::supports(self.node->prelude()); }

std::string CSSLayerBlockRule_name(Context&, RuleObject& self) { return self.node->prelude(); }
Value CSSLayerStatementRule_nameList(Context& c, RuleObject& self) {
  std::vector<std::string> names;
  const std::string& all = self.node->prelude();
  for (size_t at = 0; at < all.size();) {
    const size_t end = std::min(all.find(", ", at), all.size());
    names.push_back(all.substr(at, end - at));
    at = end + 2;
  }
  return toArray(c, names);
}

std::string CSSImportRule_href(Context&, RuleObject& self) { return self.node->url; }
MediaListObject* CSSImportRule_media(Context& c, RuleObject& self) { return mediaOf(c, self); }
std::optional<std::string> CSSImportRule_layerName(Context&, RuleObject& self) { return self.node->layer; }
std::optional<std::string> CSSImportRule_supportsText(Context&, RuleObject& self) { return self.node->supports; }
SheetObject* CSSImportRule_styleSheet(Context& c, RuleObject& self) {
  if (!self.sheet) return nullptr;
  auto model = c.client().importedSheet(*self.sheet->model, self.node->url);
  if (!model) return nullptr;
  if (!self.imported || self.imported->model != model) {
    self.imported = c.make<SheetObject>(Id::CSSStyleSheet, std::move(model));
    self.imported->import = &self;
  }
  return self.imported;
}

std::string CSSNamespaceRule_namespaceURI(Context&, RuleObject& self) { return self.node->url; }
std::string CSSNamespaceRule_prefix(Context&, RuleObject& self) { return self.node->prefix; }

std::string CSSKeyframesRule_name(Context&, RuleObject& self) { return self.node->prelude(); }
void CSSKeyframesRule_set_name(Context& c, RuleObject& self, const std::string& value) {
  if (self.node->setPrelude(value)) c.client().sheetChanged();
}
RuleList* CSSKeyframesRule_cssRules(Context& c, RuleObject& self) { return rulesOf(c, self); }
uint32_t CSSKeyframesRule_length(Context& c, RuleObject& self) { return self.size(c); }
RuleObject* CSSKeyframesRule_findRule(Context& c, RuleObject& self, const std::string& select) {
  const auto wanted = RuleNode::parseRule(select + "{}", *self.node);
  const auto& rules = self.node->rules();
  for (size_t i = rules.size(); wanted && i-- > 0;) {
    if (rules[i]->prelude() == wanted->prelude()) return ruleAt(c, *rulesOf(c, self), i);
  }
  return nullptr;
}
void CSSKeyframesRule_appendRule(Context& c, RuleObject& self, const std::string& rule) {
  if (RuleNode::parseRule(rule, *self.node)) insertRule(c, *rulesOf(c, self), rule, self.size(c));
}
void CSSKeyframesRule_deleteRule(Context& c, RuleObject& self, const std::string& select) {
  const RuleObject* found = CSSKeyframesRule_findRule(c, self, select);
  if (!found) return;
  const auto& all = self.rules->objects;
  deleteRule(c, *self.rules, static_cast<uint32_t>(std::find(all.begin(), all.end(), found) - all.begin()));
}
std::string CSSKeyframeRule_keyText(Context&, RuleObject& self) { return self.node->prelude(); }
void CSSKeyframeRule_set_keyText(Context& c, RuleObject& self, const std::string& value) {
  if (!self.node->setPrelude(value)) return domError(c, "SyntaxError", "'" + value + "' is no valid key");
  c.client().sheetChanged();
}
StyleDeclaration* CSSKeyframeRule_style(Context& c, RuleObject& self) { return styleOf(c, self); }

}  // namespace twb::bindings
