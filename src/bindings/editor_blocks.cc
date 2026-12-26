// Paragraphs, lists, indentation and alignment; and which commands there are.

#include <algorithm>

#include "base/strings.h"
#include "bindings/editor.h"

namespace twb::bindings {

using dom::asElement;
using dom::asText;
using dom::indexOf;
using dom::lengthOf;

namespace {

constexpr int kMaxDepth = 200;
constexpr Names kBlocks = {"address", "dd", "div", "dt", "h1", "h2", "h3", "h4", "h5", "h6", "p", "pre"};

// Others that formatBlock makes and takes away, but that Enter does not split.
constexpr Names kSections = {"article", "aside", "blockquote", "footer", "header", "hgroup", "main", "nav", "section"};
bool isFormatBlock(const dom::Node* n) { return isOne(n, kBlocks) || isOne(n, kSections); }

bool isList(const dom::Node* n) { return isOne(n, {"ol", "ul"}); }

bool hasInside(const dom::Node& n, const std::function<bool(const dom::Node*)>& is) {
  for (const dom::Node* c = n.next(&n); c; c = c->next(&n)) {
    if (is(c)) return true;
  }
  return false;
}
bool hasBreaker(const dom::Node& n) { return hasInside(n, isParagraphBreaker); }

// The first of them and those right after it, as far as they are `good`.
template <typename Good>
std::vector<dom::Node*> takeRun(std::vector<dom::Node*>& nodes, Good good) {
  size_t n = 1;
  while (n < nodes.size() && nodes[n] == nodes[n - 1]->nextSibling() && good(nodes[n])) ++n;
  std::vector<dom::Node*> out(nodes.begin(), nodes.begin() + static_cast<ptrdiff_t>(n));
  nodes.erase(nodes.begin(), nodes.begin() + static_cast<ptrdiff_t>(n));
  return out;
}

struct Command {
  std::string_view name;
  std::optional<Look> look;
  bool keepsLooks = true;  // "preserve overrides"
  bool hasState = false, hasValue = false;
};
constexpr Command kCommands[] = {
    {"backcolor", Look::BackColor, false, false, true},
    {"bold", Look::Bold, false, true},
    {"createlink", Look::CreateLink, false},
    {"fontname", Look::FontName, false, false, true},
    {"fontsize", Look::FontSize, false, false, true},
    {"forecolor", Look::ForeColor, false, false, true},
    {"hilitecolor", Look::HiliteColor, false, false, true},
    {"italic", Look::Italic, false, true},
    {"removeformat", std::nullopt, false},
    {"strikethrough", Look::Strikethrough, false, true},
    {"subscript", Look::Subscript, false, true},
    {"superscript", Look::Superscript, false, true},
    {"underline", Look::Underline, false, true},
    {"unlink", Look::Unlink, false},
    {"delete", std::nullopt},
    {"formatblock", std::nullopt, true, false, true},
    {"forwarddelete", std::nullopt},
    {"indent", std::nullopt},
    {"inserthorizontalrule", std::nullopt},
    {"inserthtml", std::nullopt},
    {"insertimage", std::nullopt},
    {"insertlinebreak", std::nullopt},
    {"insertorderedlist", std::nullopt, true, true},
    {"insertparagraph", std::nullopt},
    {"inserttext", std::nullopt, false},
    {"insertunorderedlist", std::nullopt, true, true},
    {"justifycenter", std::nullopt, true, true, true},
    {"justifyfull", std::nullopt, true, true, true},
    {"justifyleft", std::nullopt, true, true, true},
    {"justifyright", std::nullopt, true, true, true},
    {"outdent", std::nullopt},
    {"defaultparagraphseparator", std::nullopt, false, false, true},
    {"selectall", std::nullopt, false},
    {"stylewithcss", std::nullopt, false, true},
    {"usecss", std::nullopt, false},
    // These are done by others.
    {"copy", std::nullopt, false},
    {"cut", std::nullopt, false},
    {"redo", std::nullopt, false},
    {"undo", std::nullopt, false},
};

const Command* find(std::string_view name) {
  const auto it = std::find_if(std::begin(kCommands), std::end(kCommands), [&](const Command& c) { return c.name == name; });
  return it == std::end(kCommands) ? nullptr : it;
}

// "center" of "justifycenter", as CSS calls it.
std::string alignmentIn(std::string_view command) {
  const std::string_view s = command.substr(std::string_view("justify").size());
  return s == "full" ? "justify" : std::string(s);
}

}  // namespace

// ---- Whole blocks ----

bool Editor::isBlockStart(const Position& p) {
  if (!p.node->parent() && p.offset == 0) return true;
  const Node* const n = childBefore(p);
  return n && (isBlock(n) || isOne(n, {"br"})) && isVisible(n);
}
bool Editor::isBlockEnd(const Position& p) {
  if (!p.node->parent() && p.offset == lengthOf(*p.node)) return true;
  const Node* const n = childAt(p);
  return n && isBlock(n) && isVisible(n);
}

std::pair<dom::Position, dom::Position> Editor::extended(Position a, Position b) {
  const auto item = [](Node* n) -> Node* {
    for (; n; n = n->parent()) {
      if (isOne(n, {"li"})) return n;
    }
    return nullptr;
  };
  if (Node* li = item(a.node); li && li->parent()) a = before(*li);
  if (!isBlockStart(a)) {
    do {
      if (a.offset == 0) {
        a = before(*a.node);
      } else {
        --a.offset;
      }
    } while (!isBlockStart(a) && !isBlockEnd(a));
  }
  while (a.offset == 0 && a.node->parent()) a = before(*a.node);
  if (Node* li = item(b.node); li && li->parent()) b = after(*li);
  if (!isBlockEnd(b)) {
    do {
      if (b.offset == lengthOf(*b.node)) {
        b = after(*b.node);
      } else {
        ++b.offset;
      }
    } while (!isBlockStart(b) && !isBlockEnd(b));
  }
  while (b.offset == lengthOf(*b.node) && b.node->parent()) b = after(*b.node);
  return {a, b};
}

Editor::Nodes Editor::shownLeaves() {
  const auto [a, b] = extended();
  return contained(a, b, [&](Node* n) { return !n->firstChild() && dom::isInEditing(n) && isVisible(n); }, true);
}

// ---- Lists ----

// A list that is in an item, together with other things, goes next to it.
void Editor::normalizeSublists(Node* item) {
  if (!isOne(item, {"li"}) || !dom::isInEditing(item) || !dom::isInEditing(item->parent())) return;
  Node* next = nullptr;
  const auto hasList = [&] {
    for (Node* n = item->firstChild(); n; n = n->nextSibling()) {
      if (isList(n)) return true;
    }
    return false;
  };
  while (hasList()) {
    Node* const child = item->lastChild();
    const bool isSpace = !next && asText(child) && std::all_of(asText(child)->data.begin(), asText(child)->data.end(), dom::isHtmlSpace);
    if (isList(child) || isSpace) {
      next = nullptr;
      move(*child, *item->parent(), item->nextSibling());
    } else {
      if (!next) {
        next = &create("li");
        item->parent()->insertBefore(*next, item->nextSibling());
      }
      move(*child, *next, next->firstChild());
    }
  }
}

// All list items around the selection, from the outside.
Editor::Nodes Editor::itemsAround() {
  Nodes out;
  for (Node* n : {start().node, end().node}) {
    Nodes around = ancestorsOf(n);
    around.push_back(n);
    for (Node* one : around) {
      if (isOne(one, {"li"}) && std::find(out.begin(), out.end(), one) == out.end()) out.push_back(one);
    }
  }
  return out;
}

std::string Editor::listState() {
  const auto [a, b] = extended();
  const Nodes nodes = contained(a, b, [&](Node* n) {
    return dom::isInEditing(n) && !isIndentation(n) && (isList(n) || isList(n->parent()) || isAllowedIn(n, "li"));
  });
  if (nodes.empty()) return "none";
  const auto isOf = [](Node* n, std::string_view name) {
    return isOne(n, {name}) || isOne(n->parent(), {name}) || (isOne(n->parent(), {"li"}) && isOne(n->parent()->parent(), {name}));
  };
  const auto has = [](Node* n, std::string_view name) {
    return isOne(n, {name}) || hasInside(*n, [&](const Node* c) { return isOne(c, {name}); });
  };
  const auto allOf = [&](std::string_view name) { return std::all_of(nodes.begin(), nodes.end(), [&](Node* n) { return isOf(n, name); }); };
  const auto anyHas = [&](std::string_view name) { return std::any_of(nodes.begin(), nodes.end(), [&](Node* n) { return has(n, name); }); };
  const auto anyOf = [&](std::string_view name) { return std::any_of(nodes.begin(), nodes.end(), [&](Node* n) { return isOf(n, name) || has(n, name); }); };
  if (allOf("ol") && !anyHas("ul")) return "ol";
  if (allOf("ul") && !anyHas("ol")) return "ul";
  const bool hasOl = anyOf("ol"), hasUl = anyOf("ul");
  return hasOl && hasUl ? "mixed" : hasOl ? "mixed ol" : hasUl ? "mixed ul" : "none";
}

void Editor::toggleList(std::string_view name) {
  if (Node* n = start().node; asElement(n) && !n->firstChild() && dom::editingHostOf(n)) {
    n->append(create("br"));  // a line to make an item of
    known_.clear();
  }
  const bool isOn = listState() != name;
  const std::string_view other = name == "ol" ? "ul" : "ol";
  const auto isSame = [&](Node* n) { return isOne(n, {name}); };
  for (Node* n : itemsAround()) normalizeSublists(n);
  auto [a, b] = extended();
  dom::LiveRange whole(document_);
  whole.set(a, b);
  if (isOn) {
    for (Node* list : contained(a, b, [&](Node* n) { return dom::isInEditing(n) && isOne(n, {other}); }, true)) {
      const auto isGood = [&](Node* n) { return dom::isInEditing(n) && isSame(n); };
      if (isGood(list->previousSibling()) || isGood(list->nextSibling())) {
        const Nodes children = childrenOf(*list);
        const auto values = record(children);
        splitParent(children);
        wrap(children, isSame, nullptr);
        restore(values);
      } else {
        rename(list, name);
      }
    }
  }
  Nodes nodes = contained(whole.start(), whole.end(), [&](Node* n) {
    return dom::isInEditing(n) && !isIndentation(n) && (isList(n) || isList(n->parent()) || isAllowedIn(n, "li"));
  });
  if (!isOn) {
    while (!nodes.empty()) {
      if (isSame(nodes[0])) {
        Node* const list = nodes[0];
        nodes.erase(nodes.begin());
        outdent(list);
        continue;
      }
      const Nodes run = takeRun(nodes, [&](Node* n) { return !isSame(n); });
      const auto values = record(run);
      splitParent(run);
      for (Node* n : run) fixAncestors(n);
      restore(values);
    }
    return;
  }
  std::erase_if(nodes, [](Node* n) { return isList(n) && !isList(n->parent()); });
  while (!nodes.empty()) {
    Nodes run;
    while (!nodes.empty() && (run.empty() || nodes[0] == run.back()->nextSibling())) {
      if (isOne(nodes[0], {"p", "div"})) {
        run.push_back(rename(nodes[0], "li"));
        nodes.erase(nodes.begin());
      } else if (isOne(nodes[0], {"li", "ol", "ul"})) {
        run.push_back(nodes[0]);
        nodes.erase(nodes.begin());
      } else {
        bool isOpen = isInline(nodes[0]) && !isOne(nodes[0], {"br"});
        const Nodes line = takeRun(nodes, [&](Node* n) {
          if (!isOpen || !isInline(n)) return false;
          isOpen = !isOne(n, {"br"});
          return true;
        });
        if (Node* li = wrap(line, nullptr, [&] { return &create("li"); })) run.push_back(li);
        if (run.empty()) break;
      }
    }
    if (run.empty() || isSame(run[0]->parent()) || std::all_of(run.begin(), run.end(), isList)) continue;
    if (isOne(run[0]->parent(), {other})) {
      const auto values = record(run);
      splitParent(run);
      wrap(run, isSame, [&] { return &create(name); });
      restore(values);
      continue;
    }
    fixAncestors(wrap(run, isSame, [&]() -> Node* {
      Node* const around = run[0]->parent();
      Node* const list = around->previousSibling();
      if (!dom::isInEditing(around) || !isSimpleIndentation(around) || !dom::isInEditing(list) || !isSame(list)) return &create(name);
      // Indented, right after a list: it belongs to that.
      normalizeSublists(list->lastChild());
      if (!dom::isInEditing(list->lastChild()) || !isSame(list->lastChild())) list->append(create(name));
      return list->lastChild();
    }));
  }
}

// ---- Indentation ----

void Editor::indent(Nodes nodes) {
  if (nodes.empty()) return;
  if (Node* list = nodes[0]->parent(); isList(list)) {
    const std::string name = asElement(list)->name().str();
    wrap(nodes, [&](Node* n) { return isOne(n, {name}); }, [&] { return &create(name); });
    return;
  }
  fixAncestors(wrap(nodes, [](Node* n) { return isSimpleIndentation(n); }, [&] { return &create("blockquote"); }));
}

void Editor::indent() {
  for (Node* n : itemsAround()) normalizeSublists(n);
  const auto [a, b] = extended();
  Nodes nodes = contained(a, b, [&](Node* n) { return dom::isInEditing(n) && (isAllowedIn(n, "div") || isAllowedIn(n, "ol")); });
  const auto first = std::find_if(nodes.begin(), nodes.end(), [&](Node* n) { return isVisible(n); });
  if (first != nodes.end() && isOne(*first, {"li"}) && isList((*first)->parent())) {
    Node* sibling = (*first)->previousSibling();
    while (isInvisible(sibling)) sibling = sibling->previousSibling();
    if (isOne(sibling, {"li"})) normalizeSublists(sibling);
  }
  while (!nodes.empty()) indent(takeRun(nodes, [](Node*) { return true; }));
}

void Editor::outdent(Node* n, int depth) {
  if (!dom::isInEditing(n) || depth > kMaxDepth) return;
  if (isSimpleIndentation(n)) return unwrap(*n);
  if (isIndentation(n)) {
    Element& e = *asElement(n);
    e.removeAttribute("dir");
    for (const char* name : {"margin", "padding", "border"}) setStyleText(e, name, "");
    dropEmptyStyle(e);
    rename(n, "div");
    return;
  }
  Nodes around;
  Node* p = nullptr;
  const auto climb = [&](bool (*isIt)(const Node*)) {
    around.clear();
    for (p = n->parent(); asElement(p) && dom::isInEditing(p) && !isIt(p) && !isList(p); p = p->parent()) around.push_back(p);
    return dom::isInEditing(p) && isIt(p);
  };
  const bool isIndented = climb(isSimpleIndentation) || climb(isIndentation);
  if (isList(n) && !isIndented) {
    Element& list = *asElement(n);
    for (const char* name : {"reversed", "start", "type"}) list.removeAttribute(name);
    const Nodes children = childrenOf(list);
    if (!list.attributes().empty() && !isList(list.parent())) {
      rename(n, "div");
    } else {
      const auto values = record(children);
      unwrap(list);
      restore(values);
    }
    for (Node* child : children) fixAncestors(child);
    return;
  }
  if (!isIndented) return;
  // All else in there stays as it is.
  around.push_back(p);
  Node* const outer = p;
  while (!around.empty()) {
    Node* const now = around.back();
    around.pop_back();
    Node* const target = n->parent() == now ? n : around.empty() ? nullptr : around.back();
    if (!target || target->parent() != now) return;
    if (isInline(target) && !isOne(target, {"br"}) && isOne(target->nextSibling(), {"br"})) target->nextSibling()->remove();
    Nodes earlier, later;
    for (Node* c = now->firstChild(); c != target; c = c->nextSibling()) earlier.push_back(c);
    for (Node* c = target->nextSibling(); c; c = c->nextSibling()) later.push_back(c);
    indent(std::move(earlier));
    indent(std::move(later));
  }
  outdent(outer, depth + 1);
}

void Editor::outdent() {
  for (Node* n : itemsAround()) normalizeSublists(n);
  const auto [a, b] = extended();
  Nodes nodes = contained(a, b, [&](Node* n) {
    return dom::isInEditing(n) && (!hasEditableDescendant(*n) || isList(n) || (isOne(n, {"li"}) && isList(n->parent())));
  });
  while (!nodes.empty()) {
    if (isList(nodes[0]) || !isList(nodes[0]->parent())) {
      Node* const n = nodes[0];
      nodes.erase(nodes.begin());
      outdent(n);
      continue;
    }
    const Nodes run = takeRun(nodes, [](Node* n) { return !isList(n); });
    const auto values = record(run);
    splitParent(run);
    for (Node* n : run) fixAncestors(n);
    restore(values);
  }
}

// ---- Alignment ----

std::string Editor::alignmentOf(Node* n) {
  const css::ComputedStyle* s = nullptr;
  for (; n; n = n->parent()) {
    s = styleOf(n);
    if (s && s->display != css::Display::Inline && s->display != css::Display::None) break;
    s = nullptr;
  }
  if (!s) return "left";
  const bool isLtr = s->direction == css::Direction::Ltr;
  switch (s->textAlign) {
    case css::TextAlign::Start: return isLtr ? "left" : "right";
    case css::TextAlign::End: return isLtr ? "right" : "left";
    case css::TextAlign::Left: return "left";
    case css::TextAlign::Right: return "right";
    case css::TextAlign::Center: return "center";
    case css::TextAlign::Justify: return "justify";
  }
  return "left";
}

void Editor::justify(const std::string& alignment) {
  auto [a, b] = extended();
  for (Node* n : contained(a, b, [](Node* one) {
         const Element* const e = asElement(one);
         return e && dom::isInEditing(e) && (e->hasAttribute("align") || !styleText(*e, "text-align").empty() || e->isHtml("center"));
       }, true)) {
    Element& e = *asElement(n);
    e.removeAttribute("align");
    setStyleText(e, "text-align", "");
    dropEmptyStyle(e);
    if (isOne(n, {"div", "span", "center"}) && e.attributes().empty()) {
      unwrap(e);
    } else if (e.isHtml("center")) {
      rename(n, "div");
    }
  }
  std::tie(a, b) = extended();
  Nodes nodes = contained(a, b, [&](Node* n) { return dom::isInEditing(n) && isAllowedIn(n, "div") && alignmentOf(n) != alignment; });
  while (!nodes.empty()) {
    wrap(takeRun(nodes, [](Node*) { return true; }),
         [&](Node* n) {
           if (!isOne(n, {"div"})) return false;
           const Element& e = *asElement(n);
           return std::all_of(e.attributes().begin(), e.attributes().end(), [&](const dom::Attribute& one) {
             if (one.name == "align") return equalsIgnoreAsciiCase(one.value, alignment);
             return one.name == "style" && styleNames(e).size() == 1 && styleText(e, "text-align") == alignment;
           });
         },
         [&] {
           Element& div = create("div");
           setStyleText(div, "text-align", alignment);
           return &div;
         });
  }
}

// ---- formatBlock ----

std::string Editor::blockNameOf(Node* n) {
  while (dom::isInEditing(n->parent()) && isSameHost(n, n->parent()) && !isFormatBlock(n)) n = n->parent();
  return dom::isInEditing(n) && isFormatBlock(n) && !hasBreaker(*n) ? asElement(n)->name().str() : "";
}

bool Editor::formatBlock(std::string value) {
  if (value.size() > 1 && value.front() == '<' && value.back() == '>') value = value.substr(1, value.size() - 2);
  value = toAsciiLower(value);
  if (!isOneOf(value, kBlocks) && !isOneOf(value, kSections)) return false;
  const auto [a, b] = extended();
  Nodes nodes = contained(a, b, [&](Node* n) {
    return dom::isInEditing(n) && (isSingleLineNoList(n) || isOne(n, {"dd", "dt"}) || isOne(n, kSections) || isAllowedIn(n, "p")) && !hasBreaker(*n);
  });
  const auto values = record(nodes);
  const auto isInBlock = [&](Node* n) {
    for (Node* p = n->parent(); p; p = p->parent()) {
      if (dom::isInEditing(p) && isSameHost(p, n) && isFormatBlock(p) && !hasBreaker(*p)) return true;
    }
    return false;
  };
  for (Node* n : nodes) {
    while (isInBlock(n)) {
      Node* const from = n->parent();
      splitParent({n});
      if (n->parent() == from) break;
    }
  }
  restore(values);
  while (!nodes.empty()) {
    Nodes run;
    if (isSingleLine(nodes[0]) || isOne(nodes[0], kSections)) {
      run = childrenOf(*nodes[0]);
      const auto inner = record(run);
      unwrap(*nodes[0]);
      restore(inner);
      nodes.erase(nodes.begin());
    } else {
      bool isOpen = !isOne(nodes[0], {"br"});
      run = takeRun(nodes, [&](Node* n) {
        if (!isOpen || isSingleLine(n) || isOne(n, kSections)) return false;
        isOpen = !isOne(n, {"br"});
        return true;
      });
    }
    fixAncestors(wrap(run, [&](Node* n) { return value != "div" && value != "p" && isOne(n, {value}) && asElement(n)->attributes().empty(); },
                      [&] { return &create(value); }));
  }
  return true;
}

// ---- Commands ----

bool Editor::knows(std::string_view command) { return find(command); }
bool Editor::isAlwaysEnabled(std::string_view command) {
  return isOneOf(command, {"copy", "defaultparagraphseparator", "selectall", "stylewithcss", "usecss"});
}

bool Editor::isEnabled(std::string_view command) const {
  if (!knows(command)) return false;
  if (command == "undo") return !memory_.done.empty();
  if (command == "redo") return !memory_.undone.empty();
  if (command == "copy" || command == "cut") {
    if (range_->isCollapsed()) return false;
    if (command == "copy") return true;
  }
  if (isAlwaysEnabled(command)) return true;
  const Element* const h = host();
  if (!h) return false;
  return !dom::isPlainTextHost(*h) ||
         isOneOf(command, {"cut", "delete", "forwarddelete", "inserttext", "insertlinebreak", "insertparagraph"});
}

bool Editor::isIndeterminate(std::string_view command) {
  const Command* const c = find(command);
  if (!c || !hasRange_) return false;
  if (command.starts_with("insert") && c->hasState) {
    const std::string s = listState();
    return s == "mixed" || s == (command == "insertorderedlist" ? "mixed ol" : "mixed ul");
  }
  if (command.starts_with("justify")) {
    const Nodes nodes = shownLeaves();
    const auto n = std::count_if(nodes.begin(), nodes.end(), [&, want = alignmentIn(command)](Node* one) { return alignmentOf(one) == want; });
    return n > 0 && static_cast<size_t>(n) < nodes.size();
  }
  if (command == "formatblock") {
    const Nodes nodes = shownLeaves();
    return std::any_of(nodes.begin(), nodes.end(), [&](Node* n) { return blockNameOf(n) != blockNameOf(nodes[0]); });
  }
  if (!c->look || *c->look == Look::CreateLink || *c->look == Look::Unlink) return false;
  return isLookMixed(*c->look, c->hasState);
}

bool Editor::state(std::string_view command) {
  const Command* const c = find(command);
  if (!c || !c->hasState) return false;
  if (command == "stylewithcss") return memory_.usesCss;
  if (!hasRange_) return false;
  if (c->look) return stateOverride(*c->look).value_or(lookState(*c->look));
  if (command.starts_with("justify")) {
    const Nodes nodes = shownLeaves();
    return !nodes.empty() && std::all_of(nodes.begin(), nodes.end(), [&, want = alignmentIn(command)](Node* n) { return alignmentOf(n) == want; });
  }
  return listState() == (command == "insertorderedlist" ? "ol" : "ul");
}

std::string Editor::value(std::string_view command) {
  const Command* const c = find(command);
  if (!c || !c->hasValue) return "";
  if (command == "defaultparagraphseparator") return memory_.separator;
  if (!hasRange_) return "";
  if (c->look) {
    if (const Value v = valueOverride(*c->look)) return *c->look == Look::FontSize ? legacySizeOf(*v) : *v;
    return lookValue(*c->look);
  }
  const Nodes nodes = shownLeaves();
  if (command == "formatblock") return nodes.empty() ? "" : blockNameOf(nodes[0]);
  return nodes.empty() ? "left" : alignmentOf(nodes[0]);
}

bool Editor::run(std::string_view command, const std::string& value) {
  if (command == "stylewithcss" || command == "usecss") {
    memory_.usesCss = (toAsciiLower(value) != "false") == (command == "stylewithcss");
    return true;
  }
  if (command == "defaultparagraphseparator") {
    const std::string s = toAsciiLower(value);
    if (s != "p" && s != "div") return false;
    memory_.separator = s;
    return true;
  }
  const Command* const c = find(command);
  if (!c || !hasRange_) return false;
  const std::vector<Override> wanted = c->keepsLooks ? overrides() : std::vector<Override>();
  bool isDone = true;
  if (c->look) {
    isDone = runLook(*c->look, value);
  } else if (command == "removeformat") {
    removeFormat();
  } else {
    isDone = runBlock(command, value);
  }
  if (c->keepsLooks && range_->isCollapsed()) restore(wanted);
  return isDone;
}

bool Editor::runBlock(std::string_view command, const std::string& value) {
  if (command == "delete") {
    eraseBackward();
  } else if (command == "forwarddelete") {
    eraseForward();
  } else if (command == "cut") {
    erase({});
  } else if (command == "formatblock") {
    return formatBlock(value);
  } else if (command == "indent") {
    indent();
  } else if (command == "outdent") {
    outdent();
  } else if (command == "inserthorizontalrule") {
    insertRule();
  } else if (command == "inserthtml") {
    insertHtml(value);
  } else if (command == "insertimage") {
    if (value.empty()) return false;
    insertImage(value);
  } else if (command == "insertlinebreak") {
    insertLineBreak();
  } else if (command == "insertparagraph") {
    if (host() && dom::isPlainTextHost(*host())) {
      insertLineBreak();
    } else {
      insertParagraph();
    }
  } else if (command == "inserttext") {
    insertText(value);
  } else if (command == "insertorderedlist") {
    toggleList("ol");
  } else if (command == "insertunorderedlist") {
    toggleList("ul");
  } else if (command.starts_with("justify")) {
    justify(alignmentIn(command));
  } else {
    return false;
  }
  return true;
}

}  // namespace twb::bindings
