#include "dom/dom.h"

#include <algorithm>
#include <utility>

#include "base/log.h"

namespace twb::dom {

// ---- Node ----

Node::Node(Document& document, NodeType type) : document_(&document), type_(type) {}
Node::~Node() = default;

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
bool Node::isInTemplate() const {
  const Node& r = root();
  return r.type() == NodeType::DocumentFragment && static_cast<const DocumentFragment&>(r).host();
}

bool Node::isConnected() const { return root().type_ == NodeType::Document; }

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
    document_->treeChanged(*this, added, {});
    if (document_->observer) document_->observer->childrenChanged({*this, added, {}, previous, before});
    return;
  }
  TWB_CHECK(!child.contains(*this)) << "a node cannot contain itself";
  child.remove();
  if (child.document_ != document_) document_->adopt(child);
  link(child, before);
  Node* const added[] = {&child};
  document_->treeChanged(*this, added, {});
  if (document_->observer) document_->observer->childrenChanged({*this, added, {}, child.previous_, before});
}

void Node::remove() {
  if (!parent_) return;
  Node &parent = *parent_, *const previous = previous_, *const next = next_;
  unlink();
  Node* const removed[] = {this};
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
  document_->treeChanged(*this, added, removed);
  if (document_->observer) document_->observer->childrenChanged({*this, added, removed, nullptr, nullptr});
}

void Node::replaceChild(Node& with, Node& old) {
  TWB_CHECK(old.parent_ == this);
  if (&with == &old) return;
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
  auto* own = const_cast<std::string*>(characterData());
  TWB_CHECK(own);
  std::swap(*own, data);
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
  if (!deep) return out;
  // Pairs of a node and the copy of it, whose children are still to be copied.
  std::vector<std::pair<const Node*, Node*>> pending{{this, &out}};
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
    }
  }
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
  const Atom name = attribute.name;
  std::string old;
  if (isNew) {
    attributes_.push_back(std::move(attribute));
  } else {
    old = std::exchange(it->value, std::move(attribute.value));
  }
  attributeChanged(name);
  if (Observer* o = document().observer) o->attributeChanged(*this, isNew ? attributes_.back() : *it, isNew ? nullptr : &old);
}

void Element::removeAttribute(std::string_view name) {
  const auto it = std::find_if(attributes_.begin(), attributes_.end(), [&](const Attribute& a) { return a.name == name; });
  if (it == attributes_.end()) return;
  Attribute old = std::move(*it);
  attributes_.erase(it);
  attributeChanged(old.name);
  const std::string value = std::move(old.value);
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

// ---- Document ----

Document::~Document() {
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
  while (!pending.empty()) {
    Node* const top = pending.back();
    pending.pop_back();
    for (Node* n = top; n; n = n->next(top)) {
      n->document_->removeOwned(*n);
      n->document_->hasIds_ = false;
      addOwned(*n);
      if (Element* e = asElement(n)) {
        if (e->templateContents_) pending.push_back(e->templateContents_);
        if (e->control_) e->control_->parserForm = nullptr;
      }
    }
  }
}

// Keeps `byId_` right without looking at every node after each change.
void Document::treeChanged(const Node& around, std::span<Node* const> added, std::span<Node* const> removed) {
  touch();
  if (!hasIds_) return;
  const auto hasId = [](Node* const top) {
    for (const Node* n = top; n; n = n->next(top)) {
      if (const Element* e = asElement(n); e && !e->id().empty()) return true;
    }
    return false;
  };
  if (std::any_of(added.begin(), added.end(), hasId) || std::any_of(removed.begin(), removed.end(), hasId)) {
    if (around.isConnected()) hasIds_ = false;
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
  while (!pending.empty()) {
    Node* const top = pending.back();
    pending.pop_back();
    if (top->type() == NodeType::DocumentFragment) {
      if (Element* host = static_cast<DocumentFragment*>(top)->host_) keep(*host);
    }
    for (Node* n = top; n; n = n->next(top)) {
      n->isMarked_ = true;
      if (Element* e = asElement(n); e && e->templateContents_) keep(*e->templateContents_);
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

}  // namespace twb::dom
