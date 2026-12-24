#include "renderer/text_edit.h"

#include "dom/forms.h"
#include "html/parser.h"
#include "test.h"

using namespace twb;
using renderer::TextEdit;

namespace {

struct Control {
  explicit Control(std::string_view html) {
    html::Parser parser(document);
    parser.write(html);
    parser.finish();
    e = document.elementById("c");
  }
  TextEdit edit() { return TextEdit(*e); }
  bool type(std::string_view s) { return edit().insert(s); }
  std::string value() const { return dom::valueOf(*e); }
  std::string text() const { return dom::textOf(*e); }
  // The text, with the selection in brackets.
  std::string state() {
    const TextEdit t = edit();
    std::string s = t.text();
    s.insert(t.selection().second, "]");
    s.insert(t.selection().first, "[");
    return s;
  }

  dom::Document document;
  dom::Element* e = nullptr;
};

}  // namespace

TEST(types_and_deletes) {
  Control c("<input id=c>");
  EXPECT(c.type("h\xC3\xA9llo w\xC3\xB6rld"));
  EXPECT(c.edit().erase(false, true));
  EXPECT_EQ(c.state(), "h\xC3\xA9llo []");
  c.edit().moveTo(3, false);
  EXPECT(c.edit().erase(false, false));
  EXPECT_EQ(c.state(), "h[]llo ");
  EXPECT(c.edit().erase(true, false));
  EXPECT_EQ(c.value(), "hlo ");
  c.edit().moveTo(0, false);
  EXPECT(!c.edit().erase(false, false));
  EXPECT(c.e->controlState()->isChangedByUser);
}

TEST(selections_are_replaced) {
  Control c("<input id=c value='one two'>");
  c.edit().selectWord(5);
  EXPECT_EQ(c.state(), "one [two]");
  EXPECT_EQ(c.edit().copiedText(), "two");
  EXPECT(!c.type("two"));
  c.edit().selectAll();
  EXPECT(c.type("x"));
  EXPECT_EQ(c.state(), "x[]");
}

TEST(selections_can_be_made_backwards) {
  Control c("<input id=c value=abcd>");
  c.edit().moveTo(3, false);
  c.edit().moveTo(1, true);
  EXPECT_EQ(c.state(), "a[bc]d");
  EXPECT_EQ(c.edit().cursor(), size_t{1});
  EXPECT(c.e->controlState()->isBackward);
}

TEST(line_breaks) {
  Control line("<input id=c>");
  EXPECT(line.type("a\r\nb"));
  EXPECT_EQ(line.value(), "ab");
  EXPECT(!line.type("\n"));
  Control area("<textarea id=c></textarea>");
  EXPECT(area.type("a\r\nb\rc"));
  EXPECT_EQ(area.value(), "a\nb\nc");
  area.edit().selectLine(2);
  EXPECT_EQ(area.state(), "a\n[b]\nc");
}

TEST(maxlength_counts_utf16) {
  Control c("<input id=c maxlength=3>");
  EXPECT(c.type("a\xF0\x9F\x98\x80z"));
  EXPECT_EQ(c.value(), "a\xF0\x9F\x98\x80");
  EXPECT(!c.type("b"));
  c.edit().selectAll();
  EXPECT(c.type("wxyz"));
  EXPECT_EQ(c.value(), "wxy");
}

TEST(passwords_are_not_given_away) {
  Control c("<input id=c type=password value='one two'>");
  c.edit().selectWord(1);
  EXPECT_EQ(c.state(), "[one two]");
  EXPECT_EQ(c.edit().copiedText(), "");
  EXPECT_EQ(c.edit().next(0, true), size_t{7});
}

TEST(numbers_that_are_not_finished) {
  Control c("<input id=c type=number required>");
  EXPECT(c.type("-"));
  EXPECT_EQ(c.text(), "-");
  EXPECT_EQ(c.value(), "");
  EXPECT(dom::validityOf(*c.e, {}).badInput);
  EXPECT(c.type("5"));
  EXPECT_EQ(c.value(), "-5");
  EXPECT(dom::validityOf(*c.e, {}).isValid());
  EXPECT(c.type("."));
  EXPECT_EQ(c.text(), "-5.");
  dom::setValue(*c.e, "7");
  EXPECT_EQ(c.text(), "7");
}

TEST(what_was_typed_ends_with_the_type) {
  Control c("<input id=c type=number>");
  c.type("abc");
  c.e->setAttribute(Atom("type"), "text");
  EXPECT_EQ(c.text(), "");
}
