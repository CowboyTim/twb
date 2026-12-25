#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/atom.h"

// The document tree. All text is UTF-8.
//
// Nodes belong to a Document and live as long as it does, also when they are
// not in the tree, or until Document::sweep() finds that nobody can reach them.
// Raw pointers to nodes are therefore safe between two sweeps.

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
enum class Namespace { Html, Svg, MathMl, Other };  // Other: see Element::nsUri()

class Node {
 public:
  virtual ~Node();
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;

  NodeType type() const { return type_; }
  Document& document() const { return *document_; }

  Node* parent() const { return parent_; }
  Node* firstChild() const { return firstChild_; }
  Node* lastChild() const { return lastChild_; }
  Node* previousSibling() const { return previous_; }
  Node* nextSibling() const { return next_; }
  Element* parentElement() const;
  bool contains(const Node& other) const;  // includes the node itself
  const Node& root() const;
  Node& root() { return const_cast<Node&>(static_cast<const Node*>(this)->root()); }
  bool isConnected() const;  // to the document
  // Among the contents of a <template>, where nothing loads or runs.
  bool isInTemplate() const;

  // Inserts before `before`, or at the end if that is null. Removes the child
  // from its present parent first. The child must not contain this node. A
  // fragment stands for its children.
  void insertBefore(Node& child, Node* before);
  void append(Node& child) { insertBefore(child, nullptr); }
  void remove();  // no effect without a parent
  // Puts the node, if there is one, in the place of all children.
  void replaceChildren(Node* with);
  // Puts the node, or a fragment's children, in the place of `old`.
  void replaceChild(Node& with, Node& old);

  // Next node in document order, staying within `root`.
  Node* next(const Node* root) const;
  Node* nextSkippingChildren(const Node* root) const;
  Node* previous(const Node* root) const;

  std::string textContent() const;
  // The data of text, comments and processing instructions; null for others.
  const std::string* characterData() const;
  void setCharacterData(std::string data);

  Node& clone(Document& into, bool deep) const;
  bool isEqual(const Node& other) const;
  // Whether this node comes before the other in document order. Both must be in
  // the same tree.
  bool precedes(const Node& other) const;

  // The JavaScript object that stands for this node, if there is one. The node
  // does not keep it alive; it clears this when it goes.
  void* wrapper = nullptr;

 protected:
  Node(Document& document, NodeType type);

 private:
  friend class Document;
  void link(Node& child, Node* before);  // without telling anyone
  void unlink();

  Document* document_;
  const NodeType type_;
  bool isMarked_ = false;  // for Document::sweep()
  Node* parent_ = nullptr;
  Node* firstChild_ = nullptr;
  Node* lastChild_ = nullptr;
  Node* previous_ = nullptr;
  Node* next_ = nullptr;
  // All nodes that belong to the document.
  Node *previousOwned_ = nullptr, *nextOwned_ = nullptr;
};

struct Attribute {
  Atom name;    // qualified, e.g. "xlink:href"; lower case in HTML elements
  std::string value;
  Atom prefix;  // "xlink", "xml" or "xmlns" on foreign elements, else empty
  Atom nsUri = {};  // only for those that scripts have put in some namespace

  Atom localName() const {
    return prefix.empty() ? name : Atom(std::string_view(name.str()).substr(prefix.str().size() + 1));
  }
  // "" if there is none.
  std::string_view ns() const;
};

// What the user or a script has done to a form control, as opposed to what its
// attributes say. See forms.h.
struct ControlState {
  std::string value;
  bool hasValue = false;    // `value` counts, not the default
  // What the user has typed, if that is not a value (yet), such as "-" for a number.
  std::string typed;
  bool isChecked = false;   // also: selected, for an <option>
  bool hasChecked = false;  // `isChecked` counts, not the attribute
  bool isIndeterminate = false;
  bool isChangedByUser = false;
  // Byte offsets into the text, see textOf(). The cursor is at `selectionEnd`, unless the
  // selection was made backwards.
  size_t selectionStart = 0, selectionEnd = 0;
  bool isBackward = false;
  float scrollX = 0, scrollY = 0;  // CSS pixels, of the text within the control
  bool isOpen = false;             // the list of a <select>
  std::string customError;
  // The form that the parser was in, which may not be an ancestor.
  Element* parserForm = nullptr;
};

class Element final : public Node {
 public:
  Namespace ns() const { return ns_; }
  std::string_view nsUri() const;  // empty for none
  const Atom& prefix() const { return prefix_; }
  const Atom& name() const { return name_; }  // local name, lower case for HTML
  bool isHtml(std::string_view name) const { return ns_ == Namespace::Html && name_ == name; }
  bool isStyle() const { return (ns_ == Namespace::Html || ns_ == Namespace::Svg) && name_ == "style"; }
  bool isScript() const { return (ns_ == Namespace::Html || ns_ == Namespace::Svg) && name_ == "script"; }

  const std::vector<Attribute>& attributes() const { return attributes_; }
  // Null if absent.
  const std::string* attribute(std::string_view name) const;
  bool hasAttribute(std::string_view name) const { return attribute(name) != nullptr; }
  // Empty if absent.
  const std::string& attributeOrEmpty(std::string_view name) const;
  void setAttribute(const Atom& name, std::string value, const Atom& prefix = Atom());
  void setAttribute(Attribute attribute);
  void removeAttribute(std::string_view name);

  // Kept up to date by setAttribute().
  const Atom& id() const { return id_; }
  const std::vector<Atom>& classes() const { return classes_; }

  // Only for <template>, whose children are kept apart from the tree.
  DocumentFragment* templateContents() const { return templateContents_; }

  Element* previousElement() const;
  Element* nextElement() const;
  Element* firstElementChild() const;

  // Null until there is something to know.
  const ControlState* controlState() const { return control_.get(); }
  ControlState& control() {
    if (!control_) control_ = std::make_unique<ControlState>();
    return *control_;
  }

  // The nonce of a script or stylesheet. Where stylesheets could find it out,
  // the attribute is made empty.
  const std::string& nonce() const { return rare_ && rare_->nonce ? *rare_->nonce : attributeOrEmpty("nonce"); }
  void setNonce(std::string nonce) { rare().nonce = std::move(nonce); }
  void hideNonce();

  // Whether the policy of the page lets the `style` attribute count. What a
  // script has set through `style` always does.
  enum class StyleCheck : uint8_t { Pending, Allowed, Forbidden };
  StyleCheck styleCheck = StyleCheck::Pending;

  // For <script>.
  bool isParserInserted = false;
  bool isAlreadyStarted = false;
  bool isForceAsync = true;
  bool hadDuplicateAttribute = false;  // in the text it was parsed from
  // The code that was set as a whole; see Trusted Types.
  std::string_view trustedText() const { return rare_ ? std::string_view(rare_->scriptText) : std::string_view(); }
  void setTrustedText(std::string text) {
    if (rare_ || !text.empty()) rare().scriptText = std::move(text);
  }

 private:
  friend class Node;
  friend class Document;
  Element(Document& d, Namespace ns, const Atom& name)
      : Node(d, NodeType::Element), ns_(ns), name_(name) {}
  void attributeChanged(const Atom& name);

  const Namespace ns_;
  Atom nsUri_;  // for Namespace::Other
  Atom prefix_;
  const Atom name_;
  std::vector<Attribute> attributes_;
  Atom id_;
  std::vector<Atom> classes_;
  DocumentFragment* templateContents_ = nullptr;
  std::unique_ptr<ControlState> control_;
  struct Rare {
    std::optional<std::string> nonce;
    std::string scriptText;
  };
  Rare& rare() {
    if (!rare_) rare_ = std::make_unique<Rare>();
    return *rare_;
  }
  std::unique_ptr<Rare> rare_;
};

class Text final : public Node {
 public:
  std::string data;
  bool isCData = false;  // written as <![CDATA[...]]>, in XML only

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
 public:
  // The <template> whose contents these are, or null.
  Element* host() const { return host_; }

 private:
  friend class Document;
  explicit DocumentFragment(Document& d) : Node(d, NodeType::DocumentFragment) {}
  Element* host_ = nullptr;
};

// Hears about every change to the nodes of a document, right after it was made.
// It must not change the document itself.
class Observer {
 public:
  virtual ~Observer() = default;
  // One operation: `removed` were, and `added` are now, between the siblings.
  struct Children {
    Node& parent;
    std::span<Node* const> added, removed;
    Node *previous, *next;
  };
  virtual void childrenChanged(const Children& change) = 0;
  virtual void attributeChanged(Element& element, const Attribute& attribute, const std::string* oldValue) = 0;
  virtual void characterDataChanged(Node& node, const std::string& oldValue) = 0;
};

enum class QuirksMode { None, Limited, Full };

class Document final : public Node {
 public:
  // While a script changes a `style` attribute through its declarations.
  bool isStyleFromScript = false;

  Document() : Node(*this, NodeType::Document) {}
  ~Document() override;

  Element& createElement(Namespace ns, const Atom& name);
  Element& createElement(std::string_view htmlName) {
    return createElement(Namespace::Html, Atom(htmlName));
  }
  // `name` is the local name. An empty URI is no namespace.
  Element& createElement(std::string_view nsUri, const Atom& prefix, const Atom& name);
  Text& createText(std::string data);
  Text& createCData(std::string data);
  Comment& createComment(std::string data);
  ProcessingInstruction& createProcessingInstruction(std::string target, std::string data);
  DocumentType& createDocumentType(std::string name, std::string publicId, std::string systemId);
  DocumentFragment& createFragment();

  // Takes the node and all in it from its document, out of its parent.
  void adopt(Node& node);

  Element* documentElement() const;  // <html>
  Element* head() const;
  Element* body() const;
  std::string title() const;  // white space collapsed
  Element* elementById(std::string_view id) const;

  // Frees the nodes that are not in the tree, except those in a tree that has a
  // node with a wrapper, or one of `kept`. Calls `onFree` for each before any goes.
  void sweep(std::span<Node* const> kept, const std::function<void(Node&)>& onFree);
  size_t nodeCount() const { return nodeCount_; }

  // Grows with every change.
  uint64_t version() const { return version_; }
  void touch() { ++version_; }

  QuirksMode quirksMode = QuirksMode::None;
  std::string url;  // absolute; empty if unknown
  std::string contentType = "text/html";
  std::string encoding = "UTF-8";
  bool isHtml = true;  // rather than XML
  bool isXmlDocument = false;  // scripts see an XMLDocument
  Observer* observer = nullptr;

 private:
  friend class Node;
  friend class Element;
  template <typename T>
  T& own(T* node);
  void addOwned(Node& node);
  void removeOwned(Node& node);
  Element* findChild(std::string_view htmlName) const;
  void treeChanged(const Node& around, std::span<Node* const> added, std::span<Node* const> removed);

  Node* firstOwned_ = nullptr;
  size_t nodeCount_ = 0;
  uint64_t version_ = 0;
  // The first element with each id; built when needed.
  mutable std::unordered_map<std::string_view, Element*> byId_;
  mutable bool hasIds_ = false;
};

inline constexpr std::string_view kHtmlUri = "http://www.w3.org/1999/xhtml";
inline constexpr std::string_view kSvgUri = "http://www.w3.org/2000/svg";
inline constexpr std::string_view kMathMlUri = "http://www.w3.org/1998/Math/MathML";
inline constexpr std::string_view kXmlUri = "http://www.w3.org/XML/1998/namespace";
inline constexpr std::string_view kXmlnsUri = "http://www.w3.org/2000/xmlns/";
inline constexpr std::string_view kXlinkUri = "http://www.w3.org/1999/xlink";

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

// Where an element of SVG refers to, or null.
inline const std::string* svgHref(const Element& e) {
  const std::string* const s = e.attribute("href");
  return s ? s : e.attribute("xlink:href");
}
// Where a link goes to, or null if the element is not a link.
inline const std::string* linkAddress(const Element& e) {
  if (e.isHtml("a") || e.isHtml("area")) return e.attribute("href");
  return e.ns() == Namespace::Svg && e.name() == "a" ? svgHref(e) : nullptr;
}

constexpr bool isHtmlSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

}  // namespace twb::dom
