#include "dom/forms.h"

#include "test.h"

namespace {

using namespace twb;
using namespace twb::dom;

struct Fixture {
  Document document;
  Element& body = document.createElement("body");
  Fixture() { document.append(body); }

  Element& add(Element& to, std::string_view name, std::initializer_list<std::pair<const char*, const char*>> attributes = {}) {
    Element& e = document.createElement(name);
    for (const auto& [n, v] : attributes) e.setAttribute(Atom(n), v);
    to.append(e);
    return e;
  }
  Element& option(Element& select, const char* text, bool selected = false) {
    Element& o = add(select, "option");
    o.append(document.createText(text));
    if (selected) o.setAttribute(Atom("selected"), "");
    return o;
  }
};

const PatternMatcher kNoPattern = [](const std::string&, const std::string&) { return false; };

}  // namespace

TEST(values_are_cleaned) {
  Fixture f;
  Element& text = f.add(f.body, "input", {{"value", "a\nb"}});
  EXPECT_EQ(valueOf(text), "ab");
  setValue(text, "x\r\ny");
  EXPECT_EQ(valueOf(text), "xy");
  EXPECT_EQ(text.attributeOrEmpty("value"), "a\nb");
  resetControl(text);
  EXPECT_EQ(valueOf(text), "ab");

  const auto clean = [&](const char* type, const char* value) {
    return sanitized(f.add(f.body, "input", {{"type", type}}), value);
  };
  EXPECT_EQ(clean("number", "1e3"), "1e3");
  EXPECT_EQ(clean("number", "+1"), "");
  EXPECT_EQ(clean("number", "abc"), "");
  EXPECT_EQ(clean("EMAIL", " a@b "), "a@b");
  EXPECT_EQ(clean("date", "2024-02-29"), "2024-02-29");
  EXPECT_EQ(clean("date", "2023-02-29"), "");
  EXPECT_EQ(clean("date", "1900-02-29"), "");
  EXPECT_EQ(clean("month", "2024-13"), "");
  EXPECT_EQ(clean("time", "23:59:30.5"), "23:59:30.5");
  EXPECT_EQ(clean("time", "24:00"), "");
  EXPECT_EQ(clean("week", "2024-W53"), "2024-W53");
  EXPECT_EQ(clean("datetime-local", "2024-01-01T10:00"), "2024-01-01T10:00");
  EXPECT_EQ(clean("color", "#ABCDEF"), "#abcdef");
  EXPECT_EQ(clean("color", "red"), "#000000");
  EXPECT_EQ(clean("range", "500"), "100");
  EXPECT_EQ(clean("range", ""), "50");
}

TEST(radio_buttons_exclude_each_other) {
  Fixture f;
  Element& form = f.add(f.body, "form");
  Element& a = f.add(form, "input", {{"type", "radio"}, {"name", "r"}, {"checked", ""}});
  Element& b = f.add(form, "input", {{"type", "radio"}, {"name", "r"}});
  Element& other = f.add(f.body, "input", {{"type", "radio"}, {"name", "r"}, {"checked", ""}});
  setChecked(b, true);
  EXPECT(!isChecked(a) && isChecked(b) && isChecked(other));
  EXPECT_EQ(radioGroup(a).size(), 2u);
}

TEST(select_shows_one_option) {
  Fixture f;
  Element& s = f.add(f.body, "select");
  EXPECT_EQ(selectedIndex(s), -1);
  Element& one = f.option(s, " one ");
  Element& two = f.option(s, "two\n words");
  EXPECT_EQ(selectedIndex(s), 0);
  EXPECT(isSelected(one));
  setSelected(two, true);
  EXPECT_EQ(valueOf(s), "two words");
  EXPECT(!isSelected(one));
  setSelected(two, false);
  EXPECT_EQ(selectedIndex(s), 0);
  setValue(s, "no such thing");
  EXPECT_EQ(selectedIndex(s), -1);
  resetControl(s);
  EXPECT_EQ(valueOf(s), "one");
  s.setAttribute(Atom("multiple"), "");
  setSelected(one, true);
  setSelected(two, true);
  EXPECT(isSelected(one) && isSelected(two));
}

TEST(entries_of_a_form) {
  Fixture f;
  Element& form = f.add(f.body, "form", {{"id", "f"}, {"method", "POST"}, {"action", " /go "}});
  f.add(form, "input", {{"name", "user"}, {"value", "Zoë & co"}});
  f.add(form, "input", {{"value", "no name"}});
  f.add(form, "input", {{"name", "off"}, {"disabled", ""}});
  f.add(form, "input", {{"type", "checkbox"}, {"name", "c"}});
  f.add(form, "input", {{"type", "checkbox"}, {"name", "c"}, {"checked", ""}});
  f.add(form, "input", {{"type", "submit"}, {"name", "unused"}});
  Element& button = f.add(form, "button", {{"name", "b"}, {"value", "1"}});
  Element& set = f.add(form, "fieldset", {{"disabled", ""}});
  f.add(set, "input", {{"name", "in-set"}});
  f.add(f.body, "textarea", {{"name", "t"}, {"form", "f"}}).append(f.document.createText("a\nb"));
  const auto entries = entriesOf(form, &button);
  EXPECT_EQ(urlEncoded(entries), "user=Zo%C3%AB+%26+co&c=on&b=1&t=a%0D%0Ab");
  Submission s = submissionOf(form, &button, entries, "X");
  EXPECT(s.isPost);
  EXPECT_EQ(s.url, "/go");
  EXPECT_EQ(s.contentType, "application/x-www-form-urlencoded");
  button.setAttribute(Atom("formenctype"), "multipart/form-data");
  s = submissionOf(form, &button, {{"a\"b", "1\n2", false, {}, {}}}, "X");
  EXPECT_EQ(*s.body.all(1000), "--X\r\nContent-Disposition: form-data; name=\"a%22b\"\r\n\r\n1\r\n2\r\n--X--\r\n");
  button.setAttribute(Atom("formmethod"), "get");
  EXPECT_EQ(submissionOf(form, &button, entries, "X").query, urlEncoded(entries));
  EXPECT(defaultButton(form)->attributeOrEmpty("name") == "unused");
}

TEST(controls_say_what_is_wrong) {
  Fixture f;
  Element& e = f.add(f.body, "input", {{"required", ""}, {"type", "email"}});
  EXPECT(validityOf(e, kNoPattern).valueMissing);
  setValue(e, "nobody");
  EXPECT(validityOf(e, kNoPattern).typeMismatch);
  setValue(e, "a@example.com");
  EXPECT(validityOf(e, kNoPattern).isValid());
  e.setAttribute(Atom("pattern"), "x");
  EXPECT(validityOf(e, kNoPattern).patternMismatch);
  Element& n = f.add(f.body, "input", {{"type", "number"}, {"min", "1"}, {"max", "5"}, {"value", "7"}});
  EXPECT(validityOf(n, kNoPattern).rangeOverflow);
  setValue(n, "1.5");
  EXPECT(validityOf(n, kNoPattern).stepMismatch);
  n.setAttribute(Atom("step"), "any");
  EXPECT(validityOf(n, kNoPattern).isValid());
  Element& t = f.add(f.body, "textarea", {{"maxlength", "2"}});
  setValue(t, "abc");
  EXPECT(validityOf(t, kNoPattern).isValid());  // scripts may do that
  t.control().isChangedByUser = true;
  EXPECT(validityOf(t, kNoPattern).tooLong);
}

TEST(files_of_a_form) {
  Fixture f;
  Element& form = f.add(f.body, "form", {{"method", "post"}, {"enctype", "multipart/form-data"}});
  Element& e = f.add(form, "input", {{"type", "file"}, {"name", "f"}, {"required", ""}});
  const auto body = [&](const char* type) {
    form.setAttribute(Atom("enctype"), type);
    return *submissionOf(form, nullptr, entriesOf(form, nullptr), "X").body.all(1000);
  };
  const auto isMissing = [&] { return validityOf(e, [](const std::string&, const std::string&) { return true; }).valueMissing; };
  EXPECT(isMissing());
  EXPECT_EQ(body("multipart/form-data"), "--X\r\nContent-Disposition: form-data; name=\"f\"; filename=\"\"\r\nContent-Type: application/octet-stream\r\n\r\n\r\n--X--\r\n");
  setFiles(e, {std::make_shared<const File>(File{std::string("one\n"), "a\"b.txt", "text/plain"}), std::make_shared<const File>(File{std::string("2"), "c", ""})});
  EXPECT(!isMissing());
  EXPECT_EQ(valueOf(e), "C:\\fakepath\\a\"b.txt");
  EXPECT_EQ(body("multipart/form-data"),
            "--X\r\nContent-Disposition: form-data; name=\"f\"; filename=\"a%22b.txt\"\r\nContent-Type: text/plain\r\n\r\none\n\r\n"
            "--X\r\nContent-Disposition: form-data; name=\"f\"; filename=\"c\"\r\nContent-Type: application/octet-stream\r\n\r\n2\r\n--X--\r\n");
  EXPECT_EQ(body(""), "f=a%22b.txt&f=c");
  resetControl(e);
  EXPECT(filesOf(e).empty() && valueOf(e).empty());
}
