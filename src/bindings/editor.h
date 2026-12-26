#pragma once

#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "bindings/context.h"
#include "dom/editing.h"
#include "dom/range.h"

// Changes what the user or a script has selected in an editable part of a page. The rules
// are those of https://w3c.github.io/editing/docs/execCommand/, with its names in comments
// where they say more.

namespace twb::bindings {

// Those that give text a look. The names of the others are only text.
enum class Look : uint8_t {
  BackColor, Bold, CreateLink, FontName, FontSize, ForeColor, HiliteColor, Italic, Strikethrough, Subscript, Superscript, Underline, Unlink,
};

// What a document remembers from one command to the next.
struct EditMemory {
  bool usesCss = false;
  std::string separator = "div";
  // How the next text has to look, as long as the selection stays where it is ("overrides").
  std::unordered_map<Look, bool> states;
  std::unordered_map<Look, std::string> values;
  std::unique_ptr<dom::LiveRange> place;

  // What can be taken back, and done again.
  struct Step {
    dom::EditStep changes;
    std::string kind;
    dom::Position before[2], after[2];  // the selection; only good for nodes that are kept
  };
  std::vector<Step> done, undone;
  dom::EditStep* recording = nullptr;
  void keep(std::vector<dom::Node*>& out) const;
};

class Editor {
 public:
  using Node = dom::Node;
  using Element = dom::Element;
  using Position = dom::Position;
  using Value = std::optional<std::string>;
  using Nodes = std::vector<Node*>;
  using Test = std::function<bool(Node*)>;

  // Begins with the selection of the document.
  Editor(Context& c, dom::Document& d);

  // Of the commands of execCommand(), in lower case.
  static bool knows(std::string_view command);
  static bool isAlwaysEnabled(std::string_view command);
  bool isEnabled(std::string_view command) const;
  bool isIndeterminate(std::string_view command);
  bool state(std::string_view command);
  std::string value(std::string_view command);
  // Changes the document and the selection. Returns false if the value is no good.
  bool run(std::string_view command, const std::string& value);
  // The host that all of the selection is in, or null.
  Element* host() const;
  const dom::LiveRange& range() const { return *range_; }
  bool hasRange() const { return hasRange_; }

 private:
  struct Deletion {
    bool mergesBlocks = true, stripsWrappers = true, isForwards = true;
  };
  struct Known {
    Node* node;
    Look look;
    Value value;
  };
  struct Override {
    Look look;
    std::optional<bool> state;
    Value value;
  };

  // ---- editor.cc: what nodes are, and moving them ----

  const css::ComputedStyle* styleOf(const Node* n);
  bool isBlock(const Node* n);
  bool isInline(const Node* n) { return n && !isBlock(n); }
  bool isShownWhiteSpace(const Node& text);
  bool isHollow(const Node* n);  // a paragraph with nothing in it, not even a line
  bool isEmptySpace(const Node* n);  // "collapsed whitespace node"
  bool endsBlock(const Element& br);  // "collapsed line break"
  bool isExtraBreak(const Node* n);  // "extraneous line break"
  bool isVisible(const Node* n);
  bool isInvisible(const Node* n) { return n && !isVisible(n); }
  bool holdsBlockOpen(const Node* n, int depth = 0);  // "collapsed block prop"
  bool isSameHost(const Node* a, const Node* b) const;
  bool hasVisibleChild(const Node& n);
  bool hasEditableDescendant(const Node& n) const;
  Element& create(std::string_view name) { return document_.createElement(name); }

  Position start() const { return range_->start(); }
  Position end() const { return range_->end(); }
  void select(const Position& a, const Position& b) { range_->set(a, b); }
  void collapse(const Position& p) { range_->set(p, p); }
  // Where the selection starts.
  void put(Node& n);
  void move(Node& n, Node& parent, Node* before);
  void removeUnwrapped(Node& n);  // leaves its children in its place
  Node* rename(Node* e, std::string_view name);
  void removeBreaksBefore(Node& n);
  void removeBreaksAtEnd(Node& n);
  Node* wrap(Nodes nodes, const Test& isGoodSibling, const std::function<Node*()>& make);
  bool isAllowedIn(const Node* child, const Node* parent) const;
  bool isAllowed(std::string_view child, const Node* parent) const;
  bool isAllowedIn(const Node* child, std::string_view parent) const;
  void fixAncestors(Node* n);  // "fix disallowed ancestors"
  void splitParent(Nodes nodes);
  void unwrap(Node& n);  // "remove a node, preserving its descendants"
  Nodes contained(const Position& a, const Position& b, const Test& is, bool withInner = false) const;
  Node* blockOf(Node* n);

  // ---- editor_look.cc ----

  std::unordered_map<const Node*, bool> known_;
  bool isInSelection(Node* n, int depth = 0);  // "effectively contained"
  Nodes selected(const Test& is);
  Nodes formattable();
  bool isFormattable(Node* n);
  bool areEqual(Look k, const Value& a, const Value& b);
  bool areAlike(Look k, const Value& a, const Value& b);  // "loosely equivalent"
  Value effective(Node* n, Look k);
  Value specified(Node* n, Look k);
  void reorder(Node* n, Look k, const Value& v);
  std::vector<Known> record(const Nodes& nodes);
  void restore(const std::vector<Known>& values);
  Nodes clear(Element& e, Look k);
  void pushDown(Node* n, Look k, const Value& v);
  void force(Node* n, Look k, const Value& v, std::string_view name = {}, int depth = 0);
  std::string elementFor(Look k, const std::string& v) const;
  void setLook(Look k, const Value& v);
  bool lookState(Look k);
  std::string lookValue(Look k);
  bool isLookMixed(Look k, bool isToggle);
  static std::string legacySizeOf(const std::string& size);
  bool runLook(Look k, std::string value);
  void removeFormat();
  void unlink();
  void checkPlace();
  std::optional<bool> stateOverride(Look k);
  Value valueOverride(Look k);
  void setStateOverride(Look k, std::optional<bool> v);
  void setValueOverride(Look k, const Value& v);
  std::vector<Override> overrides();
  std::vector<Override> looks();  // "record current states and values"
  void restore(const std::vector<Override>& looks);

  // ---- editor_text.cc ----

  bool followsBreak(Node* n);
  bool precedesBreak(Node* n);
  void tidySpace(Node* n, uint32_t offset, bool fixesCollapsed = true);  // "canonicalize whitespace"
  Position lastEquivalent(Position p);
  Position firstEquivalent(Position p);
  void erase(const Deletion& how);  // "delete the selection"
  void eraseBackward();
  void eraseForward();
  void insertText(const std::string& text);
  void insertRun(const std::string& text);
  void insertParagraph();
  void insertLineBreak();
  void insertHtml(const std::string& html);
  void insertImage(const std::string& url);
  void insertRule();

  // ---- editor_blocks.cc ----

  bool isBlockStart(const Position& p);
  bool isBlockEnd(const Position& p);
  std::pair<Position, Position> extended(Position a, Position b);  // "block-extend"
  std::pair<Position, Position> extended() { return extended(start(), end()); }
  void normalizeSublists(Node* item);
  Nodes itemsAround();
  std::string listState();
  void toggleList(std::string_view name);
  void indent(Nodes nodes);
  void indent();
  void outdent(Node* n, int depth = 0);
  void outdent();
  std::string alignmentOf(Node* n);
  void justify(const std::string& alignment);
  Nodes shownLeaves();
  std::string blockNameOf(Node* n);
  bool formatBlock(std::string value);

  bool runBlock(std::string_view command, const std::string& value);

  Context& c_;
  dom::Document& document_;
  EditMemory& memory_;
  std::unique_ptr<dom::LiveRange> range_;
  bool hasRange_ = false;
  std::unordered_map<const Element*, css::ComputedStyle> styles_;
  uint64_t stylesAt_ = 0;
};

// Helpers of all parts.
using Names = std::initializer_list<std::string_view>;
bool isOneOf(std::string_view s, Names names);
bool isOne(const dom::Node* n, Names names);
bool isParagraphBreaker(const dom::Node* n);  // "prohibited paragraph child"
bool isIndentation(const dom::Node* n);
bool isSimpleIndentation(const dom::Node* n);
bool isSingleLine(const dom::Node* n);  // "single-line container"
bool isSingleLineNoList(const dom::Node* n);
std::string styleText(const dom::Element& e, std::string_view property);
std::vector<std::string> styleNames(const dom::Element& e);
void setStyleText(dom::Element& e, std::string_view property, std::string_view value);
void dropEmptyStyle(dom::Element& e);
dom::Node* childAt(const dom::Position& p);          // that comes after it, or null
dom::Node* childBefore(const dom::Position& p);
dom::Position before(const dom::Node& n);
dom::Position after(const dom::Node& n);
inline dom::Position endOf(dom::Node& n) { return {&n, dom::lengthOf(n)}; }
std::vector<dom::Node*> childrenOf(const dom::Node& n);
// From the root to the parent.
std::vector<dom::Node*> ancestorsOf(const dom::Node* n);

}  // namespace twb::bindings
