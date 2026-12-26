#pragma once

#include <optional>
#include <string>
#include <vector>

#include "dom/dom.h"

// What of a document can be changed by its reader: elements with `contenteditable`
// and what is in them, or all of it with `designMode`.

namespace twb::dom {

// The outermost element whose contents can be edited. All of these accept null.
bool isEditingHost(const Node* n);
// Whether it is in one, and can be changed itself.
bool isInEditing(const Node* n);
// The host that this node is, or is in; null if it is not editable.
Element* editingHostOf(const Node* n);
// Editable as text, without any markup.
bool isPlainTextHost(const Element& host);

// ---- What was changed, to take it back ----

// Everything that one action of the user has changed, in order.
class EditStep {
 public:
  void add(const Observer::Children& change);
  void add(Element& e, const Attribute& now, const std::string* before);
  void add(Node& text, const std::string& before);
  bool isEmpty() const { return changes_.empty(); }
  size_t size() const { return changes_.size(); }
  void append(EditStep later);
  // Returns false, perhaps halfway, if a script has changed too much since.
  bool undo();
  bool redo();
  // The nodes that must stay for this.
  void keep(std::vector<Node*>& out) const;

 private:
  struct Change {
    Node* node;
    std::vector<Node*> added, removed;  // if its children have changed
    Node* next = nullptr;
    std::optional<Attribute> attribute;  // else its text, if this is not set
    std::optional<std::string> before, after;
  };
  static bool apply(const Change& c, bool isBack);
  std::vector<Change> changes_;
};

}  // namespace twb::dom
