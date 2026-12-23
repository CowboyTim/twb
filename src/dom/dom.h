#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "base/atom.h"

// The document tree. All text is UTF-8.
//
// Nodes belong to their Document and live as long as it does, also when they
// are not in the tree. (The JavaScript garbage collector will change that.)
// Raw pointers to nodes are therefore safe while the document exists.

namespace twb::dom {

class Document;
class DocumentFragment;
class Element;

enum class NodeType {
  Document,
  DocumentType,
  DocumentFragment,
  Element,
  Text,
  Comment,
  ProcessingInstruction
};
enum class Namespace { Html, Svg, MathMl };

class Node {
 public:
  virtual ~Node() = default;
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;

  NodeType type() const { return type_; }
  Document& document() const { return document_; }

  Node* parent() const { return parent_; }
  Node* firstChild() const { return firstChild_; }
  Node* lastChild() const { return lastChild_; }
  Node* previousSibling() const { return previous_; }
  Node* nextSibling() const { return next_; }
  Element* parentElement() const;
  bool contains(const Node& other) const;  // includes the node itself

  // Inserts before `before`, or at the end if that is null. Removes the child
  // from its present parent first. The child must not contain this node.
  void insertBefore(Node& child, Node* before);
  void append(Node& child) { insertBefore(child, nullptr); }
  void remove();  // no effect without a parent

  // Next node in document order, staying within `root`.
  Node* next(const Node* root) const;
  Node* nextSkippingChildren(const Node* root) const;

  std::string textContent() const;

 protected:
  Node(Document& document, NodeType type) : document_(document), type_(type) {}

 private:
  Document& document_;
  const NodeType type_;
  Node* parent_ = nullptr;
  Node* firstChild_ = nullptr;
  Node* lastChild_ = nullptr;
  Node* previous_ = nullptr;
  Node* next_ = nullptr;
};

struct Attribute {
  Atom name;    // qualified, e.g. "xlink:href"; lower case in HTML elements
  std::string value;
  Atom prefix;  // "xlink", "xml" or "xmlns" on foreign elements, else empty
};

class Element final : public Node {
 public:
  Namespace ns() const { return ns_; }
  const Atom& name() const { return name_; }  // local name, lower case for HTML
  bool isHtml(std::string_view name) const { return ns_ == Namespace::Html && name_ == name; }

  const std::vector<Attribute>& attributes() const { return attributes_; }
  // Null if absent.
  const std::string* attribute(std::string_view name) const;
  bool hasAttribute(std::string_view name) const { return attribute(name) != nullptr; }
  void setAttribute(const Atom& name, std::string value, const Atom& prefix = Atom());
  void removeAttribute(std::string_view name);

  // Kept up to date by setAttribute().
  const Atom& id() const { return id_; }
  const std::vector<Atom>& classes() const { return classes_; }

  // Only for <template>, whose children are kept apart from the tree.
  DocumentFragment* templateContents() const { return templateContents_; }

  Element* previousElement() const;
  Element* nextElement() const;
  Element* firstElementChild() const;

 private:
  friend class Document;
  Element(Document& d, Namespace ns, const Atom& name)
      : Node(d, NodeType::Element), ns_(ns), name_(name) {}
  void attributeChanged(const Atom& name);

  const Namespace ns_;
  const Atom name_;
  std::vector<Attribute> attributes_;
  Atom id_;
  std::vector<Atom> classes_;
  DocumentFragment* templateContents_ = nullptr;
};

class Text final : public Node {
 public:
  std::string data;

 private:
  friend class Document;
  Text(Document& d, std::string s) : Node(d, NodeType::Text), data(std::move(s)) {}
};

class Comment final : public Node {
 public:
  std::string data;

 private:
  friend class Document;
  Comment(Document& d, std::string s) : Node(d, NodeType::Comment), data(std::move(s)) {}
};

class ProcessingInstruction final : public Node {
 public:
  std::string target, data;

 private:
  friend class Document;
  explicit ProcessingInstruction(Document& d) : Node(d, NodeType::ProcessingInstruction) {}
};

class DocumentType final : public Node {
 public:
  std::string name, publicId, systemId;

 private:
  friend class Document;
  explicit DocumentType(Document& d) : Node(d, NodeType::DocumentType) {}
};

class DocumentFragment final : public Node {
 private:
  friend class Document;
  explicit DocumentFragment(Document& d) : Node(d, NodeType::DocumentFragment) {}
};

enum class QuirksMode { None, Limited, Full };

class Document final : public Node {
 public:
  Document() : Node(*this, NodeType::Document) {}

  Element& createElement(Namespace ns, const Atom& name);
  Element& createElement(std::string_view htmlName) {
    return createElement(Namespace::Html, Atom(htmlName));
  }
  Text& createText(std::string data);
  Comment& createComment(std::string data);
  ProcessingInstruction& createProcessingInstruction(std::string target, std::string data);
  DocumentType& createDocumentType(std::string name, std::string publicId, std::string systemId);
  DocumentFragment& createFragment();

  Element* documentElement() const;  // <html>
  Element* head() const;
  Element* body() const;
  std::string title() const;  // white space collapsed
  Element* elementById(std::string_view id) const;

  QuirksMode quirksMode = QuirksMode::None;
  std::string url;  // absolute; empty if unknown

 private:
  template <typename T>
  T& own(T* node);
  Element* findChild(std::string_view htmlName) const;

  std::vector<std::unique_ptr<Node>> nodes_;
};

// Checked downcasts: null if the node is null or of another type.
inline Element* asElement(Node* n) {
  return n && n->type() == NodeType::Element ? static_cast<Element*>(n) : nullptr;
}
inline const Element* asElement(const Node* n) {
  return n && n->type() == NodeType::Element ? static_cast<const Element*>(n) : nullptr;
}
inline Text* asText(Node* n) {
  return n && n->type() == NodeType::Text ? static_cast<Text*>(n) : nullptr;
}
inline const Text* asText(const Node* n) {
  return n && n->type() == NodeType::Text ? static_cast<const Text*>(n) : nullptr;
}

constexpr bool isHtmlSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

}  // namespace twb::dom
