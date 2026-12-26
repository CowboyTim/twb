#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "dom/dom.h"

// Positions between nodes and in text, which stay where they are when the tree changes.

namespace twb::dom {

struct Position {
  Node* node = nullptr;
  uint32_t offset = 0;  // in text: UTF-16 units; else how many children come before
  bool operator==(const Position&) const = default;
};

uint32_t indexOf(const Node& child);  // among its siblings
// The largest offset in there.
uint32_t lengthOf(const Node& n);
// In the UTF-8 of a node with text.
size_t byteOffset(const Position& p);
// Less than, equal to or greater than 0. Both must be in the same tree.
int compare(const Position& a, const Position& b);
// The same, but one may be in a shadow tree within what the other is in.
int compareShown(const Position& a, const Position& b);
// Runs visit(node) for the nodes that are at least partly between the two, with those in shadow trees.
void eachBetween(const Position& from, const Position& to, const std::function<void(Node&)>& visit);

// The same as a list, with what of each text it is, in bytes.
using Between = std::unordered_map<const Node*, std::pair<size_t, size_t>>;
Between nodesBetween(const Position& from, const Position& to);

class Selection;

// Two positions in the same tree, the first not after the second.
class LiveRange {
 public:
  explicit LiveRange(Document& d);
  LiveRange(const LiveRange&) = delete;
  LiveRange& operator=(const LiveRange&) = delete;
  ~LiveRange();

  // Only null if their document is gone.
  const Position& start() const { return start_; }
  const Position& end() const { return end_; }
  bool isCollapsed() const { return start_ == end_; }
  void set(const Position& start, const Position& end);

  // As for nodes.
  void* wrapper = nullptr;

 private:
  friend class Document;
  friend class Selection;
  void moveTo(Document* d);
  Document* document_ = nullptr;
  Selection* selection_ = nullptr;  // that this is
  Position start_, end_;
};

// What the user or a script has selected in a document.
class Selection {
 public:
  explicit Selection(Document& d) : document_(d) {}
  ~Selection();

  // Null if there is none. For one that is not all in the tree of the document, it is where
  // the hosts of the shadow trees are.
  const std::shared_ptr<LiveRange>& range() const { return range_; }
  bool isBackwards() const { return isBackwards_; }
  Position anchor() const { return !range_ ? Position() : isBackwards_ ? range_->end() : range_->start(); }
  Position focus() const { return !range_ ? Position() : isBackwards_ ? range_->start() : range_->end(); }
  // Where it really is, in order. Null nodes if there is none.
  Position shownStart() const { return shown_[0] ? shown_[0]->start() : range_ ? range_->start() : Position(); }
  Position shownEnd() const { return shown_[1] ? shown_[1]->start() : range_ ? range_->end() : Position(); }
  Position shownAnchor() const { return isBackwards_ ? shownEnd() : shownStart(); }
  Position shownFocus() const { return isBackwards_ ? shownStart() : shownEnd(); }

  // Follows this range from now on. Null: nothing is selected.
  void take(std::shared_ptr<LiveRange> range, bool isBackwards = false);
  // These may be in shadow trees of the document.
  void set(const Position& anchor, const Position& focus);
  void clear() { take(nullptr); }

  // Something about it is different. Must not change the document or the selection.
  std::function<void()> onChange;
  // Grows with every change.
  uint64_t version() const { return version_; }

 private:
  friend class Document;
  friend class LiveRange;
  void moved();  // one of the ranges is somewhere else
  void changed();
  Document& document_;
  std::shared_ptr<LiveRange> range_;
  std::unique_ptr<LiveRange> shown_[2];  // only if not both are in the tree of the document
  bool isBackwards_ = false;
  uint64_t version_ = 0;
};

}  // namespace twb::dom
