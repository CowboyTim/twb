#include "dom/dom.h"

#include "test.h"

using namespace twb;
using namespace twb::dom;

namespace {
std::string order(const Node& root) {
  std::string out;
  for (const Node* n = root.firstChild(); n; n = n->next(&root)) {
    if (const Element* e = asElement(n)) out += e->name().str();
    if (const Text* t = asText(n)) out += "'" + t->data + "'";
  }
  return out;
}
}  // namespace

TEST(tree_operations) {
  Document d;
  Element& a = d.createElement("a");
  Element& b = d.createElement("b");
  Element& c = d.createElement("c");
  d.append(a);
  a.append(c);
  a.insertBefore(b, &c);
  b.append(d.createText("x"));
  EXPECT_EQ(order(d), "ab'x'c");
  a.append(b);  // moves
  EXPECT_EQ(order(d), "acb'x'");
  a.insertBefore(b, &b);
  EXPECT_EQ(order(d), "acb'x'");
  c.remove();
  c.remove();
  EXPECT_EQ(order(d), "ab'x'");
  EXPECT(a.firstChild() == &b && a.lastChild() == &b && !b.nextSibling() && !b.previousSibling());
  EXPECT(a.contains(b) && !b.contains(a) && !c.parent());
  EXPECT_EQ(a.textContent(), "x");
}

TEST(attributes) {
  Document d;
  Element& e = d.createElement("p");
  e.setAttribute(Atom("class"), " one\ttwo one ");
  e.setAttribute(Atom("id"), "x");
  EXPECT_EQ(e.classes().size(), 2u);
  EXPECT(e.id() == "x" && e.classes()[1] == Atom("two"));
  e.removeAttribute("class");
  e.setAttribute(Atom("id"), "y");
  EXPECT(e.classes().empty() && e.id() == "y" && !e.attribute("class"));
}

TEST(document_lookups) {
  Document d;
  EXPECT(!d.documentElement() && !d.body() && d.title().empty());
  Element& html = d.createElement("html");
  Element& head = d.createElement("head");
  Element& title = d.createElement("title");
  d.append(html);
  html.append(head);
  html.append(d.createElement("body"));
  head.append(title);
  title.append(d.createText("  A \n title "));
  title.setAttribute(Atom("id"), "t");
  EXPECT_EQ(d.title(), "A title");
  EXPECT(d.head() == &head && d.body() && d.elementById("t") == &title && !d.elementById(""));
  EXPECT(d.createElement("template").templateContents() != nullptr);
}

namespace {
struct Log final : Observer {
  void childrenChanged(const Children& c) override {
    text += "[" + std::to_string(c.removed.size()) + "-" + std::to_string(c.added.size()) + "]";
  }
  void attributeChanged(Element&, const Attribute& a, const std::string* old) override {
    text += a.name.str() + "=" + a.value + (old ? "(" + *old + ")" : "");
  }
  void characterDataChanged(Node&, const std::string& old) override { text += "'" + old + "'"; }
  std::string text;
};
}  // namespace

TEST(tells_an_observer_about_changes) {
  Document d;
  Log log;
  d.observer = &log;
  Element& a = d.createElement("a");
  d.append(a);
  DocumentFragment& f = d.createFragment();
  f.append(d.createElement("b"));
  f.append(d.createText("t"));
  log.text.clear();
  a.append(f);  // leaves the fragment in one step, and arrives in another
  EXPECT_EQ(log.text, "[2-0][0-2]");
  EXPECT(!f.firstChild());
  log.text.clear();
  a.replaceChildren(&d.createText("x"));
  a.firstChild()->setCharacterData("y");
  a.setAttribute(Atom("k"), "1");
  a.setAttribute(Atom("k"), "2");
  a.removeAttribute("k");
  EXPECT_EQ(log.text, "[2-1]'x'k=1k=2(1)k=(2)");
}

TEST(finds_ids_after_changes) {
  Document d;
  Element &a = d.createElement("a"), &b = d.createElement("b"), &c = d.createElement("c");
  d.append(a);
  a.append(c);
  c.setAttribute(Atom("id"), "x");
  EXPECT(d.elementById("x") == &c);
  b.setAttribute(Atom("id"), "x");
  EXPECT(d.elementById("x") == &c);
  a.insertBefore(b, &c);
  EXPECT(d.elementById("x") == &b);
  b.remove();
  EXPECT(d.elementById("x") == &c);
  c.setAttribute(Atom("id"), "y");
  EXPECT(!d.elementById("x"));
}

TEST(frees_what_nobody_can_reach) {
  Document d;
  Element &a = d.createElement("a"), &t = d.createElement("template");
  d.append(a);
  Element& inside = d.createElement("i");
  t.templateContents()->append(inside);
  Element &loose = d.createElement("b"), &child = d.createElement("c");
  loose.append(child);
  const auto freed = [&](std::vector<Node*> kept) {
    int n = 0;
    d.sweep(kept, [&](Node&) { ++n; });
    return n;
  };
  int object = 0;
  child.wrapper = &object;
  EXPECT_EQ(freed({&inside}), 0);  // which keeps the template
  child.wrapper = nullptr;
  EXPECT_EQ(freed({&inside}), 2);
  EXPECT_EQ(freed({}), 3);
  EXPECT_EQ(d.nodeCount(), 1u);
}

TEST(copies_compares_and_adopts) {
  Document d, other;
  Element &a = d.createElement("a"), &b = d.createElement("b");
  a.setAttribute(Atom("k"), "1");
  a.append(b);
  b.append(d.createText("x"));
  Node& copy = a.clone(other, true);
  EXPECT(a.isEqual(copy) && &copy.document() == &other);
  EXPECT(!a.isEqual(a.clone(d, false)));
  copy.append(b);
  EXPECT(&b.document() == &other && &b.firstChild()->document() == &other && !a.firstChild());
  EXPECT(copy.firstChild()->precedes(b) && !b.precedes(*copy.firstChild()) && copy.precedes(b));
}
