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
