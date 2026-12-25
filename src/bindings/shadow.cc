#include <algorithm>

#include "bindings/custom_elements.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "html/serialize.h"

// Shadow roots and slots, as scripts see them.
namespace twb::bindings {

using namespace js;
using dom::DocumentFragment;
using dom::Element;
using dom::Node;

DocumentFragment* Element_attachShadow(Context& c, Element& self, Value init) {
  VM& vm = c.vm();
  if (!init.isObject()) return vm.throwTypeError("the options are no object");
  TRY(const Value mode, member(vm, init, "mode"));
  if (mode.isUndefined()) return vm.throwTypeError("the mode is missing");
  TRY(const std::string modeName, toText(vm, mode));
  if (modeName != "open" && modeName != "closed") return vm.throwTypeError("'" + modeName + "' is no mode of a shadow root");
  TRY(const Value slots, member(vm, init, "slotAssignment"));
  TRY(const std::string slotsName, slots.isUndefined() ? std::string("named") : toText(vm, slots));
  if (slotsName != "named" && slotsName != "manual") return vm.throwTypeError("'" + slotsName + "' is no way to assign slots");
  dom::ShadowInit s{.isOpen = modeName == "open", .isManual = slotsName == "manual"};
  for (const auto& [name, to] : {std::pair("delegatesFocus", &s.delegatesFocus), std::pair("clonable", &s.isClonable), std::pair("serializable", &s.isSerializable)}) {
    TRY(const Value v, member(vm, init, name));
    *to = toBoolean(v);
  }
  if (!dom::canHaveShadow(self)) return c.throwDom("NotSupportedError", "<" + self.name().str() + "> cannot have a shadow root");
  if (const CustomRegistry* r = c.customElements()) {
    const auto it = r->byName.find(self.isValue().empty() ? self.name().str() : self.isValue().str());
    if (it != r->byName.end() && it->second->disablesShadow) return c.throwDom("NotSupportedError", "the definition of the element does not allow this");
  }
  if (DocumentFragment* old = self.shadowRoot()) {
    if (!old->isDeclarative || old->init().isOpen != s.isOpen) return c.throwDom("NotSupportedError", "the element has a shadow root already");
    old->replaceChildren(nullptr);
    old->isDeclarative = false;
    return old;
  }
  DocumentFragment& made = self.attachShadow(s);
  made.isAvailableToInternals = self.customState == dom::CustomState::Custom || self.customState == dom::CustomState::Failed;
  if (&self.document() == &c.document()) c.domChanged();
  return &made;
}
DocumentFragment* Element_shadowRoot(Context&, Element& self) {
  DocumentFragment* const f = self.shadowRoot();
  return f && f->init().isOpen ? f : nullptr;
}
DOMTokenList* Element_part(Context& c, Element& self) { return tokenList(c, self, "part"); }

namespace {
std::string htmlWith(Context& c, const Node& n, Value options) {
  VM& vm = c.vm();
  html::ShadowsToWrite shadows;
  TRY(const Value all, member(vm, options, "serializableShadowRoots"));
  shadows.isAnySerializable = toBoolean(all);
  TRY(const Value those, member(vm, options, "shadowRoots"));
  if (!those.isUndefined()) {
    iterate(vm, those, [&](Value v) {
      const auto* f = objectOf<DocumentFragment>(c, v, Id::ShadowRoot);
      if (!f) return typeError(c, "this is no shadow root"), false;
      shadows.those.push_back(f);
      return true;
    });
    if (vm.hasException()) return {};
  }
  return html::serialize(n, false, shadows);
}
}  // namespace
std::string Element_getHTML(Context& c, Element& self, Value options) { return htmlWith(c, self, options); }
std::string ShadowRoot_getHTML(Context& c, DocumentFragment& self, Value options) { return htmlWith(c, self, options); }

// ---- Slots ----

Element* Slottable_assignedSlot(Context&, Node& self) {
  Element* const slot = self.assignedSlot();
  return slot && slot->shadowTree()->init().isOpen ? slot : nullptr;
}

namespace {
// With `flatten`, slots among them are replaced by what they show in turn.
std::vector<Node*> assigned(Context& c, const Element& slot, Value options, bool onlyElements) {
  VM& vm = c.vm();
  TRY(const Value flatten, member(vm, options, "flatten"));
  std::vector<Node*> out;
  const auto add = [&](Node* n) {
    if (!onlyElements || dom::asElement(n)) out.push_back(n);
  };
  if (!toBoolean(flatten)) {
    for (Node* n : slot.assignedNodes()) add(n);
    return out;
  }
  if (!slot.shadowTree()) return out;
  std::vector<Node*> stack;  // the next one last
  const auto open = [&](const Element& e) {
    const size_t from = stack.size();
    if (const auto nodes = e.assignedNodes(); !nodes.empty()) {
      stack.insert(stack.end(), nodes.begin(), nodes.end());
    } else {
      for (Node* n = e.firstChild(); n; n = n->nextSibling()) {
        if (dom::asElement(n) || dom::asText(n)) stack.push_back(n);
      }
    }
    std::reverse(stack.begin() + static_cast<std::ptrdiff_t>(from), stack.end());
  };
  open(slot);
  while (!stack.empty()) {
    Node* const n = stack.back();
    stack.pop_back();
    const Element* const e = dom::asElement(n);
    if (e && e->isHtml("slot") && e->shadowTree()) {
      open(*e);
    } else {
      add(n);
    }
  }
  return out;
}
Value arrayOf(Context& c, const std::vector<Node*>& nodes) {
  Array* const out = c.vm().array();
  for (const Node* n : nodes) out->push(toJs(c, n));
  return out;
}
}  // namespace
Value HTMLSlotElement_assignedNodes(Context& c, Element& self, Value options) { return arrayOf(c, assigned(c, self, options, false)); }
Value HTMLSlotElement_assignedElements(Context& c, Element& self, Value options) { return arrayOf(c, assigned(c, self, options, true)); }
void HTMLSlotElement_assign(Context& c, Element& self, std::span<const Value> values) {
  std::vector<Node*> nodes;
  for (const Value v : values) {
    Node* const n = objectOf<Node>(c, v, Id::Node);
    if (!n || (!dom::asElement(n) && !dom::asText(n))) return typeError(c, "only elements and texts can be in a slot");
    if (std::find(nodes.begin(), nodes.end(), n) == nodes.end()) nodes.push_back(n);
  }
  self.assign(std::move(nodes));
  if (&self.document() == &c.document()) c.domChanged();
}

// ---- ShadowRoot ----

std::string ShadowRoot_mode(Context&, DocumentFragment& self) { return self.init().isOpen ? "open" : "closed"; }
Element* ShadowRoot_host(Context&, DocumentFragment& self) { return self.host(); }
bool ShadowRoot_delegatesFocus(Context&, DocumentFragment& self) { return self.init().delegatesFocus; }
std::string ShadowRoot_slotAssignment(Context&, DocumentFragment& self) { return self.init().isManual ? "manual" : "named"; }
bool ShadowRoot_clonable(Context&, DocumentFragment& self) { return self.init().isClonable; }
bool ShadowRoot_serializable(Context&, DocumentFragment& self) { return self.init().isSerializable; }

std::string ShadowRoot_innerHTML(Context&, DocumentFragment& self) { return textOf(self, false); }
void ShadowRoot_set_innerHTML(Context& c, DocumentFragment& self, const std::string& value) {
  DocumentFragment* const f = parsedIn(c, *self.host(), value);
  if (!f) return;
  if (&f->document() != &self.document()) self.document().adopt(*f);
  self.replaceChildren(f);
}

Element* ShadowRoot_activeElement(Context& c, DocumentFragment& self) {
  if (&self.document() != &c.document()) return nullptr;
  Element* const e = c.client().focused();
  if (!e || !self.isConnected()) return nullptr;
  Element* const seen = dom::retarget(e, self);
  return seen && &seen->root() == &self ? seen : nullptr;
}
Element* ShadowRoot_elementFromPoint(Context& c, DocumentFragment& self, double x, double y) { return self.isConnected() ? elementFromPoint(c, self, x, y) : nullptr; }
Value ShadowRoot_elementsFromPoint(Context& c, DocumentFragment& self, double x, double y) {
  return self.isConnected() ? elementsFromPoint(c, self, x, y) : Value(c.vm().array());
}

}  // namespace twb::bindings
