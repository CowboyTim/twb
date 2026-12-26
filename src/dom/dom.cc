#include "dom/dom.h"

#include <algorithm>
#include <utility>

#include "base/log.h"
#include "dom/range.h"

namespace twb::dom {

// ---- Node ----

Node::Node(Document& document, NodeType type) : document_(&document), type_(type) {}

namespace {
// The slot that a script has chosen for a node.
std::unordered_map<const Node*, Element*>& manualSlots() {
  static thread_local std::unordered_map<const Node*, Element*> slots;
  return slots;
}
}  // namespace

Node::~Node() {
  if (!hasManualSlot_) return;
  const auto it = manualSlots().find(this);
  std::erase(it->second->rare_->manualNodes, this);
  manualSlots().erase(it);
}

Element* Node::parentElement() const { return asElement(parent_); }

bool Node::contains(const Node& other) const {
  for (const Node* n = &other; n; n = n->parent_) {
    if (n == this) return true;
  }
  return false;
}

const Node& Node::root() const {
  const Node* n = this;
  while (n->parent_) n = n->parent_;
  return *n;
}
Node* Node::parentOrHost() const {
  if (parent_) return parent_;
  const DocumentFragment* const f = asShadowRoot(this);
  return f ? f->host() : nullptr;
}
const Node& Node::outerRoot() const {
  const Node* n = this;
  while (const Node* p = n->parentOrHost()) n = p;
  return *n;
}
bool Node::isInTemplate() const {
  const Node& r = outerRoot();
  return r.type() == NodeType::DocumentFragment && static_cast<const DocumentFragment&>(r).host();
}
bool Node::isConnected() const { return outerRoot().type_ == NodeType::Document; }
DocumentFragment* Node::shadowTree() const {
  return document_->hasShadows_ ? asShadowRoot(const_cast<Node*>(&root())) : nullptr;
}

bool containsWithShadows(const Node& outer, const Node& inner) {
  for (const Node* n = &inner; n; n = n->parentOrHost()) {
    if (n == &outer) return true;
  }
  return false;
}
Node* retarget(Node* node, const Node& seenFrom) {
  while (node) {
    const DocumentFragment* const f = node->shadowTree();
    if (!f || containsWithShadows(*f, seenFrom)) break;
    node = f->host();
  }
  return node;
}

void Node::link(Node& child, Node* before) {
  child.parent_ = this;
  child.next_ = before;
  child.previous_ = before ? before->previous_ : lastChild_;
  (child.previous_ ? child.previous_->next_ : firstChild_) = &child;
  (before ? before->previous_ : lastChild_) = &child;
}

void Node::unlink() {
  (previous_ ? previous_->next_ : parent_->firstChild_) = next_;
  (next_ ? next_->previous_ : parent_->lastChild_) = previous_;
  parent_ = previous_ = next_ = nullptr;
}

void Node::insertBefore(Node& child, Node* before) {
  TWB_CHECK(!before || before->parent_ == this);
  if (before == &child) return;
  if (child.type_ == NodeType::DocumentFragment) {
    std::vector<Node*> added;
    for (Node* n = child.firstChild_; n; n = n->next_) added.push_back(n);
    if (added.empty()) return;
    TWB_CHECK(&child != &root()) << "a node cannot contain itself";
    child.replaceChildren(nullptr);
    Node* const previous = before ? before->previous_ : lastChild_;
    for (Node* n : added) {
      if (n->document_ != document_) document_->adopt(*n);
      link(*n, before);
    }
    document_->moveRanges(*this, added.size(), {}, previous);
    document_->treeChanged(*this, added, {});
    if (document_->observer) document_->observer->childrenChanged({*this, added, {}, previous, before});
    return;
  }
  TWB_CHECK(!child.contains(*this)) << "a node cannot contain itself";
  child.remove();
  if (child.document_ != document_) document_->adopt(child);
  link(child, before);
  Node* const added[] = {&child};
  document_->moveRanges(*this, 1, {}, child.previous_);
  document_->treeChanged(*this, added, {});
  if (document_->observer) document_->observer->childrenChanged({*this, added, {}, child.previous_, before});
}

void Node::remove() {
  if (!parent_) return;
  Node &parent = *parent_, *const previous = previous_, *const next = next_;
  unlink();
  Node* const removed[] = {this};
  document_->moveRanges(parent, 0, removed, previous);
  document_->treeChanged(parent, {}, removed);
  if (document_->observer) document_->observer->childrenChanged({parent, {}, removed, previous, next});
}

void Node::replaceChildren(Node* with) {
  std::vector<Node*> removed, added;
  if (with && with->type_ == NodeType::DocumentFragment) {
    for (Node* n = with->firstChild_; n; n = n->next_) added.push_back(n);
    if (!added.empty()) with->replaceChildren(nullptr);
  } else if (with) {
    with->remove();
    added.push_back(with);
  }
  while (Node* n = firstChild_) {
    n->unlink();
    removed.push_back(n);
  }
  for (Node* n : added) {
    if (n->document_ != document_) document_->adopt(*n);
    link(*n, nullptr);
  }
  if (removed.empty() && added.empty()) return;
  document_->moveRanges(*this, added.size(), removed, nullptr);
  document_->treeChanged(*this, added, removed);
  if (document_->observer) document_->observer->childrenChanged({*this, added, removed, nullptr, nullptr});
}

void Node::replaceChild(Node& with, Node& old) {
  TWB_CHECK(old.parent_ == this);
  if (&with == &old) {
    // It stays, but goes for a moment.
    Node *const before = old.next_, *const previous = old.previous_, *const gone[] = {&old};
    old.unlink();
    document_->moveRanges(*this, 0, gone, previous);
    link(old, before);
    document_->moveRanges(*this, 1, {}, previous);
    return;
  }
  std::vector<Node*> added;
  if (with.type_ == NodeType::DocumentFragment) {
    for (Node* n = with.firstChild_; n; n = n->next_) added.push_back(n);
    if (!added.empty()) with.replaceChildren(nullptr);
  } else {
    with.remove();
    added.push_back(&with);
  }
  Node *const before = old.next_, *const previous = old.previous_;
  old.unlink();
  for (Node* n : added) {
    if (n->document_ != document_) document_->adopt(*n);
    link(*n, before);
  }
  Node* const removed[] = {&old};
  document_->moveRanges(*this, added.size(), removed, previous);
  document_->treeChanged(*this, added, removed);
  if (document_->observer) document_->observer->childrenChanged({*this, added, removed, previous, before});
}

Node* Node::next(const Node* root) const {
  return firstChild_ ? firstChild_ : nextSkippingChildren(root);
}

Node* Node::nextSkippingChildren(const Node* root) const {
  for (const Node* n = this; n && n != root; n = n->parent_) {
    if (n->next_) return n->next_;
  }
  return nullptr;
}

Node* Node::nextWithShadows(const Node* root) const {
  if (const Element* e = asElement(this); e && e->shadowRoot()) return e->shadowRoot();
  if (firstChild_) return firstChild_;
  for (const Node* n = this; n && n != root;) {
    if (n->next_) return n->next_;
    if (const DocumentFragment* f = asShadowRoot(n)) {
      n = f->host();
      if (n->firstChild_) return n->firstChild_;
    } else {
      n = n->parent_;
    }
  }
  return nullptr;
}

Node* Node::previous(const Node* root) const {
  if (this == root) return nullptr;
  Node* n = previous_;
  if (!n) return parent_;
  while (n->lastChild_) n = n->lastChild_;
  return n;
}

std::string Node::textContent() const {
  if (const std::string* data = characterData()) return *data;
  std::string out;
  for (const Node* n = firstChild_; n; n = n->next(this)) {
    if (const Text* t = asText(n)) out += t->data;
  }
  return out;
}

const std::string* Node::characterData() const {
  switch (type_) {
    case NodeType::Text: return &static_cast<const Text*>(this)->data;
    case NodeType::Comment: return &static_cast<const Comment*>(this)->data;
    case NodeType::ProcessingInstruction: return &static_cast<const ProcessingInstruction*>(this)->data;
    default: return nullptr;
  }
}

void Node::setCharacterData(std::string data) {
  TWB_CHECK(characterData());
  const size_t before = characterData()->size(), now = data.size();
  changeData(std::move(data), 0, before, now);
}

void Node::replaceData(size_t at, size_t count, std::string_view with) {
  std::string data = *characterData();
  data.replace(at, count, with);
  changeData(std::move(data), at, count, with.size());
}

void Node::changeData(std::string data, size_t at, size_t removed, size_t added) {
  std::swap(*const_cast<std::string*>(characterData()), data);
  document_->textChanged(*this, data, at, removed, added);
  document_->touch();
  if (document_->observer) document_->observer->characterDataChanged(*this, data);
}

namespace {

void copyState(const Element& from, Element& to) {
  to.isAlreadyStarted = from.isAlreadyStarted;
  to.styleCheck = from.styleCheck;
  if (!from.nonce().empty()) to.setNonce(from.nonce());
  if (const ControlState* c = from.controlState()) {
    to.control() = *c;
    to.control().isOpen = false;
    to.control().parserForm = nullptr;
  }
}

}  // namespace

Node& Node::clone(Document& into, bool deep) const {
  std::vector<DocumentFragment*> shadows;
  // Not by recursion, as trees may be deep.
  const auto copyOne = [&into](const Node& n) -> Node& {
    switch (n.type_) {
      case NodeType::Element: {
        const auto& from = static_cast<const Element&>(n);
        Element& e = into.createElement(from.ns_, from.name_);
        e.nsUri_ = from.nsUri_;
        e.prefix_ = from.prefix_;
        e.attributes_ = from.attributes_;
        e.id_ = from.id_;
        e.classes_ = from.classes_;
        if (!from.isValue().empty()) {
          e.setIsValue(from.isValue());
          e.customState = CustomState::Undefined;
        }
        copyState(from, e);
        return e;
      }
      case NodeType::Text: {
        const Text& t = static_cast<const Text&>(n);
        return t.isCData ? into.createCData(t.data) : into.createText(t.data);
      }
      case NodeType::Comment: return into.createComment(static_cast<const Comment&>(n).data);
      case NodeType::ProcessingInstruction: {
        const auto& from = static_cast<const ProcessingInstruction&>(n);
        return into.createProcessingInstruction(from.target, from.data);
      }
      case NodeType::DocumentType: {
        const auto& from = static_cast<const DocumentType&>(n);
        return into.createDocumentType(from.name, from.publicId, from.systemId);
      }
      case NodeType::DocumentFragment: return into.createFragment();
      case NodeType::Document: break;
    }
    TWB_CHECK(false) << "documents are copied by whoever makes the new one";
    return into;
  };
  Node& out = type_ == NodeType::Document ? static_cast<Node&>(into) : copyOne(*this);
  // Pairs of a node and the copy of it, whose children are still to be copied.
  std::vector<std::pair<const Node*, Node*>> pending;
  const auto addShadow = [&](const Node& n, Node& to) {
    const Element* const e = asElement(&n);
    const DocumentFragment* const shadow = e ? e->shadowRoot() : nullptr;
    if (!shadow || !shadow->init().isClonable) return;
    DocumentFragment& copy = static_cast<Element&>(to).attachShadow(shadow->init());
    copy.isDeclarative = shadow->isDeclarative;
    shadows.push_back(&copy);
    pending.emplace_back(shadow, &copy);
  };
  if (deep) pending.emplace_back(this, &out);
  addShadow(*this, out);
  while (!pending.empty()) {
    const auto [from, to] = pending.back();
    pending.pop_back();
    if (const Element* e = asElement(from); e && e->templateContents_) {
      pending.emplace_back(e->templateContents_, static_cast<Element*>(to)->templateContents_);
    }
    for (const Node* n = from->firstChild_; n; n = n->next_) {
      Node& copy = copyOne(*n);
      to->link(copy, nullptr);
      pending.emplace_back(n, &copy);
      addShadow(*n, copy);
    }
  }
  for (DocumentFragment* f : shadows) f->findSlots();
  into.touch();
  into.hasIds_ = false;
  return out;
}

bool Node::isEqual(const Node& other) const {
  const auto same = [](const Node& a, const Node& b) {
    if (a.type_ != b.type_) return false;
    switch (a.type_) {
      case NodeType::Element: {
        const auto &x = static_cast<const Element&>(a), &y = static_cast<const Element&>(b);
        if (x.nsUri() != y.nsUri() || x.name() != y.name() || !(x.prefix() == y.prefix()) ||
            x.attributes().size() != y.attributes().size()) {
          return false;
        }
        return std::all_of(x.attributes().begin(), x.attributes().end(), [&](const Attribute& i) {
          return std::any_of(y.attributes().begin(), y.attributes().end(), [&](const Attribute& k) {
            return i.localName() == k.localName() && i.ns() == k.ns() && i.value == k.value;
          });
        });
      }
      case NodeType::DocumentType: {
        const auto &x = static_cast<const DocumentType&>(a), &y = static_cast<const DocumentType&>(b);
        return x.name == y.name && x.publicId == y.publicId && x.systemId == y.systemId;
      }
      case NodeType::ProcessingInstruction:
        if (static_cast<const ProcessingInstruction&>(a).target != static_cast<const ProcessingInstruction&>(b).target) {
          return false;
        }
        [[fallthrough]];
      case NodeType::Text:
      case NodeType::Comment: return *a.characterData() == *b.characterData();
      default: return true;
    }
  };
  // Goes through both at the same time.
  const Node *a = this, *b = &other;
  while (a && b) {
    if (!same(*a, *b) || !a->firstChild_ != !b->firstChild_) return false;
    if (a->firstChild_) {
      a = a->firstChild_;
      b = b->firstChild_;
      continue;
    }
    while (a != this && !a->next_ && !b->next_) {
      a = a->parent_;
      b = b->parent_;
    }
    if (a == this) return true;
    a = a->next_;
    b = b->next_;
  }
  return false;
}

bool Node::precedes(const Node& other) const {
  if (this == &other) return false;
  std::vector<const Node*> mine, theirs;
  for (const Node* n = this; n; n = n->parent_) mine.push_back(n);
  for (const Node* n = &other; n; n = n->parent_) theirs.push_back(n);
  auto a = mine.rbegin(), b = theirs.rbegin();
  while (a != mine.rend() && b != theirs.rend() && *a == *b) {
    ++a;
    ++b;
  }
  if (a == mine.rend()) return true;     // an ancestor comes first
  if (b == theirs.rend()) return false;
  for (const Node* n = (*a)->next_; n; n = n->next_) {
    if (n == *b) return true;
  }
  return false;
}

// ---- Element ----

std::string_view Attribute::ns() const {
  if (!nsUri.empty()) return nsUri.str();
  if (prefix == "xlink") return kXlinkUri;
  if (prefix == "xml") return kXmlUri;
  if (prefix == "xmlns") return kXmlnsUri;
  return {};
}

std::string_view Element::nsUri() const {
  switch (ns_) {
    case Namespace::Html: return kHtmlUri;
    case Namespace::Svg: return kSvgUri;
    case Namespace::MathMl: return kMathMlUri;
    case Namespace::Other: break;
  }
  return nsUri_.str();
}

const std::string& Element::attributeOrEmpty(std::string_view name) const {
  static const std::string none;
  const std::string* value = attribute(name);
  return value ? *value : none;
}

const std::string* Element::attribute(std::string_view name) const {
  for (const Attribute& a : attributes_) {
    if (a.name == name) return &a.value;
  }
  return nullptr;
}

void Element::setAttribute(const Atom& name, std::string value, const Atom& prefix) {
  setAttribute(Attribute{name, std::move(value), prefix});
}

void Element::setAttribute(Attribute attribute) {
  const auto it = std::find_if(attributes_.begin(), attributes_.end(), [&](const Attribute& a) {
    return a.name == attribute.name && (attribute.nsUri.empty() || a.nsUri == attribute.nsUri);
  });
  const bool isNew = it == attributes_.end();
  beforeAttribute(attribute.name);
  const Atom name = attribute.name;
  std::string old;
  if (isNew) {
    attributes_.push_back(std::move(attribute));
  } else {
    old = std::exchange(it->value, std::move(attribute.value));
  }
  attributeChanged(name);
  if (document().hasShadows_) slotAttributeChanged(name.str(), isNew ? nullptr : &old);
  if (Observer* o = document().observer) o->attributeChanged(*this, isNew ? attributes_.back() : *it, isNew ? nullptr : &old);
}

void Element::removeAttribute(std::string_view name) {
  const auto it = std::find_if(attributes_.begin(), attributes_.end(), [&](const Attribute& a) { return a.name == name; });
  if (it == attributes_.end()) return;
  beforeAttribute(it->name);
  Attribute old = std::move(*it);
  attributes_.erase(it);
  attributeChanged(old.name);
  const std::string value = std::move(old.value);
  if (document().hasShadows_) slotAttributeChanged(old.name.str(), &value);
  if (Observer* o = document().observer) o->attributeChanged(*this, old, &value);
}

void Element::hideNonce() {
  for (Attribute& a : attributes_) {
    if (a.name != "nonce" || a.value.empty()) continue;
    setNonce(std::exchange(a.value, ""));
    document().touch();
  }
}

void Element::attributeChanged(const Atom& name) {
  document().touch();
  if (name == "style") {
    styleCheck = document().isStyleFromScript ? StyleCheck::Allowed : StyleCheck::Pending;
  } else if (name == "nonce") {
    if (rare_) rare_->nonce.reset();
  } else if (name == "id") {
    const std::string* value = attribute("id");
    document().hasIds_ = false;
    id_ = value ? Atom(*value) : Atom();
  } else if (name == "class") {
    classes_.clear();
    const std::string* value = attribute("class");
    if (!value) return;
    for (size_t i = 0; i < value->size();) {
      if (isHtmlSpace((*value)[i])) {
        ++i;
        continue;
      }
      size_t end = i;
      while (end < value->size() && !isHtmlSpace((*value)[end])) ++end;
      const Atom c(std::string_view(*value).substr(i, end - i));
      if (std::find(classes_.begin(), classes_.end(), c) == classes_.end()) classes_.push_back(c);
      i = end;
    }
  }
}

Element* Element::previousElement() const {
  Node* n = previousSibling();
  while (n && n->type() != NodeType::Element) n = n->previousSibling();
  return asElement(n);
}

Element* Element::nextElement() const {
  Node* n = nextSibling();
  while (n && n->type() != NodeType::Element) n = n->nextSibling();
  return asElement(n);
}

Element* Element::firstElementChild() const {
  Node* n = firstChild();
  while (n && n->type() != NodeType::Element) n = n->nextSibling();
  return asElement(n);
}

// ---- Shadow trees ----

bool isCustomName(std::string_view s) {
  if (s.empty() || s[0] < 'a' || s[0] > 'z' || s.find('-') == std::string_view::npos) return false;
  if (std::any_of(s.begin(), s.end(), [](char c) { return isHtmlSpace(c) || c == '\0' || c == '/' || c == '>' || (c >= 'A' && c <= 'Z'); })) {
    return false;
  }
  constexpr std::string_view kReserved[] = {"annotation-xml", "color-profile", "font-face", "font-face-src",
                                            "font-face-uri", "font-face-format", "font-face-name", "missing-glyph"};
  return std::find(std::begin(kReserved), std::end(kReserved), s) == std::end(kReserved);
}

bool canHaveShadow(const Element& e) {
  if (e.ns() != Namespace::Html) return false;
  constexpr std::string_view kNames[] = {"article", "aside", "blockquote", "body", "div", "footer", "h1", "h2", "h3",
                                         "h4", "h5", "h6", "header", "main", "nav", "p", "section", "span"};
  const std::string& name = e.name().str();
  return std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames) || isCustomName(name);
}

Element::~Element() {
  if (!rare_) return;
  for (Node* n : rare_->manualNodes) {
    n->hasManualSlot_ = false;
    manualSlots().erase(n);
  }
}

const Atom& Element::isValue() const {
  static const Atom none;
  return rare_ ? rare_->is : none;
}

void Element::setStates(std::vector<Atom> states) {
  rare().states = std::move(states);
  document().touch();
}

DocumentFragment& Element::attachShadow(const ShadowInit& init) {
  TWB_CHECK(!shadowRoot());
  DocumentFragment& f = document().createFragment();
  f.host_ = this;
  f.shadow_ = std::make_unique<DocumentFragment::Shadow>();
  f.shadow_->init = init;
  rare().shadow = &f;
  document().hasShadows_ = true;
  document().touch();
  return f;
}

namespace {
bool isSlottable(const Node& n) { return n.type() == NodeType::Element || n.type() == NodeType::Text; }
const std::string& slotName(const Node& n) {
  static const std::string none;
  const Element* const e = asElement(&n);
  return e ? e->attributeOrEmpty("slot") : none;
}
bool hasSlot(const Node* top) {
  for (const Node* n = top; n; n = n->next(top)) {
    if (const Element* e = asElement(n); e && e->isHtml("slot")) return true;
  }
  return false;
}
}  // namespace

Element* DocumentFragment::slotFor(const Node& child) const {
  if (!isSlottable(child)) return nullptr;
  if (shadow_->init.isManual) {
    if (!child.hasManualSlot_) return nullptr;
    Element* const slot = manualSlots().find(&child)->second;
    return &slot->root() == this ? slot : nullptr;
  }
  const std::string& name = slotName(child);
  for (Element* slot : shadow_->slots) {
    if (slot->attributeOrEmpty("name") == name) return slot;
  }
  return nullptr;
}

DocumentFragment::Lists DocumentFragment::fill() const {
  Lists lists;
  if (shadow_->slots.empty()) return lists;
  if (shadow_->init.isManual) {
    for (const Element* slot : shadow_->slots) {
      if (!slot->rare_) continue;
      for (Node* n : slot->rare_->manualNodes) {
        if (n->parent() == host_) lists[slot].push_back(n);
      }
    }
    return lists;
  }
  std::unordered_map<std::string_view, const Element*> byName;
  for (const Element* slot : shadow_->slots) byName.try_emplace(slot->attributeOrEmpty("name"), slot);
  for (Node* n = host_->firstChild(); n; n = n->nextSibling()) {
    if (!isSlottable(*n)) continue;
    if (const auto it = byName.find(slotName(*n)); it != byName.end()) lists[it->second].push_back(n);
  }
  return lists;
}

void DocumentFragment::ensureFilled() const {
  Shadow& s = *shadow_;
  if (s.isFilled) return;
  s.isFilled = true;
  s.lists = fill();
  s.assigned.clear();
  for (Element* slot : s.slots) {
    const auto it = s.lists.find(slot);
    if (it == s.lists.end()) continue;
    for (size_t i = 0; i < it->second.size(); ++i) s.assigned[it->second[i]] = {slot, i};
  }
}

void DocumentFragment::findSlots() {
  shadow_->slots.clear();
  shadow_->isFilled = false;
  for (Node* n = firstChild(); n; n = n->next(this)) {
    if (Element* e = asElement(n); e && e->isHtml("slot")) shadow_->slots.push_back(e);
  }
}

void DocumentFragment::slotsChanged() {
  ensureFilled();
  const std::vector<Element*> old = shadow_->slots;
  const Lists before = std::move(shadow_->lists);
  findSlots();
  ensureFilled();
  const Lists& now = shadow_->lists;
  const auto differs = [&](const Element* slot) {
    const auto a = before.find(slot), b = now.find(slot);
    const bool hadAny = a != before.end(), hasAny = b != now.end();
    return hadAny != hasAny || (hadAny && a->second != b->second);
  };
  std::vector<Element*> changed;
  for (Element* slot : shadow_->slots) {
    if (differs(slot)) changed.push_back(slot);
  }
  for (Element* slot : old) {
    if (before.contains(slot) && std::find(shadow_->slots.begin(), shadow_->slots.end(), slot) == shadow_->slots.end()) changed.push_back(slot);
  }
  for (Element* slot : changed) document().slotChanged(*slot);
}

void Document::shadowsChanged(const Node& around, std::span<Node* const> added, std::span<Node* const> removed) {
  const Element* const e = asElement(&around);
  if (DocumentFragment* const f = e ? e->shadowRoot() : nullptr) {
    f->shadow_->isFilled = false;
    std::vector<Element*> changed;
    for (const std::span<Node* const> nodes : {added, removed}) {
      for (const Node* n : nodes) {
        Element* const slot = f->slotFor(*n);
        if (slot && std::find(changed.begin(), changed.end(), slot) == changed.end()) changed.push_back(slot);
      }
    }
    for (Element* slot : changed) slotChanged(*slot);
  }
  DocumentFragment* const f = around.shadowTree();
  if (!f) return;
  if (e && e->isHtml("slot") && e->assignedNodes().empty()) slotChanged(const_cast<Element&>(*e));
  if (std::any_of(added.begin(), added.end(), hasSlot) || std::any_of(removed.begin(), removed.end(), hasSlot)) f->slotsChanged();
}

// To know what the slots showed while this one had its old name.
void Element::beforeAttribute(const Atom& name) {
  if (!document().hasShadows_ || !isHtml("slot") || name != "name") return;
  if (const DocumentFragment* f = shadowTree()) f->ensureFilled();
}

void Element::slotAttributeChanged(std::string_view name, const std::string* old) {
  if (name == "slot") {
    const Element* const host = parentElement();
    DocumentFragment* const f = host ? host->shadowRoot() : nullptr;
    if (!f || f->init().isManual) return;
    const std::string& now = attributeOrEmpty("slot");
    const std::string before = old ? *old : std::string();
    if (before == now) return;
    f->shadow_->isFilled = false;
    Element *from = nullptr, *to = nullptr;
    for (Element* slot : f->slots()) {
      const std::string& own = slot->attributeOrEmpty("name");
      if (!from && own == before) from = slot;
      if (!to && own == now) to = slot;
    }
    if (from) document().slotChanged(*from);
    if (to) document().slotChanged(*to);
  } else if (name == "name" && isHtml("slot")) {
    DocumentFragment* const f = shadowTree();
    if (!f || f->init().isManual) return;
    f->slotsChanged();
  }
}

void Element::assign(std::vector<Node*> nodes) {
  std::vector<DocumentFragment*> touched;
  const auto touch = [&](const Element& slot) {
    if (DocumentFragment* f = slot.shadowTree(); f && f->init().isManual && std::find(touched.begin(), touched.end(), f) == touched.end()) {
      f->ensureFilled();
      touched.push_back(f);
    }
  };
  touch(*this);
  for (const Node* n : nodes) {
    if (n->hasManualSlot_) touch(*manualSlots().find(n)->second);
  }
  auto& own = rare().manualNodes;
  for (Node* n : own) {
    n->hasManualSlot_ = false;
    manualSlots().erase(n);
  }
  own.clear();
  for (Node* n : nodes) {
    if (n->hasManualSlot_) {
      Element*& slot = manualSlots().find(n)->second;
      if (slot == this) continue;  // named twice
      std::erase(slot->rare_->manualNodes, n);
      slot = this;
    } else {
      manualSlots()[n] = this;
      n->hasManualSlot_ = true;
    }
    own.push_back(n);
  }
  document().touch();
  for (DocumentFragment* f : touched) f->slotsChanged();
}

std::span<Node* const> Element::assignedNodes() const {
  const DocumentFragment* const f = isHtml("slot") ? shadowTree() : nullptr;
  if (!f) return {};
  f->ensureFilled();
  const auto it = f->shadow_->lists.find(this);
  return it == f->shadow_->lists.end() ? std::span<Node* const>() : it->second;
}

Element* Node::assignedSlot() const {
  if (!document_->hasShadows_) return nullptr;
  const Element* const host = parentElement();
  const DocumentFragment* const f = host ? host->shadowRoot() : nullptr;
  if (!f) return nullptr;
  f->ensureFilled();
  const auto it = f->shadow_->assigned.find(this);
  return it == f->shadow_->assigned.end() ? nullptr : it->second.slot;
}

Element* Node::flatParent() const {
  if (!document_->hasShadows_) return parentElement();
  if (const DocumentFragment* f = asShadowRoot(parent_)) return f->host();
  Element* const e = parentElement();
  if (!e) return nullptr;
  if (e->shadowRoot()) return assignedSlot();
  return e->isHtml("slot") && !e->assignedNodes().empty() ? nullptr : e;
}
Node* Node::flatFirstChild() const {
  const Element* const e = document_->hasShadows_ ? asElement(this) : nullptr;
  if (!e) return firstChild_;
  if (e->shadowRoot()) return e->shadowRoot()->firstChild();
  const auto nodes = e->assignedNodes();
  return nodes.empty() ? firstChild_ : nodes.front();
}
Node* Node::flatNextSibling() const {
  const Element* const slot = assignedSlot();
  if (!slot) return next_;
  const auto& s = *parentElement()->shadowRoot()->shadow_;
  const auto& list = s.lists.at(slot);
  const size_t next = s.assigned.at(this).index + 1;
  return next < list.size() ? list[next] : nullptr;
}

// ---- Document ----

Document::Document() : Node(*this, NodeType::Document), selection_(std::make_unique<Selection>(*this)) {}

Document::~Document() {
  selection_->onChange = nullptr;
  selection_->clear();
  for (LiveRange* r : ranges_) {
    r->document_ = nullptr;
    r->start_ = r->end_ = {};
  }
  while (firstOwned_) {
    Node* n = firstOwned_;
    removeOwned(*n);
    delete n;
  }
}

template <typename T>
T& Document::own(T* node) {
  addOwned(*node);
  return *node;
}

void Document::addOwned(Node& node) {
  node.document_ = this;
  node.previousOwned_ = nullptr;
  node.nextOwned_ = firstOwned_;
  if (firstOwned_) firstOwned_->previousOwned_ = &node;
  firstOwned_ = &node;
  ++nodeCount_;
}

void Document::removeOwned(Node& node) {
  (node.previousOwned_ ? node.previousOwned_->nextOwned_ : firstOwned_) = node.nextOwned_;
  if (node.nextOwned_) node.nextOwned_->previousOwned_ = node.previousOwned_;
  --nodeCount_;
}

void Document::adopt(Node& node) {
  node.remove();
  if (node.document_ == this) return;
  std::vector<Node*> pending{&node};
  std::vector<Element*> custom;
  Document& from = *node.document_;
  while (!pending.empty()) {
    Node* const top = pending.back();
    pending.pop_back();
    for (Node* n = top; n; n = n->next(top)) {
      if (Element* e = asElement(n); e && e->customState == CustomState::Custom) custom.push_back(e);
      n->document_->removeOwned(*n);
      n->document_->hasIds_ = false;
      addOwned(*n);
      if (Element* e = asElement(n)) {
        if (e->templateContents_) pending.push_back(e->templateContents_);
        if (e->shadowRoot()) {
          pending.push_back(e->shadowRoot());
          hasShadows_ = true;
        }
        if (e->control_) e->control_->parserForm = nullptr;
      }
    }
  }
  for (const std::vector<LiveRange*> ranges = from.ranges_; LiveRange* const r : ranges) {
    if (r->start_.node->document_ == this) r->moveTo(this);
  }
  for (Element* e : custom) {
    if (observer) observer->adopted(*e, from);
  }
}

// Keeps `byId_` right without looking at every node after each change.
void Document::treeChanged(const Node& around, std::span<Node* const> added, std::span<Node* const> removed) {
  touch();
  if (hasShadows_) shadowsChanged(around, added, removed);
  if (!hasIds_) return;
  const auto hasId = [](Node* const top) {
    for (const Node* n = top; n; n = n->next(top)) {
      if (const Element* e = asElement(n); e && !e->id().empty()) return true;
    }
    return false;
  };
  if (std::any_of(added.begin(), added.end(), hasId) || std::any_of(removed.begin(), removed.end(), hasId)) {
    if (around.root().type() == NodeType::Document) hasIds_ = false;
  }
}

void Document::sweep(std::span<Node* const> kept, const std::function<void(Node&)>& onFree) {
  std::vector<Node*> pending;
  const auto keep = [&](Node& n) {
    Node& top = n.root();
    if (top.isMarked_) return;
    top.isMarked_ = true;
    pending.push_back(&top);
  };
  keep(*this);
  for (Node* n : kept) {
    if (n && n->document_ == this) keep(*n);
  }
  for (Node* n = firstOwned_; n; n = n->nextOwned_) {
    if (n->wrapper) keep(*n);
  }
  for (const LiveRange* r : ranges_) keep(*r->start_.node);
  while (!pending.empty()) {
    Node* const top = pending.back();
    pending.pop_back();
    if (top->type() == NodeType::DocumentFragment) {
      if (Element* host = static_cast<DocumentFragment*>(top)->host_) keep(*host);
    }
    for (Node* n = top; n; n = n->next(top)) {
      n->isMarked_ = true;
      const Element* const e = asElement(n);
      if (e && e->templateContents_) keep(*e->templateContents_);
      if (e && e->shadowRoot()) keep(*e->shadowRoot());
    }
  }
  std::vector<Node*> dead;
  for (Node* n = firstOwned_; n; n = n->nextOwned_) {
    if (!n->isMarked_) dead.push_back(n);
  }
  if (!dead.empty()) {
    for (Node* n = firstOwned_; n; n = n->nextOwned_) {
      if (Element* e = asElement(n); e && e->control_) {
        Element*& form = e->control_->parserForm;
        if (form && !form->isMarked_) form = nullptr;
      }
    }
    for (Node* n : dead) onFree(*n);
  }
  isMarked_ = false;
  for (Node* n = firstOwned_; n; n = n->nextOwned_) n->isMarked_ = false;
  for (Node* n : dead) {
    removeOwned(*n);
    delete n;
  }
}

Element& Document::createElement(Namespace ns, const Atom& name) {
  Element& e = own(new Element(*this, ns, name));
  if (e.isHtml("template")) {
    e.templateContents_ = &createFragment();
    e.templateContents_->host_ = &e;
  } else if (ns == Namespace::Html && isCustomName(name.str())) {
    e.customState = CustomState::Undefined;
  }
  return e;
}

Element& Document::createElement(std::string_view nsUri, const Atom& prefix, const Atom& name) {
  const Namespace ns = nsUri == kHtmlUri     ? Namespace::Html
                       : nsUri == kSvgUri    ? Namespace::Svg
                       : nsUri == kMathMlUri ? Namespace::MathMl
                                             : Namespace::Other;
  Element& e = createElement(ns, name);
  if (ns == Namespace::Other) e.nsUri_ = Atom(nsUri);
  e.prefix_ = prefix;
  return e;
}

Text& Document::createText(std::string data) { return own(new Text(*this, std::move(data))); }
Text& Document::createCData(std::string data) {
  Text& t = createText(std::move(data));
  t.isCData = true;
  return t;
}
Comment& Document::createComment(std::string data) {
  return own(new Comment(*this, std::move(data)));
}
ProcessingInstruction& Document::createProcessingInstruction(std::string target,
                                                             std::string data) {
  ProcessingInstruction& p = own(new ProcessingInstruction(*this));
  p.target = std::move(target);
  p.data = std::move(data);
  return p;
}
DocumentFragment& Document::createFragment() { return own(new DocumentFragment(*this)); }

DocumentType& Document::createDocumentType(std::string name, std::string publicId,
                                           std::string systemId) {
  DocumentType& t = own(new DocumentType(*this));
  t.name = std::move(name);
  t.publicId = std::move(publicId);
  t.systemId = std::move(systemId);
  return t;
}

Element* Document::documentElement() const {
  Node* n = firstChild();
  while (n && n->type() != NodeType::Element) n = n->nextSibling();
  return asElement(n);
}

Element* Document::findChild(std::string_view htmlName) const {
  Element* root = documentElement();
  for (Node* n = root ? root->firstChild() : nullptr; n; n = n->nextSibling()) {
    Element* e = asElement(n);
    if (e && e->isHtml(htmlName)) return e;
  }
  return nullptr;
}

Element* Document::head() const { return findChild("head"); }

Element* Document::body() const {
  Element* body = findChild("body");
  return body ? body : findChild("frameset");
}

std::string Document::title() const {
  for (Node* n = firstChild(); n; n = n->next(this)) {
    const Element* e = asElement(n);
    if (!e || !e->isHtml("title")) continue;
    std::string out;
    bool space = false;
    for (const char c : e->textContent()) {
      if (isHtmlSpace(c)) {
        space = !out.empty();
        continue;
      }
      if (space) out += ' ';
      space = false;
      out += c;
    }
    return out;
  }
  return {};
}

Element* Document::elementById(std::string_view id) const {
  if (id.empty()) return nullptr;
  if (!hasIds_) {
    byId_.clear();
    for (Node* n = firstChild(); n; n = n->next(this)) {
      Element* e = asElement(n);
      if (e && !e->id().empty()) byId_.try_emplace(e->id().str(), e);
    }
    hasIds_ = true;
  }
  const auto it = byId_.find(id);
  return it == byId_.end() ? nullptr : it->second;
}

Element* elementInTree(const Node& at, std::string_view id) {
  const DocumentFragment* const shadow = at.document().hasShadows() ? at.shadowTree() : nullptr;
  if (!shadow) return at.document().elementById(id);
  for (Node* n = shadow->firstChild(); n && !id.empty(); n = n->next(shadow)) {
    if (Element* e = asElement(n); e && e->id() == id) return e;
  }
  return nullptr;
}

}  // namespace twb::dom
