#include "dom/editing.h"

#include <algorithm>

#include "base/strings.h"

namespace twb::dom {

namespace {

enum class State { Inherit, True, PlainText, False };

State stateOf(const Element& e) {
  const std::string* const v = e.ns() == Namespace::Html ? e.attribute("contenteditable") : nullptr;
  if (!v) return State::Inherit;
  if (v->empty() || equalsIgnoreAsciiCase(*v, "true")) return State::True;
  if (equalsIgnoreAsciiCase(*v, "plaintext-only")) return State::PlainText;
  return equalsIgnoreAsciiCase(*v, "false") ? State::False : State::Inherit;
}

// Whether it can be edited, if its parent can.
bool goesAlong(const Node& n) {
  const Element* const e = asElement(&n);
  if (!e) return n.parentElement() && n.parentElement()->ns() == Namespace::Html;
  if (e->ns() == Namespace::Html) return stateOf(*e) != State::False;
  return (e->ns() == Namespace::Svg && e->name() == "svg") || (e->ns() == Namespace::MathMl && e->name() == "math");
}

}  // namespace

bool isEditingHost(const Node* n) {
  const Element* const e = asElement(n);
  if (!e || e->ns() != Namespace::Html) return false;
  const State s = stateOf(*e);
  if (s == State::True || s == State::PlainText) return true;
  return e->document().isInDesignMode && e->parent() == &e->document();
}

Element* editingHostOf(const Node* n) {
  for (; n; n = n->parent()) {
    if (isEditingHost(n)) return const_cast<Element*>(asElement(n));
    if (!goesAlong(*n)) return nullptr;
  }
  return nullptr;
}

bool isInEditing(const Node* n) { return n && !isEditingHost(n) && goesAlong(*n) && editingHostOf(n->parent()); }

bool isPlainTextHost(const Element& host) { return stateOf(host) == State::PlainText; }

// ---- EditStep ----

void EditStep::add(const Observer::Children& c) {
  Change& one = changes_.emplace_back(Change{.node = &c.parent});
  one.added.assign(c.added.begin(), c.added.end());
  one.removed.assign(c.removed.begin(), c.removed.end());
  one.next = c.next;
}

void EditStep::add(Element& e, const Attribute& now, const std::string* before) {
  Change& one = changes_.emplace_back(Change{.node = &e});
  one.attribute = now;
  const std::string* const after = e.attribute(now.name.str());
  if (before) one.before = *before;
  if (after) one.after = *after;
}

void EditStep::add(Node& text, const std::string& before) {
  // Of what is typed only the first and the last text matter.
  if (!changes_.empty() && changes_.back().node == &text && changes_.back().before && !changes_.back().attribute) {
    changes_.back().after = *text.characterData();
    return;
  }
  Change& one = changes_.emplace_back(Change{.node = &text});
  one.before = before;
  one.after = *text.characterData();
}

void EditStep::append(EditStep later) {
  changes_.insert(changes_.end(), std::make_move_iterator(later.changes_.begin()), std::make_move_iterator(later.changes_.end()));
}

bool EditStep::apply(const Change& c, bool isBack) {
  const std::optional<std::string>&from = isBack ? c.after : c.before, &to = isBack ? c.before : c.after;
  if (c.attribute) {
    Element& e = *asElement(c.node);
    if (to) {
      e.setAttribute(c.attribute->name, *to);
    } else {
      e.removeAttribute(c.attribute->name.str());
    }
    return true;
  }
  if (to) {
    if (*c.node->characterData() != *from) return false;
    c.node->setCharacterData(*to);
    return true;
  }
  const std::vector<Node*>&go = isBack ? c.added : c.removed, &come = isBack ? c.removed : c.added;
  if (std::any_of(go.begin(), go.end(), [&](const Node* n) { return n->parent() != c.node; })) return false;
  if ((c.next && c.next->parent() != c.node) || std::any_of(come.begin(), come.end(), [&](const Node* n) { return n->contains(*c.node); })) return false;
  for (Node* n : go) n->remove();
  for (Node* n : come) c.node->insertBefore(*n, c.next);
  return true;
}

bool EditStep::undo() {
  return std::all_of(changes_.rbegin(), changes_.rend(), [](const Change& c) { return apply(c, true); });
}
bool EditStep::redo() {
  return std::all_of(changes_.begin(), changes_.end(), [](const Change& c) { return apply(c, false); });
}

void EditStep::keep(std::vector<Node*>& out) const {
  for (const Change& c : changes_) {
    out.push_back(c.node);
    out.insert(out.end(), c.added.begin(), c.added.end());
    out.insert(out.end(), c.removed.begin(), c.removed.end());
    if (c.next) out.push_back(c.next);
  }
}

}  // namespace twb::dom
