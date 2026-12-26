#include <algorithm>

#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "dom/forms.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;

void Collection::trace(Tracer& t) {
  Exotic::trace(t);
  t.visit(rootWrapper);
  t.visitAll(fixed);
}

const std::vector<Node*>& Collection::nodes() {
  if (!root) return nodes_;
  const dom::Document* d = &root->document();
  if (document_ != d || version_ != d->version()) {
    nodes_.clear();
    fill(nodes_);
    document_ = d;
    version_ = d->version();
  }
  return nodes_;
}

uint32_t Collection::size(Context&) { return root ? static_cast<uint32_t>(nodes().size()) : fixed.size(); }
Value Collection::at(Context& c, uint32_t i) { return root ? toJs(c, nodes()[i]) : fixed[i]; }

Value Collection::named(Context& c, String* name) {
  if (!isA(Id::HTMLCollection)) return Value::empty();
  const Value v = HTMLCollection_namedItem(c, *this, name->toUtf8());
  return v.isNull() ? Value::empty() : v;
}
void Collection::names(Context& c, ValueList& out) {
  if (!isA(Id::HTMLCollection)) return;
  for (const Node* n : nodes()) {
    const Element* e = dom::asElement(n);
    if (!e->id().empty()) out.push(c.vm().string(e->id().str()));
    if (const std::string* name = e->attribute("name"); name && !name->empty() && e->ns() == dom::Namespace::Html) out.push(c.vm().string(*name));
  }
}
bool Collection::setAt(Context& c, uint32_t i, Value v) {
  if (id != Id::HTMLOptionsCollection) return false;
  auto& select = static_cast<Element&>(*root);
  if (v.isNullish()) {
    HTMLSelectElement_remove(c, select, static_cast<int32_t>(i));
    return true;
  }
  Element* option = objectOf<Element>(c, v, Id::HTMLOptionElement);
  if (!option) return c.vm().throwTypeError("this is no <option>"), false;
  if (i < size(c)) return Node_replaceChild(c, *nodes()[i]->parent(), option, nodes()[i]) != nullptr;
  HTMLSelectElement_set_length(c, select, i);
  return !c.vm().hasException() && insert(c, select, *option, nullptr) != nullptr;
}

Collection* makeCollection(Context& c, Id id, Node& root, Collection::Fill fill) {
  Object* wrapper = c.wrap(root);
  auto* list = c.make<Collection>(id, root, std::move(fill));
  list->rootWrapper = wrapper;
  return list;
}
Collection* makeStaticList(Context& c, std::span<Node* const> nodes) {
  auto* list = c.make<Collection>(Id::NodeList);
  for (Node* n : nodes) list->fixed.push(toJs(c, n));
  return list;
}
Collection* elementsBelow(Context& c, Node& root, std::function<bool(const Element&)> filter) {
  return makeCollection(c, Id::HTMLCollection, root, [&root, filter = std::move(filter)](std::vector<Node*>& out) {
    for (Node* n = root.next(&root); n; n = n->next(&root)) {
      if (const Element* e = dom::asElement(n); e && filter(*e)) out.push_back(n);
    }
  });
}

uint32_t NodeList_length(Context& c, Collection& self) { return self.size(c); }
Node* NodeList_item(Context& c, Collection& self, uint32_t index) {
  if (index >= self.size(c)) return nullptr;
  return self.root ? self.nodes()[index] : static_cast<NodeWrapper*>(self.fixed[index].asObject())->node;
}
uint32_t HTMLCollection_length(Context& c, Collection& self) { return self.size(c); }
Element* HTMLCollection_item(Context&, Collection& self, uint32_t index) {
  return index < self.nodes().size() ? static_cast<Element*>(self.nodes()[index]) : nullptr;
}
Value HTMLCollection_namedItem(Context& c, Collection& self, const std::string& name) {
  if (name.empty()) return Value::null();
  std::vector<Node*> found;
  for (Node* n : self.nodes()) {
    const Element* e = dom::asElement(n);
    if (e->id() == name || (e->ns() == dom::Namespace::Html && e->attributeOrEmpty("name") == name)) found.push_back(n);
  }
  if (found.empty()) return Value::null();
  if (found.size() == 1 || self.id != Id::HTMLFormControlsCollection) return toJs(c, found[0]);
  auto& form = static_cast<Element&>(*self.root);
  return makeCollection(c, Id::RadioNodeList, form, [&form, name](std::vector<Node*>& out) {
    for (Element* e : dom::controlsOf(form)) {
      if (e->id() == name || e->attributeOrEmpty("name") == name) out.push_back(e);
    }
  });
}
std::string RadioNodeList_value(Context&, Collection& self) {
  for (const Node* n : self.nodes()) {
    const Element* e = dom::asElement(n);
    if (dom::isInput(*e, dom::InputType::Radio) && dom::isChecked(*e)) return dom::valueOf(*e);
  }
  return "";
}
void RadioNodeList_set_value(Context&, Collection& self, const std::string& value) {
  for (Node* n : self.nodes()) {
    Element* e = dom::asElement(n);
    if (dom::isInput(*e, dom::InputType::Radio) && dom::valueOf(*e) == value) return dom::setChecked(*e, true);
  }
}
void HTMLOptionsCollection_add(Context& c, Collection& self, Element* element, Value before) {
  HTMLSelectElement_add(c, static_cast<Element&>(*self.root), element, before);
}
void HTMLOptionsCollection_remove(Context& c, Collection& self, int32_t index) { HTMLSelectElement_remove(c, static_cast<Element&>(*self.root), index); }
int32_t HTMLOptionsCollection_selectedIndex(Context&, Collection& self) { return dom::selectedIndex(static_cast<Element&>(*self.root)); }
void HTMLOptionsCollection_set_selectedIndex(Context&, Collection& self, int32_t value) { dom::select(static_cast<Element&>(*self.root), value); }

// ---- Walking the tree ----

namespace {

enum Verdict { kFailed = 0, kAccept = 1, kReject = 2, kSkip = 3 };

Verdict judge(Context& c, Walker& w, Node& n) {
  VM& vm = c.vm();
  if (w.isActive) return c.throwDom("InvalidStateError", "the filter is running already"), kFailed;
  if (!(w.whatToShow >> (Node_nodeType(c, n) - 1) & 1)) return kSkip;
  if (w.filter.isNullish()) return kAccept;
  w.isActive = true;
  Value f = w.filter, self;
  if (!isCallable(f)) {
    self = f;
    f = member(vm, f, "acceptNode");
    if (!vm.hasException() && !isCallable(f)) vm.throwTypeError("'acceptNode' is not a function");
  }
  Value result;
  if (!vm.hasException()) result = js::call(vm, f, self, {toJs(c, &n)});
  const int32_t verdict = vm.hasException() ? 0 : toLong(vm, result);
  w.isActive = false;
  if (vm.hasException()) return kFailed;
  return verdict == 1 ? kAccept : verdict == 2 ? kReject : kSkip;
}

Node* arrive(Context& c, Walker& w, Node* n) {
  w.current = c.wrap(*n);
  return n;
}

// First or last child that counts, also below those that are skipped.
Node* walkChildren(Context& c, Walker& w, bool isFirst) {
  Node* const start = w.current->node;
  Node* n = isFirst ? start->firstChild() : start->lastChild();
  while (n) {
    const Verdict v = judge(c, w, *n);
    if (v == kFailed) return nullptr;
    if (v == kAccept) return arrive(c, w, n);
    if (v == kSkip) {
      if (Node* child = isFirst ? n->firstChild() : n->lastChild()) {
        n = child;
        continue;
      }
    }
    while (n) {
      if (Node* sibling = isFirst ? n->nextSibling() : n->previousSibling()) {
        n = sibling;
        break;
      }
      n = n->parent();
      if (!n || n == w.root->node || n == start) return nullptr;
    }
  }
  return nullptr;
}

Node* walkSiblings(Context& c, Walker& w, bool isNext) {
  Node* n = w.current->node;
  if (n == w.root->node) return nullptr;
  for (;;) {
    Node* sibling = isNext ? n->nextSibling() : n->previousSibling();
    while (sibling) {
      n = sibling;
      const Verdict v = judge(c, w, *n);
      if (v == kFailed) return nullptr;
      if (v == kAccept) return arrive(c, w, n);
      sibling = isNext ? n->firstChild() : n->lastChild();
      if (v == kReject || !sibling) sibling = isNext ? n->nextSibling() : n->previousSibling();
    }
    n = n->parent();
    if (!n || n == w.root->node) return nullptr;
    const Verdict v = judge(c, w, *n);
    if (v == kFailed || v == kAccept) return nullptr;
  }
}

Node* iterate(Context& c, Walker& w, bool isNext) {
  Node* n = w.current->node;
  Node* const root = w.root->node;
  bool isBefore = w.isBefore;
  for (;;) {
    if (isNext) {
      if (!isBefore) {
        n = n->next(root);
        if (!n) return nullptr;
      }
      isBefore = false;
    } else {
      if (isBefore) {
        n = n->previous(root);
        if (!n) return nullptr;
      }
      isBefore = true;
    }
    const Verdict v = judge(c, w, *n);
    if (v == kFailed) return nullptr;
    if (v == kAccept) break;
  }
  w.isBefore = isBefore;
  return arrive(c, w, n);
}

Walker* makeWalker(Context& c, Id id, Node* root, uint32_t what, Value filter) {
  if (!filter.isNullish() && !filter.isObject()) return c.vm().throwTypeError("the filter is not an object");
  Walker* const w = c.make<Walker>(id, c.wrap(*root), what, filter.isObject() ? filter : Value::null());
  if (id == Id::NodeIterator) {
    w->known = c.world().iterators;
    w->known->insert(w);
  }
  return w;
}

}  // namespace

void Walker::removed(Node& gone, Node& parent, Node* previous, Node* next) {
  if (!gone.contains(*current->node) || gone.contains(*root->node) || !root->node->contains(parent)) return;
  Context& c = Context::of(parent);
  if (isBefore) {
    if (!next) next = parent.nextSkippingChildren(root->node);
    if (next) {
      current = c.wrap(*next);
      return;
    }
    isBefore = false;
  }
  while (previous && previous->lastChild()) previous = previous->lastChild();
  current = c.wrap(previous ? *previous : parent);
}

Walker* Document_createTreeWalker(Context& c, dom::Document&, Node* root, uint32_t what, Value filter) {
  return makeWalker(c, Id::TreeWalker, root, what, filter);
}
Walker* Document_createNodeIterator(Context& c, dom::Document&, Node* root, uint32_t what, Value filter) {
  return makeWalker(c, Id::NodeIterator, root, what, filter);
}
Node* TreeWalker_root(Context&, Walker& self) { return self.root->node; }
uint32_t TreeWalker_whatToShow(Context&, Walker& self) { return self.whatToShow; }
Value TreeWalker_filter(Context&, Walker& self) { return self.filter; }
Node* TreeWalker_currentNode(Context&, Walker& self) { return self.current->node; }
void TreeWalker_set_currentNode(Context& c, Walker& self, Node* value) { self.current = c.wrap(*value); }
Node* TreeWalker_parentNode(Context& c, Walker& self) {
  for (Node* n = self.current->node; n && n != self.root->node;) {
    n = n->parent();
    if (!n) return nullptr;
    const Verdict v = judge(c, self, *n);
    if (v == kFailed) return nullptr;
    if (v == kAccept) return arrive(c, self, n);
  }
  return nullptr;
}
Node* TreeWalker_firstChild(Context& c, Walker& self) { return walkChildren(c, self, true); }
Node* TreeWalker_lastChild(Context& c, Walker& self) { return walkChildren(c, self, false); }
Node* TreeWalker_previousSibling(Context& c, Walker& self) { return walkSiblings(c, self, false); }
Node* TreeWalker_nextSibling(Context& c, Walker& self) { return walkSiblings(c, self, true); }
Node* TreeWalker_previousNode(Context& c, Walker& self) {
  Node* n = self.current->node;
  while (n != self.root->node) {
    while (Node* sibling = n->previousSibling()) {
      n = sibling;
      Verdict v = judge(c, self, *n);
      if (v == kFailed) return nullptr;
      while (v != kReject && n->lastChild()) {
        n = n->lastChild();
        v = judge(c, self, *n);
        if (v == kFailed) return nullptr;
      }
      if (v == kAccept) return arrive(c, self, n);
    }
    if (n == self.root->node || !n->parent()) return nullptr;
    n = n->parent();
    const Verdict v = judge(c, self, *n);
    if (v == kFailed) return nullptr;
    if (v == kAccept) return arrive(c, self, n);
  }
  return nullptr;
}
Node* TreeWalker_nextNode(Context& c, Walker& self) {
  Node* n = self.current->node;
  Node* const root = self.root->node;
  Verdict v = kAccept;
  for (;;) {
    n = v == kReject ? n->nextSkippingChildren(root) : n->next(root);
    if (!n) return nullptr;
    v = judge(c, self, *n);
    if (v == kFailed) return nullptr;
    if (v == kAccept) return arrive(c, self, n);
  }
}
Node* NodeIterator_root(Context&, Walker& self) { return self.root->node; }
uint32_t NodeIterator_whatToShow(Context&, Walker& self) { return self.whatToShow; }
Value NodeIterator_filter(Context&, Walker& self) { return self.filter; }
Node* NodeIterator_referenceNode(Context&, Walker& self) { return self.current->node; }
bool NodeIterator_pointerBeforeReferenceNode(Context&, Walker& self) { return self.isBefore; }
Node* NodeIterator_nextNode(Context& c, Walker& self) { return iterate(c, self, true); }
Node* NodeIterator_previousNode(Context& c, Walker& self) { return iterate(c, self, false); }
void NodeIterator_detach(Context&, Walker&) {}

}  // namespace twb::bindings
