#include "html/parser.h"

#include "dump.h"
#include "html/entities.h"
#include "html/tree_builder.h"
#include "html/serialize.h"
#include "test.h"

namespace {

using namespace twb;
using html::test::dump;

std::string repeat(std::string_view s, int count) {
  std::string out;
  for (int i = 0; i < count; ++i) out += s;
  return out;
}

struct Shape {
  size_t nodes = 0;
  size_t depth = 0;
};

Shape parseShape(const std::string& input) {
  dom::Document document;
  html::Parser parser(document);
  parser.write(input);
  parser.finish();
  Shape shape;
  size_t depth = 0;
  for (const dom::Node* n = document.firstChild(); n;) {
    ++shape.nodes;
    shape.depth = std::max(shape.depth, depth);
    if (n->firstChild()) {
      n = n->firstChild();
      ++depth;
      continue;
    }
    while (n && !n->nextSibling()) {
      n = n->parent();
      --depth;
    }
    if (n) n = n->nextSibling();
  }
  return shape;
}

}  // namespace

// The html5lib tests cover the algorithms; these cover the interface and limits.

TEST(builds_as_input_arrives) {
  dom::Document document;
  html::Parser parser(document);
  parser.write("<!doctype html><title>A &am");
  parser.write("p; B</title><p>one");
  EXPECT_EQ(document.title(), "A & B");
  EXPECT(document.body() != nullptr);
  EXPECT_EQ(document.body()->textContent(), "one");
  parser.write(" two");
  parser.finish();
  EXPECT_EQ(document.body()->textContent(), "one two");
  EXPECT(document.quirksMode == dom::QuirksMode::None);
  parser.write("<p>late");  // ignored
  parser.finish();
  EXPECT_EQ(document.body()->textContent(), "one two");
}

TEST(empty_document) {
  dom::Document document;
  html::Parser parser(document);
  parser.finish();
  EXPECT_EQ(dump(document), "| <html>\n|   <head>\n|   <body>\n");
  EXPECT(document.quirksMode == dom::QuirksMode::Full);
}

TEST(quirks_mode) {
  const auto mode = [](std::string_view doctype) {
    dom::Document document;
    html::Parser parser(document);
    parser.write(doctype);
    parser.finish();
    return document.quirksMode;
  };
  using enum dom::QuirksMode;
  EXPECT(mode("<!DOCTYPE html>") == None);
  EXPECT(mode("<!DOCTYPE html SYSTEM 'about:legacy-compat'>") == None);
  EXPECT(mode("<!DOCTYPE>") == Full);
  EXPECT(mode("<!DOCTYPE svg>") == Full);
  EXPECT(mode("<!DOCTYPE html PUBLIC '-//W3C//DTD HTML 3.2//EN'>") == Full);
  const std::string html401 = "<!DOCTYPE html PUBLIC '-//W3C//DTD HTML 4.01 Transitional//EN'";
  EXPECT(mode(html401 + ">") == Full);
  EXPECT(mode(html401 + " 'http://www.w3.org/TR/html4/loose.dtd'>") == Limited);
  EXPECT(mode("<!DOCTYPE html PUBLIC '-//W3C//DTD XHTML 1.0 Transitional//EN' ''>") == Limited);
}

TEST(fragments) {
  dom::Document document;
  dom::Element& div = document.createElement("div");
  const dom::DocumentFragment& f = html::parseFragment(div, "a<b>c</b><td>d");
  EXPECT(&f.document() == &document);
  EXPECT(f.parent() == nullptr);
  EXPECT_EQ(dump(f), "| \"a\"\n| <b>\n|   \"c\"\n| \"d\"\n");
  EXPECT(div.firstChild() == nullptr);
  EXPECT_EQ(dump(html::parseFragment(document.createElement("tr"), "<td>x")),
            "| <td>\n|   \"x\"\n");
  EXPECT_EQ(dump(html::parseFragment(document.createElement("textarea"), "<b>&lt;")),
            "| \"<b><\"\n");
  dom::Element& noscript = document.createElement("noscript");
  EXPECT_EQ(dump(html::parseFragment(noscript, "<b>")), "| <b>\n");
  EXPECT_EQ(dump(html::parseFragment(noscript, "<b>", {.scripting = true})), "| \"<b>\"\n");
}

TEST(entity_lookup) {
  EXPECT(html::matchEntity("notit").entity != nullptr);
  EXPECT_EQ(html::matchEntity("notit").length, 3u);
  EXPECT_EQ(html::matchEntity("notin;").length, 6u);
  EXPECT(!html::matchEntity("notin;x").incomplete);
  EXPECT(html::matchEntity("noti").incomplete);
  EXPECT(html::matchEntity("").incomplete);
  EXPECT(!html::matchEntity("\xC3\xA9").entity);
  EXPECT(!html::matchEntity("zwnj;").incomplete);  // the last one
}

// Whatever comes in, the tree stays shallow enough for recursive code, and the
// time does not grow with the square of the input.
TEST(deep_nesting) {
  constexpr size_t kMaxDepth = 2 * html::TreeBuilder::kMaxOpenElements;
  constexpr int kCount = 5000;
  for (const std::string_view unit :
       {"<div>", "<b>", "<p><button>", "<svg>", "<svg><desc>", "<template>", "<table><tr><td>",
        "<table>", "<table><td><b>", "<b><div></b>", "<a><p>", "<font size=1><div>",
        "<select><option>", "<math><mi>", "<object>", "<ul><li>", "<ruby><rt>", "<nobr>",
        "<template><tr>", "<frameset>", "<svg><template>"}) {
    const Shape shape = parseShape(repeat(unit, kCount));
    EXPECT(shape.depth <= kMaxDepth);
  }
  // Below the limit, nothing changes.
  EXPECT_EQ(parseShape("<!doctype html><body>" + repeat("<div>", 500)).depth, 501u);
}

TEST(many_formatting_elements) {
  std::string input;
  for (int i = 0; i < 1000; ++i) input += "<font size=" + std::to_string(i) + ">";
  input += repeat("<p>x", 1000);
  EXPECT(parseShape(input).nodes < 100000);
}

TEST(many_attributes) {
  std::string input = "<p";
  for (int i = 0; i < 100000; ++i) input += " a" + std::to_string(i) + "=1";
  dom::Document document;
  html::Parser parser(document);
  parser.write(input + "><p id=x>");
  parser.finish();
  EXPECT_EQ(dom::asElement(document.body()->firstChild())->attributes().size(),
            html::Tokenizer::kMaxAttributes);
  EXPECT(document.elementById("x") != nullptr);
}

TEST(waits_for_scripts) {
  dom::Document d;
  html::Parser p(d, {.scripting = true});
  p.write("<p>1<script>a()</script><p>2<script>b()</script>");
  p.write("3");
  p.finish();
  dom::Element* first = p.takeScript();
  EXPECT(first && first->textContent() == "a()" && first->isParserInserted && p.isPaused() && !p.takeScript());
  EXPECT_EQ(d.textContent(), "1a()");
  // What the script writes comes before the rest, and may contain another.
  const size_t outer = p.beginScript();
  p.insert("<b>x<");
  p.insert("/b>\r\ny<script>c()</script>z");
  dom::Element* nested = p.takeScript();
  EXPECT(nested && nested->textContent() == "c()");
  p.insert("w");  // waits as well
  EXPECT_EQ(d.textContent(), "1a()x\nyc()");
  const size_t inner = p.beginScript();
  p.insert("n");
  p.endScript(inner);
  p.resumeInserted();
  EXPECT_EQ(d.textContent(), "1a()x\nyc()nzw");
  p.endScript(outer);
  p.resume();
  EXPECT_EQ(d.textContent(), "1a()x\nyc()nzw2b()");
  EXPECT(p.takeScript());
  p.resume();
  EXPECT_EQ(d.textContent(), "1a()x\nyc()nzw2b()3");
  EXPECT(d.body());
}

TEST(scripts_in_svg) {
  dom::Document d;
  html::Parser p(d, {.scripting = true});
  p.write("<svg><script>a()</script><script href=x /><g><script><b></b></script>1");
  p.finish();
  dom::Element* script = p.takeScript();
  EXPECT(script && script->ns() == dom::Namespace::Svg && script->textContent() == "a()" && script->isParserInserted);
  EXPECT_EQ(d.textContent(), "a()");
  p.resume();
  script = p.takeScript();
  EXPECT(script && script->attributeOrEmpty("href") == "x" && !script->firstChild());
  p.resume();
  // The <b> is no SVG, and takes the parser out of it.
  EXPECT(!p.takeScript());
  EXPECT(!p.isPaused());
  EXPECT(d.textContent().ends_with("1"));

  dom::DocumentFragment& f = html::parseFragment(*d.body(), "<svg><script>a()</script>", {.scripting = true});
  script = dom::asElement(f.firstChild()->firstChild());
  EXPECT(script && script->isScript() && script->isAlreadyStarted);
}

TEST(writes_html_again) {
  dom::Document d;
  html::Parser p(d);
  const std::string text =
      "<!DOCTYPE html><html><head></head><body a=\"&quot;&amp;&nbsp;\"><p>1 &lt; 2<br>"
      "<!--c--></p><template><i>t</i></template><script>a<b</script></body></html>";
  p.write(text);
  p.finish();
  EXPECT_EQ(html::serialize(d, false), text);
  EXPECT_EQ(html::serialize(*d.body()->firstChild(), true), "<p>1 &lt; 2<br><!--c--></p>");
}

TEST(controls_know_the_form_the_parser_was_in) {
  dom::Document d;
  html::Parser p(d);
  p.write("<table><form id=f><tr><td><input></table>");
  p.finish();
  dom::Element* form = d.elementById("f");
  const dom::Node* n = &d;
  while (!(dom::asElement(n) && dom::asElement(n)->isHtml("input"))) n = n->next(&d);
  EXPECT(!form->contains(*n) && dom::asElement(n)->controlState()->parserForm == form);
}
