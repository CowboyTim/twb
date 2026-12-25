#include <algorithm>
#include <ctime>

#include "base/strings.h"
#include "bindings/custom_elements.h"
#include "bindings/glue.h"
#include "csp/sandbox.h"
#include "bindings/node_util.h"
#include "bindings/scripts.h"
#include "html/parser.h"
#include "html/serialize.h"
#include "html/xml_parser.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;
using dom::NodeType;

// ---- Names ----

bool isValidName(std::string_view s) {
  if (s.empty()) return false;
  const auto isStart = [](char ch) { return isAsciiAlnum(ch) ? !isAsciiDigit(ch) : ch == '_' || ch == ':' || static_cast<uint8_t>(ch) >= 0x80; };
  return isStart(s[0]) && std::all_of(s.begin(), s.end(), [&](char ch) { return isStart(ch) || isAsciiDigit(ch) || ch == '-' || ch == '.'; });
}

bool splitName(Context& c, const std::optional<std::string>& givenUri, const std::string& name, QualifiedName& out) {
  if (!isValidName(name)) return c.throwDom("InvalidCharacterError", "'" + name + "' is no valid name"), false;
  out.uri = givenUri.value_or("");
  const size_t colon = name.find(':');
  if (colon != std::string::npos) {
    if (colon == 0 || colon + 1 == name.size() || name.find(':', colon + 1) != std::string::npos) {
      return c.throwDom("InvalidCharacterError", "'" + name + "' is no valid name"), false;
    }
    out.prefix = name.substr(0, colon);
  }
  out.local = colon == std::string::npos ? name : name.substr(colon + 1);
  const bool isXmlns = name == "xmlns" || out.prefix == "xmlns";
  if ((!out.prefix.empty() && out.uri.empty()) || (out.prefix == "xml" && out.uri != dom::kXmlUri) ||
      isXmlns != (out.uri == dom::kXmlnsUri)) {
    return c.throwDom("NamespaceError", "the prefix does not fit the namespace"), false;
  }
  return true;
}

// ---- Changing the tree ----

namespace {

const char* const kHierarchy = "HierarchyRequestError";

bool isParent(const Node& n) {
  return n.type() == NodeType::Document || n.type() == NodeType::DocumentFragment || n.type() == NodeType::Element;
}

int elementCount(const Node& parent) {
  int n = 0;
  for (const Node* ch = parent.firstChild(); ch; ch = ch->nextSibling()) n += ch->type() == NodeType::Element ? 1 : 0;
  return n;
}
bool hasAfter(const Node* from, NodeType type) {
  for (; from; from = from->nextSibling()) {
    if (from->type() == type) return true;
  }
  return false;
}
bool hasBefore(const Node* child, NodeType type) {
  for (const Node* n = child ? child->previousSibling() : nullptr; n; n = n->previousSibling()) {
    if (n->type() == type) return true;
  }
  return false;
}

// Whether the node may go before `child`, or in its place.
bool checkInsertion(Context& c, const Node& parent, const Node& node, const Node* child, bool replaces) {
  const auto fail = [&](const char* why) { return c.throwDom(kHierarchy, why), false; };
  if (!isParent(parent)) return fail("this node cannot have children");
  if (node.contains(parent)) return fail("the node would be inside of itself");
  // The contents of a <template> belong to it.
  for (const Node* root = &parent.root(); root->type() == NodeType::DocumentFragment;) {
    const Element* host = static_cast<const dom::DocumentFragment*>(root)->host();
    if (!host) break;
    if (node.contains(*host)) return fail("the node would be inside of itself");
    root = &host->root();
  }
  if (child && child->parent() != &parent) return c.throwDom("NotFoundError", "the reference is no child of this node"), false;
  if (node.type() == NodeType::Document) return fail("a document cannot be inside of a node");
  const bool inDocument = parent.type() == NodeType::Document;
  if (node.type() == NodeType::Text && inDocument) return fail("a document cannot have text");
  if (node.type() == NodeType::DocumentType && !inDocument) return fail("a doctype has to be in a document");
  if (!inDocument) return true;
  const Node* following = replaces ? child->nextSibling() : child;
  const Element* root = static_cast<const dom::Document&>(parent).documentElement();
  const bool hasOther = root && !(replaces && root == child);
  const bool doctypeFollows = hasAfter(following, NodeType::DocumentType);
  const auto checkElement = [&] { return hasOther || doctypeFollows ? fail("a document has one element, after the doctype") : true; };
  if (node.type() == NodeType::DocumentFragment) {
    if (elementCount(node) > 1 || hasAfter(node.firstChild(), NodeType::Text)) return fail("a document has one element");
    return elementCount(node) == 0 || checkElement();
  }
  if (node.type() == NodeType::Element) return checkElement();
  if (node.type() == NodeType::DocumentType) {
    for (const Node* n = parent.firstChild(); n; n = n->nextSibling()) {
      if (n->type() == NodeType::DocumentType && !(replaces && n == child)) return fail("a document has one doctype");
    }
    if (hasBefore(child, NodeType::Element) || (!child && root)) return fail("the doctype comes first");
  }
  return true;
}

void adoptInto(Node& node, dom::Document& d) {
  if (&node.document() != &d) d.adopt(node);
}

// The nodes, and texts for all else, as one node.
Node* oneNode(Context& c, dom::Document& d, std::span<const Value> values) {
  VM& vm = c.vm();
  std::vector<Node*> nodes;
  for (const Value v : values) {
    Node* n = objectOf<Node>(c, v, Id::Node);
    if (!n) {
      TRY(const std::string s, toText(vm, v));
      n = &d.createText(s);
    }
    nodes.push_back(n);
  }
  if (nodes.size() == 1) return nodes[0];
  dom::DocumentFragment& f = d.createFragment();
  for (Node* n : nodes) {
    if (!checkInsertion(c, f, *n, nullptr, false)) return nullptr;
    adoptInto(*n, d);
    f.append(*n);
  }
  return &f;
}

bool isAmong(const Node* n, std::span<const Value> values, Context& c) {
  return std::any_of(values.begin(), values.end(), [&](Value v) { return objectOf<Node>(c, v, Id::Node) == n; });
}

}  // namespace

Node* insert(Context& c, Node& parent, Node& node, Node* child) {
  if (!checkInsertion(c, parent, node, child, false)) return nullptr;
  if (child == &node) child = node.nextSibling();
  adoptInto(node, parent.document());
  parent.insertBefore(node, child);
  return &node;
}

// ---- Node ----

uint32_t Node_nodeType(Context&, Node& self) {
  switch (self.type()) {
    case NodeType::Element: return 1;
    case NodeType::Text: return static_cast<dom::Text&>(self).isCData ? 4 : 3;
    case NodeType::ProcessingInstruction: return 7;
    case NodeType::Comment: return 8;
    case NodeType::Document: return 9;
    case NodeType::DocumentType: return 10;
    case NodeType::DocumentFragment: return 11;
  }
  return 0;
}
std::string Node_nodeName(Context& c, Node& self) {
  switch (self.type()) {
    case NodeType::Element: return Element_tagName(c, static_cast<Element&>(self));
    case NodeType::Text: return static_cast<dom::Text&>(self).isCData ? "#cdata-section" : "#text";
    case NodeType::ProcessingInstruction: return static_cast<dom::ProcessingInstruction&>(self).target;
    case NodeType::Comment: return "#comment";
    case NodeType::Document: return "#document";
    case NodeType::DocumentType: return static_cast<dom::DocumentType&>(self).name;
    case NodeType::DocumentFragment: return "#document-fragment";
  }
  return "";
}
std::string Node_baseURI(Context& c, Node& self) { return &self.document() == &c.document() ? c.baseUrl().href() : self.document().url; }
bool Node_isConnected(Context&, Node& self) { return self.isConnected(); }
dom::Document* Node_ownerDocument(Context&, Node& self) { return self.type() == NodeType::Document ? nullptr : &self.document(); }
Node* Node_getRootNode(Context& c, Node& self, Value options) {
  VM& vm = c.vm();
  TRY(const Value composed, member(vm, options, "composed"));
  return toBoolean(composed) ? const_cast<Node*>(&self.outerRoot()) : &self.root();
}
Node* Node_parentNode(Context&, Node& self) { return self.parent(); }
Element* Node_parentElement(Context&, Node& self) { return self.parentElement(); }
bool Node_hasChildNodes(Context&, Node& self) { return self.firstChild() != nullptr; }
Collection* Node_childNodes(Context& c, Node& self) {
  return c.part(self, "childNodes", [&] {
    return makeCollection(c, Id::NodeList, self, [&self](std::vector<Node*>& out) {
      for (Node* n = self.firstChild(); n; n = n->nextSibling()) out.push_back(n);
    });
  });
}
Node* Node_firstChild(Context&, Node& self) { return self.firstChild(); }
Node* Node_lastChild(Context&, Node& self) { return self.lastChild(); }
Node* Node_previousSibling(Context&, Node& self) { return self.previousSibling(); }
Node* Node_nextSibling(Context&, Node& self) { return self.nextSibling(); }
std::optional<std::string> Node_nodeValue(Context&, Node& self) {
  const std::string* data = self.characterData();
  return data ? std::optional(*data) : std::nullopt;
}
void Node_set_nodeValue(Context&, Node& self, const std::optional<std::string>& value) {
  if (self.characterData()) self.setCharacterData(value.value_or(""));
}
std::optional<std::string> Node_textContent(Context&, Node& self) {
  if (self.type() == NodeType::Document || self.type() == NodeType::DocumentType) return std::nullopt;
  if (const std::string* data = self.characterData()) return *data;
  return self.textContent();
}
void Node_set_textContent(Context& c, Node& self, const std::optional<std::string>& value) {
  if (self.characterData()) return Node_set_nodeValue(c, self, value);
  if (!isParent(self) || self.type() == NodeType::Document) return;
  self.replaceChildren(value && !value->empty() ? &self.document().createText(*value) : nullptr);
}
void Node_normalize(Context&, Node& self) {
  for (Node* n = self.next(&self); n;) {
    Node* following = n->next(&self);
    if (dom::Text* t = dom::asText(n); t && !t->isCData) {
      std::string all = t->data;
      for (dom::Text* more; (more = dom::asText(t->nextSibling())) && !more->isCData;) {
        all += more->data;
        following = more->next(&self);
        more->remove();
      }
      if (all.empty()) {
        t->remove();
      } else if (all != t->data) {
        t->setCharacterData(std::move(all));
      }
    }
    n = following;
  }
}
Node* Node_cloneNode(Context& c, Node& self, bool deep) {
  if (dom::asShadowRoot(&self)) return c.throwDom("NotSupportedError", "a shadow root cannot be copied");
  if (self.type() == NodeType::Document) {
    dom::Document& d = c.createDocument();
    const auto& from = static_cast<dom::Document&>(self);
    d.url = from.url;
    d.isHtml = from.isHtml;
    d.isXmlDocument = from.isXmlDocument;
    d.contentType = from.contentType;
    d.encoding = from.encoding;
    d.quirksMode = from.quirksMode;
    for (Node* n = deep ? self.firstChild() : nullptr; n; n = n->nextSibling()) d.append(n->clone(d, true));
    return &d;
  }
  Node& copy = self.clone(self.document(), deep);
  if (!self.isInTemplate()) c.customReactions().upgradeWithin(copy);
  return &copy;
}
bool Node_isEqualNode(Context&, Node& self, Node* other) { return other && self.isEqual(*other); }
bool Node_isSameNode(Context&, Node& self, Node* other) { return &self == other; }
uint32_t Node_compareDocumentPosition(Context&, Node& self, Node* other) {
  if (&self == other) return 0;
  if (&self.root() != &other->root()) return 0x01 | 0x20 | (&self < other ? 0x04 : 0x02);
  if (other->contains(self)) return 0x08 | 0x02;
  if (self.contains(*other)) return 0x10 | 0x04;
  return other->precedes(self) ? 0x02 : 0x04;
}
bool Node_contains(Context&, Node& self, Node* other) { return other && self.contains(*other); }

namespace {

const Element* elementFor(const Node& n) {
  if (n.type() == NodeType::Document) return static_cast<const dom::Document&>(n).documentElement();
  const Element* e = dom::asElement(&n);
  return e ? e : n.parentElement();
}
std::string namespaceFor(const Node& n, const std::string& prefix) {
  if (prefix == "xml" && elementFor(n)) return std::string(dom::kXmlUri);
  if (prefix == "xmlns" && elementFor(n)) return std::string(dom::kXmlnsUri);
  for (const Element* e = elementFor(n); e; e = e->parentElement()) {
    if (!e->nsUri().empty() && e->prefix() == prefix) return std::string(e->nsUri());
    for (const dom::Attribute& a : e->attributes()) {
      if (prefix.empty() ? a.name == "xmlns" : a.name == "xmlns:" + prefix) return a.value;
    }
  }
  return "";
}
std::optional<std::string> orNull(std::string s) { return s.empty() ? std::nullopt : std::optional(std::move(s)); }

}  // namespace

std::optional<std::string> Node_lookupPrefix(Context&, Node& self, const std::optional<std::string>& uri) {
  if (!uri || uri->empty()) return std::nullopt;
  for (const Element* e = elementFor(self); e; e = e->parentElement()) {
    if (e->nsUri() == *uri && !e->prefix().empty()) return e->prefix().str();
    for (const dom::Attribute& a : e->attributes()) {
      if (a.name.str().starts_with("xmlns:") && a.value == *uri) return a.name.str().substr(6);
    }
  }
  return std::nullopt;
}
std::optional<std::string> Node_lookupNamespaceURI(Context&, Node& self, const std::optional<std::string>& prefix) {
  return orNull(namespaceFor(self, prefix.value_or("")));
}
bool Node_isDefaultNamespace(Context&, Node& self, const std::optional<std::string>& uri) { return namespaceFor(self, "") == uri.value_or(""); }

Node* Node_insertBefore(Context& c, Node& self, Node* node, Node* child) { return insert(c, self, *node, child); }
Node* Node_appendChild(Context& c, Node& self, Node* node) { return insert(c, self, *node, nullptr); }
Node* Node_replaceChild(Context& c, Node& self, Node* node, Node* child) {
  if (!checkInsertion(c, self, *node, child, true)) return nullptr;
  if (node == child) return child;
  adoptInto(*node, self.document());
  self.replaceChild(*node, *child);
  return child;
}
Node* Node_removeChild(Context& c, Node& self, Node* child) {
  if (child->parent() != &self) return c.throwDom("NotFoundError", "this is no child of the node");
  child->remove();
  return child;
}

// ---- ParentNode, ChildNode and so on ----

Collection* ParentNode_children(Context& c, Node& self) {
  return c.part(self, "children", [&] {
    return makeCollection(c, Id::HTMLCollection, self, [&self](std::vector<Node*>& out) {
      for (Node* n = self.firstChild(); n; n = n->nextSibling()) {
        if (n->type() == NodeType::Element) out.push_back(n);
      }
    });
  });
}
Element* ParentNode_firstElementChild(Context&, Node& self) {
  for (Node* n = self.firstChild(); n; n = n->nextSibling()) {
    if (Element* e = dom::asElement(n)) return e;
  }
  return nullptr;
}
Element* ParentNode_lastElementChild(Context&, Node& self) {
  for (Node* n = self.lastChild(); n; n = n->previousSibling()) {
    if (Element* e = dom::asElement(n)) return e;
  }
  return nullptr;
}
uint32_t ParentNode_childElementCount(Context&, Node& self) { return static_cast<uint32_t>(elementCount(self)); }
void ParentNode_prepend(Context& c, Node& self, std::span<const Value> nodes) {
  if (Node* n = oneNode(c, self.document(), nodes)) insert(c, self, *n, self.firstChild());
}
void ParentNode_append(Context& c, Node& self, std::span<const Value> nodes) {
  if (Node* n = oneNode(c, self.document(), nodes)) insert(c, self, *n, nullptr);
}
void ParentNode_replaceChildren(Context& c, Node& self, std::span<const Value> nodes) {
  Node* n = oneNode(c, self.document(), nodes);
  if (!n || !checkInsertion(c, self, *n, nullptr, false)) return;
  self.replaceChildren(n);
}

void ChildNode_before(Context& c, Node& self, std::span<const Value> nodes) {
  Node* parent = self.parent();
  if (!parent) return;
  Node* previous = self.previousSibling();
  while (previous && isAmong(previous, nodes, c)) previous = previous->previousSibling();
  if (Node* n = oneNode(c, self.document(), nodes)) insert(c, *parent, *n, previous ? previous->nextSibling() : parent->firstChild());
}
void ChildNode_after(Context& c, Node& self, std::span<const Value> nodes) {
  Node* parent = self.parent();
  if (!parent) return;
  Node* following = self.nextSibling();
  while (following && isAmong(following, nodes, c)) following = following->nextSibling();
  if (Node* n = oneNode(c, self.document(), nodes)) insert(c, *parent, *n, following);
}
void ChildNode_replaceWith(Context& c, Node& self, std::span<const Value> nodes) {
  Node* parent = self.parent();
  if (!parent) return;
  Node* following = self.nextSibling();
  while (following && isAmong(following, nodes, c)) following = following->nextSibling();
  Node* n = oneNode(c, self.document(), nodes);
  if (!n) return;
  if (self.parent() == parent) {
    Node_replaceChild(c, *parent, n, &self);
  } else {
    insert(c, *parent, *n, following);
  }
}
void ChildNode_remove(Context&, Node& self) { self.remove(); }

Element* NonDocumentTypeChildNode_previousElementSibling(Context&, Node& self) {
  for (Node* n = self.previousSibling(); n; n = n->previousSibling()) {
    if (Element* e = dom::asElement(n)) return e;
  }
  return nullptr;
}
Element* NonDocumentTypeChildNode_nextElementSibling(Context&, Node& self) {
  for (Node* n = self.nextSibling(); n; n = n->nextSibling()) {
    if (Element* e = dom::asElement(n)) return e;
  }
  return nullptr;
}

// ---- Text ----

namespace {

bool replaceData(Context& c, Node& n, uint32_t offset, uint32_t count, const std::string& with) {
  const std::string& data = *n.characterData();
  const size_t length = utf16Length(data);
  if (offset > length) return c.throwDom("IndexSizeError", "the offset is beyond the end"), false;
  const size_t from = toByteOffset(data, offset), to = toByteOffset(data, std::min<size_t>(length, size_t{offset} + count));
  n.setCharacterData(data.substr(0, from) + with + data.substr(to));
  return true;
}

}  // namespace

std::string CharacterData_data(Context&, Node& self) { return *self.characterData(); }
void CharacterData_set_data(Context&, Node& self, const std::string& value) { self.setCharacterData(value); }
uint32_t CharacterData_length(Context&, Node& self) { return static_cast<uint32_t>(utf16Length(*self.characterData())); }
std::string CharacterData_substringData(Context& c, Node& self, uint32_t offset, uint32_t count) {
  const std::string& data = *self.characterData();
  const size_t length = utf16Length(data);
  if (offset > length) return c.throwDom("IndexSizeError", "the offset is beyond the end");
  const size_t from = toByteOffset(data, offset);
  return data.substr(from, toByteOffset(data, std::min<size_t>(length, size_t{offset} + count)) - from);
}
void CharacterData_appendData(Context&, Node& self, const std::string& data) { self.setCharacterData(*self.characterData() + data); }
void CharacterData_insertData(Context& c, Node& self, uint32_t offset, const std::string& data) { replaceData(c, self, offset, 0, data); }
void CharacterData_deleteData(Context& c, Node& self, uint32_t offset, uint32_t count) { replaceData(c, self, offset, count, ""); }
void CharacterData_replaceData(Context& c, Node& self, uint32_t offset, uint32_t count, const std::string& data) {
  replaceData(c, self, offset, count, data);
}
dom::Text* Text_new(Context& c, const std::string& data) { return &c.document().createText(data); }
dom::Text* Text_splitText(Context& c, dom::Text& self, uint32_t offset) {
  if (offset > utf16Length(self.data)) return c.throwDom("IndexSizeError", "the offset is beyond the end");
  const size_t at = toByteOffset(self.data, offset);
  dom::Text& t = self.document().createText(self.data.substr(at));
  if (self.parent()) self.parent()->insertBefore(t, self.nextSibling());
  self.setCharacterData(self.data.substr(0, at));
  return &t;
}
std::string Text_wholeText(Context&, dom::Text& self) {
  const dom::Text* first = &self;
  while (const dom::Text* t = dom::asText(first->previousSibling())) first = t;
  std::string out;
  for (; first; first = dom::asText(first->nextSibling())) out += first->data;
  return out;
}
dom::Comment* Comment_new(Context& c, const std::string& data) { return &c.document().createComment(data); }
std::string ProcessingInstruction_target(Context&, dom::ProcessingInstruction& self) { return self.target; }
std::string DocumentType_name(Context&, dom::DocumentType& self) { return self.name; }
std::string DocumentType_publicId(Context&, dom::DocumentType& self) { return self.publicId; }
std::string DocumentType_systemId(Context&, dom::DocumentType& self) { return self.systemId; }
dom::DocumentFragment* DocumentFragment_new(Context& c) { return &c.document().createFragment(); }
Element* DocumentFragment_getElementById(Context&, dom::DocumentFragment& self, const std::string& id) {
  for (Node* n = &self; n; n = n->next(&self)) {
    if (Element* e = dom::asElement(n); e && !id.empty() && e->id() == id) return e;
  }
  return nullptr;
}

// ---- Document ----

dom::Document* Document_new(Context& c) {
  dom::Document& d = c.createDocument();
  d.isHtml = false;
  d.contentType = "application/xml";
  return &d;
}
DOMImplementation* Document_implementation(Context& c, dom::Document& self) {
  return c.part(self, "implementation", [&] { return c.make<DOMImplementation>(Id::DOMImplementation); });
}
std::string Document_URL(Context&, dom::Document& self) { return self.url; }
std::string Document_documentURI(Context&, dom::Document& self) { return self.url; }
std::string Document_compatMode(Context&, dom::Document& self) { return self.quirksMode == dom::QuirksMode::Full ? "BackCompat" : "CSS1Compat"; }
std::string Document_characterSet(Context&, dom::Document& self) { return self.encoding; }
std::string Document_charset(Context&, dom::Document& self) { return self.encoding; }
std::string Document_inputEncoding(Context&, dom::Document& self) { return self.encoding; }
std::string Document_contentType(Context&, dom::Document& self) { return self.contentType; }
dom::DocumentType* Document_doctype(Context&, dom::Document& self) {
  for (Node* n = self.firstChild(); n; n = n->nextSibling()) {
    if (n->type() == NodeType::DocumentType) return static_cast<dom::DocumentType*>(n);
  }
  return nullptr;
}
Element* Document_documentElement(Context&, dom::Document& self) { return self.documentElement(); }
Collection* Document_getElementsByTagName(Context& c, dom::Document& self, const std::string& name) { return byTagName(c, self, name); }
Collection* Document_getElementsByTagNameNS(Context& c, dom::Document& self, const std::optional<std::string>& uri, const std::string& name) {
  return byTagNameNs(c, self, uri, name);
}
Collection* Document_getElementsByClassName(Context& c, dom::Document& self, const std::string& names) { return byClassName(c, self, names); }
Element* Document_getElementById(Context&, dom::Document& self, const std::string& id) { return id.empty() ? nullptr : self.elementById(id); }

namespace {
std::optional<std::string> extending(Context& c, Value options) {
  VM& vm = c.vm();
  TRY(const Value is, member(vm, options, "is"));
  if (is.isUndefined()) return std::nullopt;
  return toText(vm, is);
}
}  // namespace
Element* Document_createElement(Context& c, dom::Document& self, const std::string& name, Value options) {
  if (!isValidName(name)) return c.throwDom("InvalidCharacterError", "'" + name + "' is no valid name");
  VM& vm = c.vm();
  TRY(const std::optional<std::string> is, extending(c, options));
  if (self.isHtml) return createElement(c, self, dom::kHtmlUri, Atom(), Atom(toAsciiLower(name)), is);
  return createElement(c, self, self.contentType == "application/xhtml+xml" ? dom::kHtmlUri : "", Atom(), Atom(name), is);
}
Element* Document_createElementNS(Context& c, dom::Document& self, const std::optional<std::string>& uri, const std::string& name, Value options) {
  QualifiedName q;
  if (!splitName(c, uri, name, q)) return nullptr;
  VM& vm = c.vm();
  TRY(const std::optional<std::string> is, extending(c, options));
  return createElement(c, self, q.uri, Atom(q.prefix), Atom(q.local), is);
}
dom::DocumentFragment* Document_createDocumentFragment(Context&, dom::Document& self) { return &self.createFragment(); }
dom::Text* Document_createCDATASection(Context& c, dom::Document& self, const std::string& data) {
  if (self.isHtml) return c.throwDom("NotSupportedError", "this is no XML document");
  if (data.find("]]>") != std::string::npos) return c.throwDom("InvalidCharacterError", "']]>' must not be in it");
  return &self.createCData(data);
}
dom::Text* Document_createTextNode(Context&, dom::Document& self, const std::string& data) { return &self.createText(data); }
dom::Comment* Document_createComment(Context&, dom::Document& self, const std::string& data) { return &self.createComment(data); }
dom::ProcessingInstruction* Document_createProcessingInstruction(Context& c, dom::Document& self, const std::string& target, const std::string& data) {
  if (!isValidName(target) || data.find("?>") != std::string::npos) return c.throwDom("InvalidCharacterError", "this is not allowed");
  return &self.createProcessingInstruction(target, data);
}
Node* Document_importNode(Context& c, dom::Document& self, Node* node, bool deep) {
  if (node->type() == NodeType::Document) return c.throwDom("NotSupportedError", "a document cannot be imported");
  if (dom::asShadowRoot(node)) return c.throwDom("NotSupportedError", "a shadow root cannot be imported");
  Node& copy = node->clone(self, deep);
  c.customReactions().upgradeWithin(copy);
  return &copy;
}
Node* Document_adoptNode(Context& c, dom::Document& self, Node* node) {
  if (node->type() == NodeType::Document) return c.throwDom("NotSupportedError", "a document cannot be adopted");
  if (dom::asShadowRoot(node)) return c.throwDom("HierarchyRequestError", "a shadow root cannot be adopted");
  // The contents of a template stay with it.
  if (node->type() == NodeType::DocumentFragment && static_cast<dom::DocumentFragment*>(node)->host()) return node;
  if (node->parent()) node->remove();
  adoptInto(*node, self);
  return node;
}

Location* Document_location(Context& c, dom::Document& self) {
  return &self == &c.document() ? c.single("location", [&] { return c.make<Location>(Id::Location); }) : nullptr;
}
std::string Document_domain(Context& c, dom::Document&) { return c.url().host(); }
void Document_set_domain(Context& c, dom::Document&, const std::string&) {
  domError(c, "SecurityError", "a document keeps its origin");
}
std::string Document_referrer(Context& c, dom::Document&) { return c.referrer; }
namespace {
bool mayUseCookies(Context& c, const dom::Document& d) {
  if (&d != &c.document()) return false;
  if (c.origin() != "null") return c.origin().starts_with("http");
  if (c.sandbox() & csp::kNoOrigin) c.throwDom("SecurityError", "a page without an origin has no cookies");
  return false;
}
}  // namespace
std::string Document_cookie(Context& c, dom::Document& self) { return mayUseCookies(c, self) ? c.client().cookies() : ""; }
void Document_set_cookie(Context& c, dom::Document& self, const std::string& value) {
  if (mayUseCookies(c, self)) c.client().setCookie(value);
}
std::string Document_lastModified(Context&, dom::Document&) {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
  ::gmtime_r(&now, &tm);
  char out[32];
  std::strftime(out, sizeof out, "%m/%d/%Y %H:%M:%S", &tm);
  return out;
}
std::string Document_readyState(Context& c, dom::Document& self) { return &self == &c.document() ? c.readyState : "complete"; }
std::string Document_title(Context&, dom::Document& self) { return self.title(); }
void Document_set_title(Context&, dom::Document& self, const std::string& value) {
  Element* title = nullptr;
  for (Node* n = &self; n && !title; n = n->next(&self)) {
    if (Element* e = dom::asElement(n); e && e->isHtml("title")) title = e;
  }
  if (!title) {
    Element* head = self.head();
    if (!head) return;
    title = &self.createElement("title");
    head->append(*title);
  }
  title->replaceChildren(value.empty() ? nullptr : &self.createText(value));
}
std::string Document_dir(Context&, dom::Document& self) { return self.documentElement() ? self.documentElement()->attributeOrEmpty("dir") : ""; }
void Document_set_dir(Context&, dom::Document& self, const std::string& value) {
  if (Element* e = self.documentElement()) e->setAttribute(Atom("dir"), value);
}
Element* Document_body(Context&, dom::Document& self) { return self.body(); }
void Document_set_body(Context& c, dom::Document& self, Element* value) {
  if (!value || (!value->isHtml("body") && !value->isHtml("frameset"))) return domError(c, kHierarchy, "this is no body");
  Element* root = self.documentElement();
  if (!root) return domError(c, kHierarchy, "the document has no element");
  if (Element* old = self.body()) {
    if (old != value) Node_replaceChild(c, *root, value, old);
  } else {
    insert(c, *root, *value, nullptr);
  }
}
Element* Document_head(Context&, dom::Document& self) { return self.head(); }

namespace {
template <typename F>
Collection* documentList(Context& c, dom::Document& d, const char* name, F filter) {
  return c.part(d, name, [&] { return elementsBelow(c, d, filter); });
}
}  // namespace
Collection* Document_images(Context& c, dom::Document& self) {
  return documentList(c, self, "images", [](const Element& e) { return e.isHtml("img"); });
}
Collection* Document_links(Context& c, dom::Document& self) {
  return documentList(c, self, "links", [](const Element& e) { return (e.isHtml("a") || e.isHtml("area")) && e.hasAttribute("href"); });
}
Collection* Document_forms(Context& c, dom::Document& self) {
  return documentList(c, self, "forms", [](const Element& e) { return e.isHtml("form"); });
}
Collection* Document_scripts(Context& c, dom::Document& self) {
  return documentList(c, self, "scripts", [](const Element& e) { return e.isHtml("script"); });
}
Collection* Document_embeds(Context& c, dom::Document& self) {
  return documentList(c, self, "embeds", [](const Element& e) { return e.isHtml("embed"); });
}
Collection* Document_plugins(Context& c, dom::Document& self) { return Document_embeds(c, self); }
Collection* Document_applets(Context& c, dom::Document& self) {
  return documentList(c, self, "applets", [](const Element&) { return false; });
}
Collection* Document_anchors(Context& c, dom::Document& self) {
  return documentList(c, self, "anchors", [](const Element& e) { return e.isHtml("a") && e.hasAttribute("name"); });
}
Collection* Document_getElementsByName(Context& c, dom::Document& self, const std::string& name) {
  return makeCollection(c, Id::NodeList, self, [&self, name](std::vector<Node*>& out) {
    for (Node* n = &self; n; n = n->next(&self)) {
      const Element* e = dom::asElement(n);
      const std::string* own = e ? e->attribute("name") : nullptr;
      if (own && *own == name) out.push_back(n);
    }
  });
}
Element* Document_currentScript(Context& c, dom::Document& self) {
  Element* const e = &self == &c.document() ? c.scripts().current() : nullptr;
  return e && !e->shadowTree() ? e : nullptr;
}
dom::Document* Document_open(Context& c, dom::Document& self, Value, Value) {
  if (!self.isHtml) return c.throwDom("InvalidStateError", "this is an XML document");
  if (&self == &c.document() && c.isMakingElement()) return c.throwDom("InvalidStateError", "the parser is making an element");
  &self == &c.document() ? c.client().openDocument() : c.openDocument(self);
  return &self;
}
void Document_close(Context& c, dom::Document& self) {
  if (!self.isHtml) return domError(c, "InvalidStateError", "this is an XML document");
  if (&self == &c.document() && c.isMakingElement()) return domError(c, "InvalidStateError", "the parser is making an element");
  &self == &c.document() ? c.client().closeDocument() : c.closeDocument(self);
}
namespace {
void write(Context& c, dom::Document& self, std::span<const Value> parts, const char* sink, const char* end) {
  std::string all;
  bool isTrusted = true;
  for (const Value v : parts) {
    const auto* t = objectOf<TrustedText>(c, v, Id::TrustedHTML);
    isTrusted &= t != nullptr;
    all += t ? t->text : toText(c.vm(), v);
    if (c.vm().hasException()) return;
  }
  if (!isTrusted) all = checkUntrusted(c, all, TrustedKind::Html, sink);
  if (c.vm().hasException()) return;
  if (!self.isHtml) return domError(c, "InvalidStateError", "this is an XML document");
  if (&self == &c.document() && c.isMakingElement()) return domError(c, "InvalidStateError", "the parser is making an element");
  &self == &c.document() ? c.client().writeDocument(all + end) : c.writeDocument(self, all + end);
}
}  // namespace
void Document_write(Context& c, dom::Document& self, std::span<const Value> parts) { write(c, self, parts, "Document write", ""); }
void Document_writeln(Context& c, dom::Document& self, std::span<const Value> parts) { write(c, self, parts, "Document writeln", "\n"); }
Value Document_defaultView(Context& c, dom::Document& self) { return &self == &c.document() ? Value(c.global()) : Value::null(); }
bool Document_hasFocus(Context&, dom::Document&) { return true; }
Element* Document_activeElement(Context& c, dom::Document& self) {
  if (&self != &c.document()) return nullptr;
  Element* const focused = c.client().focused();
  Element* const e = focused ? dom::retarget(focused, self) : nullptr;
  return e ? e : self.body() ? self.body() : self.documentElement();
}
Element* Document_scrollingElement(Context&, dom::Document& self) {
  return self.quirksMode == dom::QuirksMode::Full ? self.body() : self.documentElement();
}
bool Document_hidden(Context&, dom::Document&) { return false; }
std::string Document_visibilityState(Context&, dom::Document&) { return "visible"; }
Element* elementFromPoint(Context& c, Node& root, double x, double y) {
  const css::Viewport v = c.client().viewport();
  if (&root.document() != &c.document() || x < 0 || y < 0 || x > static_cast<double>(v.width) || y > static_cast<double>(v.height)) return nullptr;
  Element* e = c.client().elementAt(static_cast<float>(x), static_cast<float>(y));
  return e ? dom::retarget(e, root) : root.document().documentElement();
}
Element* Document_elementFromPoint(Context& c, dom::Document& self, double x, double y) { return elementFromPoint(c, self, x, y); }
Value elementsFromPoint(Context& c, Node& from, double x, double y) {
  Array* const out = c.vm().array();
  const css::Viewport v = c.client().viewport();
  if (&from.document() != &c.document() || x < 0 || y < 0 || x > static_cast<double>(v.width) || y > static_cast<double>(v.height)) return out;
  Element* const root = from.document().documentElement();
  const Element* last = nullptr;
  bool hasRoot = root == nullptr;
  for (Element* e : c.client().elementsAt(static_cast<float>(x), static_cast<float>(y))) {
    e = dom::retarget(e, from);
    if (e == std::exchange(last, e)) continue;
    out->push(toJs(c, e));
    hasRoot |= e == root;
  }
  if (!hasRoot) out->push(toJs(c, root));
  return out;
}
Value Document_elementsFromPoint(Context& c, dom::Document& self, double x, double y) { return elementsFromPoint(c, self, x, y); }
bool Document_execCommand(Context&, dom::Document&, const std::string&, bool, const std::string&) { return false; }

// ---- Other documents ----

dom::DocumentType* DOMImplementation_createDocumentType(Context& c, DOMImplementation&, const std::string& name, const std::string& publicId,
                                                        const std::string& systemId) {
  return &c.document().createDocumentType(name, publicId, systemId);
}
dom::Document* DOMImplementation_createDocument(Context& c, DOMImplementation&, const std::optional<std::string>& uri, const std::string& name,
                                                dom::DocumentType* doctype) {
  QualifiedName q;
  if (!name.empty() && !splitName(c, uri, name, q)) return nullptr;
  dom::Document& d = *Document_new(c);
  d.isXmlDocument = true;
  d.contentType = uri == std::string(dom::kHtmlUri) ? "application/xhtml+xml" : uri == std::string(dom::kSvgUri) ? "image/svg+xml" : "application/xml";
  if (doctype) {
    adoptInto(*doctype, d);
    d.append(*doctype);
  }
  if (!name.empty()) d.append(d.createElement(q.uri, Atom(q.prefix), Atom(q.local)));
  return &d;
}
dom::Document* DOMImplementation_createHTMLDocument(Context& c, DOMImplementation&, const std::optional<std::string>& title) {
  dom::Document& d = c.createDocument();
  d.append(d.createDocumentType("html", "", ""));
  Element& html = d.createElement("html");
  Element& head = d.createElement("head");
  d.append(html);
  html.append(head);
  if (title) {
    Element& t = d.createElement("title");
    head.append(t);
    t.append(d.createText(*title));
  }
  html.append(d.createElement("body"));
  return &d;
}
bool DOMImplementation_hasFeature(Context&, DOMImplementation&) { return true; }

Plain* DOMParser_new(Context& c) { return c.make<Plain>(Id::DOMParser); }
dom::Document* DOMParser_parseFromString(Context& c, Plain&, const std::string& text, const std::string& type) {
  if (type != "text/html" && type != "text/xml" && type != "application/xml" && type != "application/xhtml+xml" && type != "image/svg+xml") {
    return c.vm().throwTypeError("'" + type + "' is no type that can be parsed");
  }
  dom::Document& d = c.createDocument();
  d.url = c.url().href();
  d.contentType = type;
  if (type != "text/html") {
    if (const auto error = html::parseXml(d, text)) html::replaceWithError(d, *error);
    return &d;
  }
  html::Parser parser(d);
  parser.write(text);
  parser.finish();
  for (Node* n = &d; n; n = n->next(&d)) {
    if (Element* e = dom::asElement(n)) e->isAlreadyStarted = true;
  }
  return &d;
}
Plain* XMLSerializer_new(Context& c) { return c.make<Plain>(Id::XMLSerializer); }
std::string XMLSerializer_serializeToString(Context&, Plain&, Node* root) { return html::serializeXml(*root, true); }

// ---- DOMException ----

DOMException* DOMException_new(Context& c, const std::string& message, const std::string& name) {
  return static_cast<DOMException*>(c.domException(name.c_str(), message));
}
std::string DOMException_name(Context&, DOMException& self) { return self.name; }
std::string DOMException_message(Context&, DOMException& self) { return self.message; }
uint32_t DOMException_code(Context&, DOMException& self) {
  static constexpr std::pair<const char*, uint32_t> kCodes[] = {
      {"IndexSizeError", 1}, {"HierarchyRequestError", 3}, {"WrongDocumentError", 4}, {"InvalidCharacterError", 5},
      {"NoModificationAllowedError", 7}, {"NotFoundError", 8}, {"NotSupportedError", 9}, {"InUseAttributeError", 10},
      {"InvalidStateError", 11}, {"SyntaxError", 12}, {"InvalidModificationError", 13}, {"NamespaceError", 14},
      {"InvalidAccessError", 15}, {"SecurityError", 18}, {"NetworkError", 19}, {"AbortError", 20}, {"URLMismatchError", 21},
      {"QuotaExceededError", 22}, {"TimeoutError", 23}, {"DataCloneError", 25}};
  for (const auto& [name, code] : kCodes) {
    if (self.name == name) return code;
  }
  return 0;
}

}  // namespace twb::bindings
