#include "dom/forms.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <utility>

#include "base/strings.h"

namespace twb::dom {
namespace {

constexpr std::string_view kTypeNames[] = {
    "text", "search", "tel", "url", "email", "password", "number", "date", "month", "week", "time", "datetime-local",
    "range", "color", "checkbox", "radio", "file", "hidden", "submit", "image", "reset", "button"};

bool isInputLike(const Element& e) { return e.isHtml("input"); }

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && isHtmlSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && isHtmlSpace(s.back())) s.remove_suffix(1);
  return s;
}

std::string collapsed(const std::string& text) {
  std::string out;
  bool space = false;
  for (const char c : text) {
    if (isHtmlSpace(c)) {
      space = !out.empty();
      continue;
    }
    if (space) out += ' ';
    space = false;
    out += c;
  }
  return out;
}

bool isDigits(std::string_view s, size_t from, size_t count) {
  return s.size() >= from + count && std::all_of(s.begin() + static_cast<std::ptrdiff_t>(from),
                                                 s.begin() + static_cast<std::ptrdiff_t>(from + count), isAsciiDigit);
}
int number(std::string_view s, size_t from, size_t count) {
  int n = 0;
  std::from_chars(s.data() + from, s.data() + from + count, n);
  return n;
}

bool isMonth(std::string_view s) {
  const size_t y = s.size() - std::min<size_t>(s.size(), 3);
  return s.size() >= 7 && isDigits(s, 0, y) && s[y] == '-' && isDigits(s, y + 1, 2) && number(s, y + 1, 2) >= 1 &&
         number(s, y + 1, 2) <= 12 && s.find_first_not_of('0') < y;
}
bool isDate(std::string_view s) {
  if (s.size() < 10 || !isMonth(s.substr(0, s.size() - 3)) || s[s.size() - 3] != '-' || !isDigits(s, s.size() - 2, 2)) {
    return false;
  }
  const int month = number(s, s.size() - 5, 2), day = number(s, s.size() - 2, 2);
  constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  // The last four digits are enough to know leap years.
  const int y4 = number(s, s.size() - 10, 4);
  const bool isLeap = (y4 % 4 == 0 && y4 % 100 != 0) || y4 % 400 == 0;
  return day >= 1 && day <= kDays[month - 1] + (month == 2 && isLeap ? 1 : 0);
}
bool isTime(std::string_view s) {
  if (s.size() < 5 || !isDigits(s, 0, 2) || s[2] != ':' || !isDigits(s, 3, 2) || number(s, 0, 2) > 23 ||
      number(s, 3, 2) > 59) {
    return false;
  }
  if (s.size() == 5) return true;
  if (s.size() < 8 || s[5] != ':' || !isDigits(s, 6, 2) || number(s, 6, 2) > 59) return false;
  return s.size() == 8 || (s[8] == '.' && s.size() >= 10 && s.size() <= 12 && isDigits(s, 9, s.size() - 9));
}
bool isWeek(std::string_view s) {
  return s.size() >= 8 && isDigits(s, 0, s.size() - 4) && s.substr(s.size() - 4, 2) == "-W" &&
         isDigits(s, s.size() - 2, 2) && number(s, s.size() - 2, 2) >= 1 && number(s, s.size() - 2, 2) <= 53;
}
bool isDateTime(std::string_view s) {
  const size_t t = s.find_first_of("T ");
  return t != std::string_view::npos && isDate(s.substr(0, t)) && isTime(s.substr(t + 1));
}

void removeLineBreaks(std::string& s) { std::erase_if(s, [](char c) { return c == '\n' || c == '\r'; }); }

bool isEmailAddress(std::string_view s) {
  const size_t at = s.find('@');
  if (at == std::string_view::npos || at == 0) return false;
  constexpr std::string_view kLocal = ".!#$%&'*+/=?^_`{|}~-";
  if (!std::all_of(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(at),
                   [&](char c) { return isAsciiAlnum(c) || kLocal.find(c) != std::string_view::npos; })) {
    return false;
  }
  std::string_view domain = s.substr(at + 1);
  while (true) {
    const size_t dot = domain.find('.');
    const std::string_view label = domain.substr(0, dot);
    if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
        !std::all_of(label.begin(), label.end(), [](char c) { return isAsciiAlnum(c) || c == '-'; })) {
      return false;
    }
    if (dot == std::string_view::npos) return true;
    domain.remove_prefix(dot + 1);
  }
}

bool isAbsoluteUrl(std::string_view s) {
  const size_t colon = s.find(':');
  return colon != std::string_view::npos && colon > 0 && isAsciiAlnum(s[0]) && !isAsciiDigit(s[0]) &&
         s.size() > colon + 1 && std::all_of(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(colon), [](char c) {
           return isAsciiAlnum(c) || c == '+' || c == '-' || c == '.';
         });
}

// Where text with a default value comes from.
std::string defaultValue(const Element& e) {
  return e.isHtml("textarea") ? e.textContent() : e.attributeOrEmpty("value");
}

// Checkboxes and buttons keep their value in the attribute.
bool valueIsAttribute(const Element& e) {
  switch (inputType(e)) {
    case InputType::Checkbox:
    case InputType::Radio:
    case InputType::Hidden:
    case InputType::Submit:
    case InputType::Image:
    case InputType::Reset:
    case InputType::Button: return true;
    default: return false;
  }
}

std::string formatNumber(double d) {
  char buffer[64];
  const auto r = std::to_chars(buffer, buffer + sizeof buffer, d);
  return {buffer, r.ptr};
}

}  // namespace

std::optional<size_t> lengthAttribute(const Element& e, std::string_view name) {
  const std::string_view s = trimmed(e.attributeOrEmpty(name));
  size_t n = 0;
  if (s.empty() || !isAsciiDigit(s[0])) return std::nullopt;
  if (std::from_chars(s.data(), s.data() + s.size(), n).ec != std::errc()) return std::nullopt;
  return n;
}

std::optional<double> parseNumber(std::string_view s) {
  if (s.empty() || s[0] == '+' || s.back() == '.') return std::nullopt;
  const size_t digits = s[0] == '-' ? 1 : 0;
  if (digits >= s.size() || (!isAsciiDigit(s[digits]) && s[digits] != '.')) return std::nullopt;
  double d = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), d);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size() || !std::isfinite(d)) return std::nullopt;
  return d;
}

// ---- Kinds of controls ----

InputType inputType(const Element& input) {
  const std::string& type = input.attributeOrEmpty("type");
  for (size_t i = 0; i < std::size(kTypeNames); ++i) {
    if (equalsIgnoreAsciiCase(type, kTypeNames[i])) return static_cast<InputType>(i);
  }
  return InputType::Text;
}

std::string_view nameOf(InputType type) { return kTypeNames[static_cast<size_t>(type)]; }
bool isInput(const Element& e, InputType type) { return isInputLike(e) && inputType(e) == type; }

bool isTextControl(const Element& e) {
  return e.isHtml("textarea") || (isInputLike(e) && inputType(e) <= InputType::DateTimeLocal);
}

bool isCheckable(const Element& e) {
  return isInput(e, InputType::Checkbox) || isInput(e, InputType::Radio);
}

bool isSubmitButton(const Element& e) {
  if (e.isHtml("button")) {
    const std::string& type = e.attributeOrEmpty("type");
    return !equalsIgnoreAsciiCase(type, "button") && !equalsIgnoreAsciiCase(type, "reset");
  }
  return isInput(e, InputType::Submit) || isInput(e, InputType::Image);
}

bool isButton(const Element& e) {
  return e.isHtml("button") || (isInputLike(e) && inputType(e) >= InputType::Submit);
}

bool isListed(const Element& e) {
  return e.isHtml("input") || e.isHtml("button") || e.isHtml("select") || e.isHtml("textarea") ||
         e.isHtml("fieldset") || e.isHtml("output") || e.isHtml("object") || e.customControl();
}

bool isDisabled(const Element& e) {
  const bool isField = e.isHtml("input") || e.isHtml("button") || e.isHtml("select") || e.isHtml("textarea") ||
                       e.isHtml("fieldset") || e.customControl();
  if (!isField && !e.isHtml("option") && !e.isHtml("optgroup")) return false;
  if (e.hasAttribute("disabled")) return true;
  if (e.isHtml("option")) {
    const Element* p = e.parentElement();
    return p && p->isHtml("optgroup") && p->hasAttribute("disabled");
  }
  if (!isField) return false;
  // Controls in the first <legend> of a disabled <fieldset> stay enabled.
  const Element* child = &e;
  for (const Element* p = e.parentElement(); p; child = p, p = p->parentElement()) {
    if (!p->isHtml("fieldset") || !p->hasAttribute("disabled")) continue;
    const Element* legend = p->firstElementChild();
    while (legend && !legend->isHtml("legend")) legend = legend->nextElement();
    if (legend != child) return true;
  }
  return false;
}

bool isEditable(const Element& e) { return isTextControl(e) && !e.hasAttribute("readonly") && !isDisabled(e); }

// ---- Forms ----

Element* formOwner(const Element& control) {
  if (isListed(control) || control.isHtml("label")) {
    if (const std::string* id = control.attribute("form"); id && control.isConnected()) {
      Element* e = elementInTree(control, *id);
      return e && e->isHtml("form") ? e : nullptr;
    }
  }
  for (Element* p = control.parentElement(); p; p = p->parentElement()) {
    if (p->isHtml("form")) return p;
  }
  const ControlState* c = control.controlState();
  if (c && c->parserForm && &c->parserForm->root() == &control.root()) return c->parserForm;
  return nullptr;
}

std::vector<Element*> controlsOf(const Element& form) {
  std::vector<Element*> out;
  Node& root = const_cast<Element&>(form).root();
  for (Node* n = &root; n; n = n->next(&root)) {
    Element* e = asElement(n);
    if (e && isListed(*e) && formOwner(*e) == &form && !isInput(*e, InputType::Image)) out.push_back(e);
  }
  return out;
}

Element* defaultButton(const Element& form) {
  Node& root = const_cast<Element&>(form).root();
  for (Node* n = &root; n; n = n->next(&root)) {
    Element* e = asElement(n);
    if (e && isSubmitButton(*e) && formOwner(*e) == &form) return e;
  }
  return nullptr;
}

Element* controlOfLabel(const Element& label) {
  const auto isLabelable = [](const Element& e) {
    return e.isHtml("button") || e.isHtml("select") || e.isHtml("textarea") || e.isHtml("meter") ||
           e.isHtml("output") || e.isHtml("progress") || e.customControl() || (e.isHtml("input") && inputType(e) != InputType::Hidden);
  };
  if (const std::string* id = label.attribute("for")) {
    Element* e = elementInTree(label, *id);
    return e && isLabelable(*e) ? e : nullptr;
  }
  for (Node* n = label.firstChild(); n; n = n->next(&label)) {
    if (Element* e = asElement(n); e && isLabelable(*e)) return e;
  }
  return nullptr;
}

// ---- Values ----

std::string sanitized(const Element& input, std::string value) {
  if (!isInputLike(input)) return value;
  const auto keepIf = [&](bool isValid) { return isValid ? value : std::string(); };
  switch (inputType(input)) {
    case InputType::Text:
    case InputType::Search:
    case InputType::Tel:
    case InputType::Password: removeLineBreaks(value); return value;
    case InputType::Url:
    case InputType::Email: removeLineBreaks(value); return std::string(trimmed(value));
    case InputType::Number: return keepIf(parseNumber(value).has_value());
    case InputType::Date: return keepIf(isDate(value));
    case InputType::Month: return keepIf(isMonth(value));
    case InputType::Week: return keepIf(isWeek(value));
    case InputType::Time: return keepIf(isTime(value));
    case InputType::DateTimeLocal: return keepIf(isDateTime(value));
    case InputType::Color: {
      const bool ok = value.size() == 7 && value[0] == '#' && std::all_of(value.begin() + 1, value.end(), [](char c) {
                        const char l = asciiLower(c);
                        return isAsciiDigit(c) || (l >= 'a' && l <= 'f');
                      });
      return ok ? toAsciiLower(value) : "#000000";
    }
    case InputType::Range: {
      const double low = parseNumber(input.attributeOrEmpty("min")).value_or(0);
      const double high = parseNumber(input.attributeOrEmpty("max")).value_or(100);
      const double middle = high < low ? low : low + (high - low) / 2;
      const double v = parseNumber(value).value_or(middle);
      return formatNumber(std::max(low, std::min(high, v)));
    }
    default: return value;
  }
}

std::string valueOf(const Element& e) {
  const ControlState* c = e.controlState();
  if (e.isHtml("option")) {
    const std::string* v = e.attribute("value");
    return v ? *v : collapsed(e.textContent());
  }
  if (e.isHtml("select")) {
    const auto options = optionsOf(e);
    const int i = selectedIndex(e);
    return i < 0 ? "" : valueOf(*options[static_cast<size_t>(i)]);
  }
  if (e.isHtml("textarea")) return c && c->hasValue ? c->value : defaultValue(e);
  if (!isInputLike(e)) return e.attributeOrEmpty("value");
  if (valueIsAttribute(e)) {
    const std::string* v = e.attribute("value");
    return v ? *v : isCheckable(e) ? "on" : "";
  }
  // Scripts have never been told the real path.
  if (inputType(e) == InputType::File) return filesOf(e).empty() ? "" : "C:\\fakepath\\" + filesOf(e)[0]->name;
  return c && c->hasValue ? c->value : sanitized(e, defaultValue(e));
}

void setValue(Element& e, std::string value) {
  if (e.isHtml("select")) {
    const auto options = optionsOf(e);
    int index = -1;
    for (size_t i = 0; i < options.size() && index < 0; ++i) {
      if (valueOf(*options[i]) == value) index = static_cast<int>(i);
    }
    return select(e, index);
  }
  if (isInputLike(e) && inputType(e) == InputType::File) return;
  if (!e.isHtml("textarea") && (!isInputLike(e) || valueIsAttribute(e))) {
    return e.setAttribute(Atom("value"), std::move(value));
  }
  if (e.isHtml("textarea")) {
    // Only \n, however lines were ended.
    std::string clean;
    for (size_t i = 0; i < value.size(); ++i) {
      if (value[i] != '\r') {
        clean += value[i];
      } else if (i + 1 == value.size() || value[i + 1] != '\n') {
        clean += '\n';
      }
    }
    value = std::move(clean);
  }
  value = sanitized(e, std::move(value));
  const bool isSame = value == valueOf(e);
  ControlState& c = e.control();
  c.value = std::move(value);
  c.hasValue = true;
  c.typed.clear();
  if (!isSame) {
    c.selectionStart = c.selectionEnd = c.value.size();
    c.isBackward = false;
  }
  c.selectionStart = std::min(c.selectionStart, c.value.size());
  c.selectionEnd = std::min(c.selectionEnd, c.value.size());
  e.document().touch();
}

std::string textOf(const Element& e) {
  const ControlState* c = e.controlState();
  // It says nothing any more once the type is another.
  if (c && !c->typed.empty() && sanitized(e, c->typed) == c->value) return c->typed;
  return valueOf(e);
}

void setTypedText(Element& e, std::string text) {
  ControlState& c = e.control();
  c.value = sanitized(e, text);
  c.typed = c.value == text ? std::string() : std::move(text);
  c.hasValue = c.isChangedByUser = true;
  e.document().touch();
}

bool isChecked(const Element& e) {
  if (e.isHtml("option")) return isSelected(e);
  if (!isCheckable(e)) return false;
  const ControlState* c = e.controlState();
  return c && c->hasChecked ? c->isChecked : e.hasAttribute("checked");
}

std::vector<Element*> radioGroup(const Element& radio) {
  std::vector<Element*> out;
  auto& self = const_cast<Element&>(radio);
  const std::string& name = radio.attributeOrEmpty("name");
  if (name.empty()) return {&self};
  const Element* form = formOwner(radio);
  Node& root = self.root();
  for (Node* n = &root; n; n = n->next(&root)) {
    Element* e = asElement(n);
    if (e && isInput(*e, InputType::Radio) && e->attributeOrEmpty("name") == name && formOwner(*e) == form) {
      out.push_back(e);
    }
  }
  return out;
}

void setChecked(Element& e, bool checked) {
  if (checked && isInput(e, InputType::Radio)) {
    for (Element* other : radioGroup(e)) {
      if (other == &e) continue;
      other->control().isChecked = false;
      other->control().hasChecked = true;
    }
  }
  e.control().isChecked = checked;
  e.control().hasChecked = true;
  e.document().touch();
}

namespace {
struct Range {
  double low, high;
};
Range rangeOf(const Element& e) {
  const double low = parseNumber(e.attributeOrEmpty("min")).value_or(0);
  return {low, std::max(low, parseNumber(e.attributeOrEmpty("max")).value_or(100))};
}
}  // namespace

double rangePosition(const Element& range) {
  const auto [low, high] = rangeOf(range);
  return high > low ? std::clamp((parseNumber(valueOf(range)).value_or(low) - low) / (high - low), 0.0, 1.0) : 0;
}

void setRangePosition(Element& range, double position) {
  const auto [low, high] = rangeOf(range);
  double value = low + std::clamp(position, 0.0, 1.0) * (high - low);
  if (!equalsIgnoreAsciiCase(range.attributeOrEmpty("step"), "any")) {
    const double wanted = parseNumber(range.attributeOrEmpty("step")).value_or(1), step = wanted > 0 ? wanted : 1;
    value = std::min(low + std::round((value - low) / step) * step, low + std::floor((high - low) / step + 1e-9) * step);
    // Without the noise of adding fractions.
    value = std::round(value * 1e9) / 1e9;
  }
  setValue(range, formatNumber(value));
}

// ---- Lists of options ----

std::vector<Element*> optionsOf(const Element& select) {
  std::vector<Element*> out;
  for (Node* n = select.firstChild(); n; n = n->next(&select)) {
    Element* e = asElement(n);
    if (e && e->isHtml("option") && selectOf(*e) == &select) out.push_back(e);
  }
  return out;
}

Element* selectOf(const Element& option) {
  for (Element* p = option.parentElement(); p; p = p->parentElement()) {
    if (p->isHtml("select")) return p;
    if (p->isHtml("option") || p->isHtml("datalist")) return nullptr;
  }
  return nullptr;
}

namespace {

bool selectedness(const Element& option) {
  const ControlState* c = option.controlState();
  return c && c->hasChecked ? c->isChecked : option.hasAttribute("selected");
}

}  // namespace

bool isDropDown(const Element& select) {
  return !select.hasAttribute("multiple") && lengthAttribute(select, "size").value_or(1) <= 1;
}

int selectedIndex(const Element& select) {
  const auto options = optionsOf(select);
  if (select.hasAttribute("multiple")) {
    for (size_t i = 0; i < options.size(); ++i) {
      if (selectedness(*options[i])) return static_cast<int>(i);
    }
    return -1;
  }
  int last = -1;
  bool isDecided = false;  // that there is none
  for (size_t i = 0; i < options.size(); ++i) {
    if (selectedness(*options[i])) last = static_cast<int>(i);
    const ControlState* c = options[i]->controlState();
    isDecided |= c && c->hasChecked;
  }
  if (last >= 0 || !isDropDown(select) || isDecided) return last;
  for (size_t i = 0; i < options.size(); ++i) {
    if (!isDisabled(*options[i])) return static_cast<int>(i);
  }
  return -1;
}

bool isSelected(const Element& option) {
  const Element* list = selectOf(option);
  if (!list || list->hasAttribute("multiple")) return selectedness(option);
  const int i = selectedIndex(*list);
  return i >= 0 && optionsOf(*list)[static_cast<size_t>(i)] == &option;
}

void select(Element& select, int index) {
  const auto options = optionsOf(select);
  for (size_t i = 0; i < options.size(); ++i) {
    ControlState& c = options[i]->control();
    c.isChecked = static_cast<int>(i) == index;
    c.hasChecked = true;
  }
  select.document().touch();
}

void setSelected(Element& option, bool selected) {
  Element* list = selectOf(option);
  if (selected && list && !list->hasAttribute("multiple")) {
    const auto options = optionsOf(*list);
    return select(*list, static_cast<int>(std::find(options.begin(), options.end(), &option) - options.begin()));
  }
  option.control().isChecked = selected;
  option.control().hasChecked = true;
  if (!selected && list && isDropDown(*list)) {
    // Something always has to be selected.
    const auto options = optionsOf(*list);
    if (std::none_of(options.begin(), options.end(), [](const Element* o) { return selectedness(*o); })) {
      const auto first = std::find_if(options.begin(), options.end(), [](const Element* o) { return !isDisabled(*o); });
      if (first != options.end()) (*first)->control().isChecked = (*first)->control().hasChecked = true;
    }
  }
  option.document().touch();
}

std::string labelOf(const Element& option) {
  const std::string& label = option.attributeOrEmpty("label");
  return label.empty() ? collapsed(option.textContent()) : label;
}

void setFiles(Element& input, std::vector<std::shared_ptr<const File>> files) {
  input.control().files = std::move(files);
  input.document().touch();
}

const std::vector<std::shared_ptr<const File>>& filesOf(const Element& input) {
  static const std::vector<std::shared_ptr<const File>> kNone;
  const ControlState* const c = input.controlState();
  return c && isInput(input, InputType::File) ? c->files : kNone;
}

void resetControl(Element& e) {
  if (e.isHtml("select")) {
    for (Element* o : optionsOf(e)) {
      if (o->controlState()) o->control().hasChecked = false;
    }
  }
  if (e.controlState()) {
    ControlState& c = e.control();
    c.hasValue = c.hasChecked = c.isIndeterminate = c.isChangedByUser = false;
    c.value.clear();
    c.typed.clear();
    c.files.clear();
    c.selectionStart = c.selectionEnd = valueOf(e).size();
    c.scrollX = c.scrollY = 0;
  }
  e.document().touch();
}

// ---- Checking ----

std::optional<double> timeOf(const Element& e, const std::string& v) {
  if (v.empty()) return std::nullopt;
  std::tm tm{};
  tm.tm_mday = 1;
  tm.tm_year = 70;
  double seconds = 0;
  int week = 0;
  switch (inputType(e)) {
    case InputType::Date:
      if (std::sscanf(v.c_str(), "%d-%d-%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) != 3) return std::nullopt;
      break;
    case InputType::DateTimeLocal:
      if (std::sscanf(v.c_str(), "%d-%d-%d%*c%d:%d:%lf", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &seconds) < 5) return std::nullopt;
      break;
    case InputType::Month:
      if (std::sscanf(v.c_str(), "%d-%d", &tm.tm_year, &tm.tm_mon) != 2) return std::nullopt;
      break;
    case InputType::Time:
      if (std::sscanf(v.c_str(), "%d:%d:%lf", &tm.tm_hour, &tm.tm_min, &seconds) < 2) return std::nullopt;
      return (tm.tm_hour * 60 + tm.tm_min) * 60e3 + seconds * 1e3;
    case InputType::Week: {
      if (std::sscanf(v.c_str(), "%d-W%d", &tm.tm_year, &week) != 2) return std::nullopt;
      // Week 1 has the 4th of January; weeks start on Monday.
      tm.tm_year -= 1900;
      tm.tm_mday = 4;
      const auto fourth = static_cast<double>(::timegm(&tm));
      return (fourth - ((tm.tm_wday + 6) % 7) * 86400.0 + (week - 1) * 604800.0) * 1e3;
    }
    default: return std::nullopt;
  }
  tm.tm_year -= 1900;
  tm.tm_mon -= 1;
  return static_cast<double>(::timegm(&tm)) * 1e3 + seconds * 1e3;
}

std::optional<double> numberOf(const Element& e, const std::string& text) {
  if (isInput(e, InputType::Number) || isInput(e, InputType::Range)) return parseNumber(text);
  if (!isInput(e, InputType::Month)) return timeOf(e, text);
  int year = 0, month = 0;
  if (std::sscanf(text.c_str(), "%d-%d", &year, &month) != 2) return std::nullopt;
  return (year - 1970) * 12.0 + month - 1;
}

namespace {

// Whether there is a whole number of steps from where they begin to the value.
bool isAtStep(const Element& e, const std::string& value) {
  const InputType type = inputType(e);
  const std::string& text = e.attributeOrEmpty("step");
  if (equalsIgnoreAsciiCase(text, "any")) return true;
  constexpr double kSecond = 1000, kDay = 86400e3;
  const bool hasTime = type == InputType::Time || type == InputType::DateTimeLocal;
  const double unit = hasTime ? kSecond : type == InputType::Date ? kDay : type == InputType::Week ? 7 * kDay : 1;
  double step = parseNumber(text).value_or(0);
  if (step <= 0) step = hasTime ? 60 : 1;
  const auto start = [&](const char* name) -> std::optional<double> {
    const std::string& a = e.attributeOrEmpty(name);
    return a.empty() || sanitized(e, a) != a ? std::nullopt : numberOf(e, a);
  };
  auto base = start("min");
  if (!base) base = start("value");
  // The first week of 1970 began before the year did.
  const double from = base.value_or(type == InputType::Week ? -3 * kDay : 0), n = numberOf(e, value).value_or(0);
  const double steps = (n - from) / (step * unit), whole = std::round(steps);
  // What binary fractions cannot say is no mistake of the user.
  return std::abs(steps - whole) <= std::max(1.0, std::abs(whole)) * 1e-9;
}

}  // namespace

bool willValidate(const Element& e) {
  if (isDisabled(e)) return false;
  for (const Element* p = e.parentElement(); p; p = p->parentElement()) {
    if (p->isHtml("datalist")) return false;
  }
  if (e.isHtml("select")) return true;
  if (e.isHtml("button")) return isSubmitButton(e);
  if (e.isHtml("textarea") || e.customControl()) return !e.hasAttribute("readonly");
  if (!isInputLike(e)) return false;
  const InputType t = inputType(e);
  return t != InputType::Hidden && t != InputType::Reset && t != InputType::Button && !e.hasAttribute("readonly");
}

Validity validityOf(const Element& e, const PatternMatcher& matches) {
  if (const CustomControl* c = e.customControl()) return c->validity;
  Validity v;
  const auto fail = [&](bool& flag, std::string message) {
    flag = true;
    if (v.message.empty()) v.message = std::move(message);
  };
  if (const ControlState* c = e.controlState(); c && !c->customError.empty()) fail(v.customError, c->customError);
  if (e.isHtml("button") || !isListed(e)) return v;
  const bool isRequired = e.hasAttribute("required");
  if (e.isHtml("select")) {
    if (isRequired && valueOf(e).empty()) fail(v.valueMissing, "Please select an item in the list.");
    return v;
  }
  if (isCheckable(e)) {
    if (isInput(e, InputType::Checkbox)) {
      if (isRequired && !isChecked(e)) fail(v.valueMissing, "Please tick this box if you want to proceed.");
      return v;
    }
    const auto group = radioGroup(e);
    const bool isNeeded = std::any_of(group.begin(), group.end(), [](const Element* r) { return r->hasAttribute("required"); });
    if (isNeeded && std::none_of(group.begin(), group.end(), [](const Element* r) { return isChecked(*r); })) {
      fail(v.valueMissing, "Please select one of these options.");
    }
    return v;
  }
  const bool isRange = isInput(e, InputType::Range);
  if (!isTextControl(e) && !isRange) {
    if (isInput(e, InputType::File) && isRequired && filesOf(e).empty()) fail(v.valueMissing, "Please select a file.");
    return v;
  }
  const std::string value = valueOf(e);
  const ControlState* c = e.controlState();
  if (value.empty()) {
    if (isTextControl(e) && !trimmed(textOf(e)).empty()) {
      fail(v.badInput, isInput(e, InputType::Number) ? "Please enter a number." : "Please enter a valid value.");
    }
    if (isRequired && !isDisabled(e) && !e.hasAttribute("readonly")) fail(v.valueMissing, "Please fill out this field.");
    return v;
  }
  if (c && c->isChangedByUser) {
    const size_t length = utf16Length(value);
    if (const auto most = lengthAttribute(e, "maxlength"); most && length > *most) {
      fail(v.tooLong, "Please shorten this text to " + std::to_string(*most) + " characters or less.");
    }
    if (const auto least = lengthAttribute(e, "minlength"); least && length < *least) {
      fail(v.tooShort, "Please lengthen this text to " + std::to_string(*least) + " characters or more.");
    }
  }
  if (e.isHtml("textarea")) return v;
  const InputType type = inputType(e);
  if (type == InputType::Email) {
    std::string_view rest = value;
    bool isFine = true;
    while (e.hasAttribute("multiple") && rest.find(',') != std::string_view::npos) {
      isFine &= isEmailAddress(trimmed(rest.substr(0, rest.find(','))));
      rest.remove_prefix(rest.find(',') + 1);
    }
    if (!isFine || !isEmailAddress(trimmed(rest))) fail(v.typeMismatch, "Please enter an email address.");
  }
  if (type == InputType::Url && !isAbsoluteUrl(value)) fail(v.typeMismatch, "Please enter a URL.");
  const auto isMatched = [&](const std::string& pattern) {
    if (type != InputType::Email || !e.hasAttribute("multiple")) return matches(pattern, value);
    for (size_t at = 0; at <= value.size();) {
      const size_t end = std::min(value.find(',', at), value.size());
      if (!matches(pattern, value.substr(at, end - at))) return false;
      at = end + 1;
    }
    return true;
  };
  if (const std::string* pattern = e.attribute("pattern"); pattern && type <= InputType::Password && matches &&
                                                           !isMatched(*pattern)) {
    const std::string& title = e.attributeOrEmpty("title");
    fail(v.patternMismatch, "Please match the requested format" + (title.empty() ? "." : ": " + title));
  }
  if (type == InputType::Number || isRange) {
    const double n = parseNumber(value).value_or(0);
    const auto low = parseNumber(e.attributeOrEmpty("min")), high = parseNumber(e.attributeOrEmpty("max"));
    if (low && n < *low) fail(v.rangeUnderflow, "The value must be " + formatNumber(*low) + " or more.");
    if (high && n > *high) fail(v.rangeOverflow, "The value must be " + formatNumber(*high) + " or less.");
  } else if (type >= InputType::Date && type <= InputType::DateTimeLocal) {
    // These forms sort in the order of time, for years with four digits.
    const std::string &low = e.attributeOrEmpty("min"), &high = e.attributeOrEmpty("max");
    if (!low.empty() && sanitized(e, low) == low && value < low) fail(v.rangeUnderflow, "The value must be " + low + " or later.");
    if (!high.empty() && sanitized(e, high) == high && value > high) fail(v.rangeOverflow, "The value must be " + high + " or earlier.");
  }
  if ((type >= InputType::Date && type <= InputType::DateTimeLocal) || type == InputType::Number || isRange) {
    if (!isAtStep(e, value)) fail(v.stepMismatch, "Please enter a valid value.");
  }
  return v;
}

// ---- Sending ----

std::vector<FormEntry> entriesOf(const Element& form, const Element* submitter, int x, int y) {
  std::vector<FormEntry> out;
  const auto add = [&](const std::string& name, std::string value) { out.push_back({name, std::move(value), false, {}, {}}); };
  Node& root = const_cast<Element&>(form).root();
  for (Node* n = &root; n; n = n->next(&root)) {
    const Element* e = asElement(n);
    if (!e || !isListed(*e) || e->isHtml("fieldset") || e->isHtml("output") || e->isHtml("object") ||
        formOwner(*e) != &form || isDisabled(*e) || (isButton(*e) && e != submitter) ||
        (isCheckable(*e) && !isChecked(*e))) {
      continue;
    }
    bool isInDatalist = false;
    for (const Element* p = e->parentElement(); p; p = p->parentElement()) isInDatalist |= p->isHtml("datalist");
    if (isInDatalist) continue;
    const std::string& name = e->attributeOrEmpty("name");
    if (const CustomControl* c = e->customControl()) {
      out.insert(out.end(), c->entries.begin(), c->entries.end());
      if (c->value && !name.empty()) add(name, *c->value);
      continue;
    }
    if (isInput(*e, InputType::Image)) {
      const std::string prefix = name.empty() ? "" : name + ".";
      add(prefix + "x", std::to_string(x));
      add(prefix + "y", std::to_string(y));
      continue;
    }
    if (name.empty()) continue;
    if (e->isHtml("select")) {
      for (const Element* o : optionsOf(*e)) {
        if (isSelected(*o) && !isDisabled(*o)) add(name, valueOf(*o));
      }
    } else if (isInput(*e, InputType::File)) {
      const auto& files = filesOf(*e);
      if (files.empty()) out.push_back({name, "", true, "", "application/octet-stream"});
      for (const auto& f : files) out.push_back({name, "", true, f->name, f->type, f->content});
    } else if (isInput(*e, InputType::Hidden) && equalsIgnoreAsciiCase(name, "_charset_")) {
      add(name, "UTF-8");
    } else {
      add(name, valueOf(*e));
    }
  }
  return out;
}

namespace {

// Line breaks are sent as \r\n.
std::string withCrLf(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r') {
      out += "\r\n";
      if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
    } else if (s[i] == '\n') {
      out += "\r\n";
    } else {
      out += s[i];
    }
  }
  return out;
}

std::string headerValue(const std::string& s) {
  std::string out;
  for (const char c : s) {
    if (c == '"') {
      out += "%22";
    } else if (c == '\r') {
      out += "%0D";
    } else if (c == '\n') {
      out += "%0A";
    } else {
      out += c;
    }
  }
  return out;
}

}  // namespace

std::string urlEncoded(const std::vector<FormEntry>& entries) {
  std::string out;
  const auto add = [&](const std::string& s) {
    for (const char c : s) {
      if (isAsciiAlnum(c) || c == '*' || c == '-' || c == '.' || c == '_') {
        out += c;
      } else if (c == ' ') {
        out += '+';
      } else {
        constexpr char kHex[] = "0123456789ABCDEF";
        const auto b = static_cast<uint8_t>(c);
        out += {'%', kHex[b >> 4], kHex[b & 15]};
      }
    }
  };
  for (const FormEntry& e : entries) {
    if (!out.empty()) out += '&';
    add(withCrLf(e.name));
    out += '=';
    add(withCrLf(e.isFile ? e.fileName : e.value));
  }
  return out;
}

Content multipart(const std::vector<FormEntry>& entries, const std::string& boundary) {
  Content all;
  std::string out;
  for (const FormEntry& e : entries) {
    out += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + headerValue(withCrLf(e.name)) + "\"";
    if (e.isFile) {
      out += "; filename=\"" + headerValue(e.fileName) + "\"\r\nContent-Type: " +
             (e.fileType.empty() ? "application/octet-stream" : e.fileType);
    }
    out += "\r\n\r\n";
    if (e.isFile) {
      all.append(std::exchange(out, {}));
      all.append(e.content);
    } else {
      out += withCrLf(e.value);
    }
    out += "\r\n";
  }
  all.append(out + "--" + boundary + "--\r\n");
  return all;
}

std::string plainText(const std::vector<FormEntry>& entries) {
  std::string out;
  for (const FormEntry& e : entries) out += withCrLf(e.name) + "=" + withCrLf(e.isFile ? e.fileName : e.value) + "\r\n";
  return out;
}

Submission submissionOf(const Element& form, const Element* submitter, std::vector<FormEntry> entries,
                        const std::string& boundary) {
  const auto attribute = [&](std::string_view own, std::string_view onButton) -> const std::string& {
    const std::string* v = submitter ? submitter->attribute(onButton) : nullptr;
    return v ? *v : form.attributeOrEmpty(own);
  };
  Submission out;
  out.url = trimmed(attribute("action", "formaction"));
  out.target = attribute("target", "formtarget");
  const std::string& method = attribute("method", "formmethod");
  out.isPost = equalsIgnoreAsciiCase(method, "post");
  out.isDialog = equalsIgnoreAsciiCase(method, "dialog");
  if (!out.isPost) {
    out.query = urlEncoded(entries);
    return out;
  }
  const std::string& type = attribute("enctype", "formenctype");
  if (equalsIgnoreAsciiCase(type, "multipart/form-data")) {
    out.contentType = "multipart/form-data; boundary=" + boundary;
    out.body = multipart(entries, boundary);
  } else if (equalsIgnoreAsciiCase(type, "text/plain")) {
    out.contentType = "text/plain";
    out.body = plainText(entries);
  } else {
    out.contentType = "application/x-www-form-urlencoded";
    out.body = urlEncoded(entries);
  }
  return out;
}

}  // namespace twb::dom
