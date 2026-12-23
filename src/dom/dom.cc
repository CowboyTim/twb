#include "dom/dom.h"

#include <algorithm>

#include "base/log.h"

namespace twb::dom {

// ---- Node ----

Element* Node::parentElement() const { return asElement(parent_); }

bool Node::contains(const Node& other) const {
  for (const Node* n = &other; n; n = n->parent_) {
    if (n == this) return true;
  }
  return false;
}

void Node::insertBefore(Node& child, Node* before) {
  TWB_CHECK(!before || before->parent_ == this);
  TWB_CHECK(!child.contains(*this)) << "a node cannot contain itself";
  if (before == &child) return;
  child.remove();
  child.parent_ = this;
  child.next_ = before;
  child.previous_ = before ? before->previous_ : lastChild_;
  (child.previous_ ? child.previous_->next_ : firstChild_) = &child;
  (before ? before->previous_ : lastChild_) = &child;
}

void Node::remove() {
  if (!parent_) return;
  (previous_ ? previous_->next_ : parent_->firstChild_) = next_;
  (next_ ? next_->previous_ : parent_->lastChild_) = previous_;
  parent_ = previous_ = next_ = nullptr;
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

std::string Node::textContent() const {
  if (const Text* t = asText(this)) return t->data;
  std::string out;
  for (const Node* n = firstChild_; n; n = n->next(this)) {
    if (const Text* t = asText(n)) out += t->data;
  }
  return out;
}

// ---- Element ----

const std::string* Element::attribute(std::string_view name) const {
  for (const Attribute& a : attributes_) {
    if (a.name == name) return &a.value;
  }
  return nullptr;
}

void Element::setAttribute(const Atom& name, std::string value, const Atom& prefix) {
  const auto it = std::find_if(attributes_.begin(), attributes_.end(),
                               [&](const Attribute& a) { return a.name == name; });
  if (it != attributes_.end()) {
    it->value = std::move(value);
  } else {
    attributes_.push_back({name, std::move(value), prefix});
  }
  attributeChanged(name);
}

void Element::removeAttribute(std::string_view name) {
  if (std::erase_if(attributes_, [&](const Attribute& a) { return a.name == name; })) {
    attributeChanged(Atom(name));
  }
}

void Element::attributeChanged(const Atom& name) {
  if (name == "id") {
    const std::string* value = attribute("id");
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

template <typename T>
T& Document::own(T* node) {
  nodes_.emplace_back(node);
  return *node;
}

Element& Document::createElement(Namespace ns, const Atom& name) {
  Element& e = own(new Element(*this, ns, name));
  if (e.isHtml("template")) e.templateContents_ = &createFragment();
  return e;
}

Text& Document::createText(std::string data) { return own(new Text(*this, std::move(data))); }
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
  for (Node* n = firstChild(); n; n = n->next(this)) {
    Element* e = asElement(n);
    if (e && e->id() == id) return e;
  }
  return nullptr;
}

}  // namespace twb::dom
