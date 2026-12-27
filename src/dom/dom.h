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
#include "base/content.h"

// The document tree. All text is UTF-8.
//
// Nodes belong to a Document and live as long as it does, also when they are
// not in the tree, or until Document::sweep() finds that nobody can reach them.
// Raw pointers to nodes are therefore safe between two sweeps.

namespace twb::dom {

class Document;
class DocumentFragment;
class Element;
class LiveRange;
class Selection;
struct Position;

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
  friend class Element;
  friend class DocumentFragment;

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
  // As parent() and root(), but going on from a shadow root to its host.
  Node* parentOrHost() const;
  const Node& outerRoot() const;
  bool isConnected() const;  // to the document, perhaps through shadow roots
  // The shadow root whose tree this node is in, or null.
  DocumentFragment* shadowTree() const;
  // The slot that shows this child of a shadow host, or null.
  Element* assignedSlot() const;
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
  // As next(), but with the tree in each shadow root, right after its host.
  Node* nextWithShadows(const Node* root) const;

  // The tree that is shown: the children of a host are those of its shadow root,
  // those of a slot are what is assigned to it. Null: this node is not shown, or
  // the parent is no element.
  Element* flatParent() const;
  Node* flatFirstChild() const;
  Node* flatNextSibling() const;

  std::string textContent() const;
  // The data of text, comments and processing instructions; null for others.
  const std::string* characterData() const;
  void setCharacterData(std::string data);
  // The same for a part of it. In bytes; see range.h for what that means to positions.
  void replaceData(size_t at, size_t count, std::string_view with);
  // Joins texts that are next to each other in here, and drops those that are empty.
  void normalize();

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
  void changeData(std::string data, size_t at, size_t removed, size_t added);
  void link(Node& child, Node* before);  // without telling anyone
  void unlink();

  Document* document_;
  const NodeType type_;
  bool isMarked_ = false;  // for Document::sweep()
  bool hasManualSlot_ = false;  // see Element::assign()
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
// A file that the user has chosen. Of its path, only the name is known here.
struct File {
  Content content;
  std::string name, type;
  double modified = 0;  // milliseconds since 1970
};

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
  std::vector<std::shared_ptr<const File>> files;  // of <input type=file>
  // What the user can take back, and do again: whole texts with what was selected.
  struct Past {
    std::string text;
    size_t from = 0, to = 0;
  };
  std::vector<Past> past, future;
  size_t textAfter = 0;    // a hash of what the last change has left
  bool isTyping = false;   // that was one of several that count as one
  // The form that the parser was in, which may not be an ancestor.
  Element* parserForm = nullptr;
};

// What is wrong with a control.
struct Validity {
  bool valueMissing = false, typeMismatch = false, patternMismatch = false, tooLong = false, tooShort = false,
       rangeUnderflow = false, rangeOverflow = false, stepMismatch = false, badInput = false, customError = false;
  bool isValid() const {
    return !(valueMissing || typeMismatch || patternMismatch || tooLong || tooShort || rangeUnderflow ||
             rangeOverflow || stepMismatch || badInput || customError);
  }
  std::string message;  // for the user; empty if valid
};

// What a control adds to the data of its form.
struct FormEntry {
  std::string name, value;
  bool isFile = false;
  std::string fileName, fileType;
  Content content = {};  // of a file, instead of the value
};

// A custom element that is a control of a form. Its script says what it is worth.
struct CustomControl {
  std::optional<std::string> value;  // is sent under the name of the element
  std::vector<FormEntry> entries;    // or these instead
  Validity validity;
  // What the element has been told last. The form is only to be compared with.
  const Element* form = nullptr;
  bool isDisabled = false;
};

struct ShadowInit {
  bool isOpen = true;
  bool delegatesFocus = false;
  bool isManual = false;  // slots are only filled by a script
  bool isClonable = false;
  bool isSerializable = false;
};

// How far an element is on the way to being a custom one.
enum class CustomState : uint8_t { None, Undefined, Failed, Custom };
// Whether a script may give it a shadow root.
bool canHaveShadow(const Element& e);
// Whether an element with this name could be a custom one, such as "x-tabs".
bool isCustomName(std::string_view s);

class Element final : public Node {
 public:
  ~Element() override;
  Namespace ns() const { return ns_; }
  std::string_view nsUri() const;  // empty for none
  const Atom& prefix() const { return prefix_; }
  void setPrefix(const Atom& p) { prefix_ = p; }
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
  // For a <template> that stands for a shadow root while it is parsed.
  void setTemplateContents(DocumentFragment& f) { templateContents_ = &f; }

  DocumentFragment* shadowRoot() const { return rare_ ? rare_->shadow : nullptr; }
  DocumentFragment& attachShadow(const ShadowInit& init);  // there must be none

  // For a <slot>: what it shows instead of its own children. Empty if it is in no
  // shadow tree.
  std::span<Node* const> assignedNodes() const;
  // What it may show in a shadow tree that has its slots filled by hand.
  void assign(std::vector<Node*> nodes);

  CustomState customState = CustomState::None;
  // Null for elements that are no control.
  CustomControl* customControl() const { return rare_ ? rare_->control.get() : nullptr; }
  void makeCustomControl() { rare().control = std::make_unique<CustomControl>(); }
  // The name that this element was made with if it extends another, else empty.
  const Atom& isValue() const;
  void setIsValue(const Atom& name) { rare().is = name; }
  // What :state() asks for.
  std::span<const Atom> states() const { return rare_ ? std::span<const Atom>(rare_->states) : std::span<const Atom>(); }
  void setStates(std::vector<Atom> states);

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
  friend class DocumentFragment;
  Element(Document& d, Namespace ns, const Atom& name)
      : Node(d, NodeType::Element), ns_(ns), name_(name) {}
  void attributeChanged(const Atom& name);
  void beforeAttribute(const Atom& name);
  void slotAttributeChanged(std::string_view name, const std::string* old);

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
    DocumentFragment* shadow = nullptr;
    std::vector<Node*> manualNodes;  // for a <slot>
    Atom is;
    std::vector<Atom> states;
    std::unique_ptr<CustomControl> control;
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
  // What comes after this many bytes goes into a new one, which is returned.
  Text& split(size_t at);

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
  // The <template> whose contents these are, or the host of this shadow root, or null.
  Element* host() const { return host_; }

  bool isShadow() const { return shadow_ != nullptr; }
  // Only for shadow roots.
  const ShadowInit& init() const { return shadow_->init; }
  std::span<Element* const> slots() const { return shadow_->slots; }  // in tree order
  // Made by the parser, and not claimed by a script yet.
  bool isDeclarative = false;
  bool isAvailableToInternals = false;

 private:
  friend class Node;
  friend class Element;
  friend class Document;
  explicit DocumentFragment(Document& d) : Node(d, NodeType::DocumentFragment) {}
  struct Assigned {
    Element* slot;
    size_t index;
  };
  using Lists = std::unordered_map<const Element*, std::vector<Node*>>;
  struct Shadow {
    ShadowInit init;
    std::vector<Element*> slots;
    // Which node goes where; made when needed.
    bool isFilled = false;
    std::unordered_map<const Node*, Assigned> assigned;
    Lists lists;
  };
  Element* slotFor(const Node& child) const;
  Lists fill() const;
  void ensureFilled() const;
  void findSlots();
  // After a change of the slots: tells which of them show something else now.
  void slotsChanged();

  Element* host_ = nullptr;
  std::unique_ptr<Shadow> shadow_;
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
  // Something else is assigned to the slot.
  virtual void slotChanged(Element&) {}
  // A custom element has come here from another document.
  virtual void adopted(Element&, Document& /*from*/) {}
  // The parser needs an element with such a name, and has put it into the tree with its
  // attributes. These two may run scripts, which may change anything. The first returns
  // null if nobody has defined the name.
  virtual Element* createCustomElement(const Atom& /*name*/) { return nullptr; }
  virtual void customElementInserted(Element&) {}
  // What the definition of a custom element says about it.
  virtual bool mayHaveShadow(const Element&) { return true; }
};

enum class QuirksMode { None, Limited, Full };

class Document final : public Node {
 public:
  // While a script changes a `style` attribute through its declarations.
  bool isStyleFromScript = false;

  Document();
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
  // Whether any element has, or had, a shadow root.
  bool hasShadows() const { return hasShadows_; }

  // Grows with every change.
  uint64_t version() const { return version_; }
  void touch() { ++version_; }

  QuirksMode quirksMode = QuirksMode::None;
  std::string url;  // absolute; empty if unknown
  std::string contentType = "text/html";
  std::string encoding = "UTF-8";
  bool isHtml = true;  // rather than XML
  bool isXmlDocument = false;  // scripts see an XMLDocument
  bool isInDesignMode = false;  // all of it can be edited
  Observer* observer = nullptr;
  Selection& selection() const { return *selection_; }
  // Moves the node there, together with the positions in and right around it.
  void moveKeepingRanges(Node& node, Node& parent, Node* before);

 private:
  friend class Node;
  friend class Text;
  friend class LiveRange;
  // See range.h.
  void moveRanges(Node& parent, size_t added, std::span<Node* const> removed, const Node* previous);
  void textChanged(Node& text, const std::string& old, size_t at, size_t removed, size_t added);
  void moveRangesBetween(Node& from, uint32_t fromOffset, Node& to, uint32_t toOffset, bool includesStart);
  void movePosition(const Position& from, const Position& to);
  friend class Element;
  friend class DocumentFragment;
  template <typename T>
  T& own(T* node);
  void addOwned(Node& node);
  void removeOwned(Node& node);
  Element* findChild(std::string_view htmlName) const;
  void treeChanged(const Node& around, std::span<Node* const> added, std::span<Node* const> removed);
  void shadowsChanged(const Node& around, std::span<Node* const> added, std::span<Node* const> removed);
  void slotChanged(Element& slot) {
    if (observer) observer->slotChanged(slot);
  }

  std::vector<LiveRange*> ranges_;
  std::unique_ptr<Selection> selection_;
  Node* firstOwned_ = nullptr;
  size_t nodeCount_ = 0;
  uint64_t version_ = 0;
  bool hasShadows_ = false;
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
// The shadow root of this node itself, or null.
inline DocumentFragment* asShadowRoot(Node* n) {
  if (!n || n->type() != NodeType::DocumentFragment) return nullptr;
  auto* const f = static_cast<DocumentFragment*>(n);
  return f->isShadow() ? f : nullptr;
}
inline const DocumentFragment* asShadowRoot(const Node* n) { return asShadowRoot(const_cast<Node*>(n)); }
// The first element with this id in the same tree as `at`: the document or a shadow tree.
Element* elementInTree(const Node& at, std::string_view id);
// Whether `inner` is within `outer`, or in a shadow tree within it.
bool containsWithShadows(const Node& outer, const Node& inner);
// `node`, or the host around it, that code which knows `seenFrom` may see.
Node* retarget(Node* node, const Node& seenFrom);
inline Element* retarget(Element* e, const Node& seenFrom) {
  return static_cast<Element*>(retarget(static_cast<Node*>(e), seenFrom));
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
