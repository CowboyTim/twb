#include <algorithm>
#include <cmath>
#include <ctime>
#include <tuple>

#include "base/strings.h"
#include "bindings/form_util.h"
#include "bindings/custom_elements.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "bindings/transfer.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;

// ---- Checking ----

dom::PatternMatcher patternMatcher(Context& c) {
  return [&c](const std::string& pattern, const std::string& text) {
    VM& vm = c.vm();
    // It has to be valid by itself, not only with the brackets.
    makeRegExp(vm, vm.string(pattern), vm.string(Chars("v")));
    if (vm.hasException()) {
      vm.takeException();
      return true;
    }
    RegExpObject* r = makeRegExp(vm, vm.string("^(?:" + pattern + ")$"), vm.string(Chars("v")));
    if (vm.hasException()) {
      vm.takeException();
      return true;
    }
    const Value found = callMethod(vm, r, vm.names.exec, {vm.string(text)});
    if (vm.hasException()) {
      vm.takeException();
      return true;
    }
    return !found.isNull();
  };
}

namespace {
dom::Validity validity(Context& c, const Element& e) { return dom::validityOf(e, patternMatcher(c)); }
}  // namespace

bool checkValidity(Context& c, Element& e) {
  if (!dom::willValidate(e) || validity(c, e).isValid()) return true;
  c.fire(e, "invalid", false, true);
  return false;
}

Element* FormControl_form(Context&, Element& self) { return dom::formOwner(self); }
bool FormControl_willValidate(Context&, Element& self) { return dom::willValidate(self); }
ValidityState* FormControl_validity(Context& c, Element& self) {
  return c.part(self, "validity", [&] { return c.make<ValidityState>(Id::ValidityState, c.wrap(self)); });
}
std::string FormControl_validationMessage(Context& c, Element& self) { return dom::willValidate(self) ? validity(c, self).message : ""; }
bool FormControl_checkValidity(Context& c, Element& self) { return checkValidity(c, self); }
bool FormControl_reportValidity(Context& c, Element& self) {
  if (checkValidity(c, self)) return true;
  c.client().reportInvalid(self);
  return false;
}
void FormControl_setCustomValidity(Context&, Element& self, const std::string& error) { self.control().customError = error; }
Collection* FormControl_labels(Context& c, Element& self) {
  return c.part(self, "labels", [&] {
    return makeCollection(c, Id::NodeList, self, [&self](std::vector<Node*>& out) {
      Node& root = self.root();
      for (Node* n = &root; n; n = n->next(&root)) {
        if (const Element* e = dom::asElement(n); e && e->isHtml("label") && dom::controlOfLabel(*e) == &self) out.push_back(n);
      }
    });
  });
}

#define TWB_VALIDITY(name) \
  bool ValidityState_##name(Context& c, ValidityState& self) { return validity(c, static_cast<Element&>(*self.owner->node)).name; }
TWB_VALIDITY(valueMissing)
TWB_VALIDITY(typeMismatch)
TWB_VALIDITY(patternMismatch)
TWB_VALIDITY(tooLong)
TWB_VALIDITY(tooShort)
TWB_VALIDITY(rangeUnderflow)
TWB_VALIDITY(rangeOverflow)
TWB_VALIDITY(stepMismatch)
TWB_VALIDITY(badInput)
TWB_VALIDITY(customError)
#undef TWB_VALIDITY
bool ValidityState_valid(Context& c, ValidityState& self) { return validity(c, static_cast<Element&>(*self.owner->node)).isValid(); }

// ---- Forms ----

namespace {
std::string actionOf(Context& c, const Element& e, const char* name) {
  const std::string* v = e.attribute(name);
  return v && !v->empty() ? reflectUrl(c, e, name) : c.document().url;
}
}  // namespace

std::string HTMLFormElement_action(Context& c, Element& self) { return actionOf(c, self, "action"); }
void HTMLFormElement_set_action(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("action"), value); }
Collection* HTMLFormElement_elements(Context& c, Element& self) {
  return c.part(self, "elements", [&] {
    return makeCollection(c, Id::HTMLFormControlsCollection, self, [&self](std::vector<Node*>& out) {
      for (Element* e : dom::controlsOf(self)) out.push_back(e);
    });
  });
}
uint32_t HTMLFormElement_length(Context& c, Element& self) { return HTMLFormElement_elements(c, self)->size(c); }
void HTMLFormElement_submit(Context& c, Element& self) {
  if (self.isConnected()) c.client().submit(self, nullptr);
}
void HTMLFormElement_requestSubmit(Context& c, Element& self, Element* submitter) {
  if (submitter && !dom::isSubmitButton(*submitter)) return typeError(c, "this is no button that submits");
  if (submitter && dom::formOwner(*submitter) != &self) return domError(c, "NotFoundError", "the button belongs to another form");
  requestSubmit(c, self, submitter);
}
void requestSubmit(Context& c, Element& form, Element* submitter) {
  if (!form.isConnected()) return;
  // Handlers that ask for the same again get what is under way.
  if (std::find(c.submitting.begin(), c.submitting.end(), &form) != c.submitting.end()) return;
  c.submitting.push_back(&form);
  const bool isUnchecked = form.hasAttribute("novalidate") || (submitter && submitter->hasAttribute("formnovalidate"));
  bool isWanted = isUnchecked || HTMLFormElement_reportValidity(c, form);
  if (isWanted) isWanted = c.dispatch(*c.event(Id::SubmitEvent, "submit", true, true, {{"submitter", toJs(c, submitter)}}), form);
  c.submitting.pop_back();
  if (isWanted) c.client().submit(form, submitter);
}
void HTMLFormElement_reset(Context& c, Element& self) {
  if (!c.fire(self, "reset", true, true)) return;
  for (Element* e : dom::controlsOf(self)) {
    if (e->isHtml("output") && e->controlState() && e->controlState()->hasValue) Node_set_textContent(c, *e, e->control().value);
    dom::resetControl(*e);
    if (e->customControl()) c.customReactions().formReset(*e);
  }
  c.client().documentChanged();
}
void resetForm(Context& c, Element& form) { HTMLFormElement_reset(c, form); }
bool HTMLFormElement_checkValidity(Context& c, Element& self) {
  bool isValid = true;
  for (Element* e : dom::controlsOf(self)) isValid &= checkValidity(c, *e);
  return isValid;
}
bool HTMLFormElement_reportValidity(Context& c, Element& self) {
  Element* first = nullptr;
  for (Element* e : dom::controlsOf(self)) {
    if (!checkValidity(c, *e) && !first) first = e;
  }
  if (first) c.client().reportInvalid(*first);
  return !first;
}

// ---- Text ----

namespace {

bool hasSelection(const Element& e) {
  if (e.isHtml("textarea")) return true;
  const dom::InputType t = dom::inputType(e);
  return t == dom::InputType::Text || t == dom::InputType::Search || t == dom::InputType::Url || t == dom::InputType::Tel || t == dom::InputType::Password;
}
// Without anything done yet, the cursor is at the start.
std::optional<uint32_t> selectionAt(const Element& e, bool isStart) {
  if (!hasSelection(e)) return std::nullopt;
  const dom::ControlState* s = e.controlState();
  const std::string value = dom::valueOf(e);
  return s ? static_cast<uint32_t>(toUtf16Offset(value, std::min(value.size(), isStart ? s->selectionStart : s->selectionEnd))) : 0;
}
bool setSelection(Context& c, Element& e, uint32_t start, uint32_t end, const std::string& direction) {
  if (!hasSelection(e)) return c.throwDom("InvalidStateError", "this control has no selection"), false;
  const std::string value = dom::valueOf(e);
  dom::ControlState& s = e.control();
  const auto before = std::tuple(s.selectionStart, s.selectionEnd, s.isBackward);
  s.selectionEnd = toByteOffset(value, end);
  s.selectionStart = std::min(s.selectionEnd, toByteOffset(value, start));
  s.isBackward = direction == "backward";
  if (before != std::tuple(s.selectionStart, s.selectionEnd, s.isBackward)) c.controlSelected(e);
  e.document().touch();
  c.client().documentChanged();
  return true;
}
std::string directionOf(const Element& e) { return e.controlState() && e.controlState()->isBackward ? "backward" : "none"; }

}  // namespace

void TextControl_select(Context& c, Element& self) {
  if (!dom::isTextControl(self)) return;
  const std::string value = dom::valueOf(self);
  dom::ControlState& s = self.control();
  if (s.selectionStart != 0 || s.selectionEnd != value.size()) c.controlSelected(self);
  s.selectionStart = 0;
  s.selectionEnd = value.size();
  c.client().documentChanged();
}
std::optional<uint32_t> TextControl_selectionStart(Context&, Element& self) { return selectionAt(self, true); }
std::optional<uint32_t> TextControl_selectionEnd(Context&, Element& self) { return selectionAt(self, false); }
void TextControl_set_selectionStart(Context& c, Element& self, const std::optional<uint32_t>& value) {
  const uint32_t start = value.value_or(0);
  setSelection(c, self, start, std::max(start, selectionAt(self, false).value_or(0)), directionOf(self));
}
void TextControl_set_selectionEnd(Context& c, Element& self, const std::optional<uint32_t>& value) {
  setSelection(c, self, selectionAt(self, true).value_or(0), value.value_or(0), directionOf(self));
}
std::optional<std::string> TextControl_selectionDirection(Context&, Element& self) {
  return hasSelection(self) ? std::optional(directionOf(self)) : std::nullopt;
}
void TextControl_set_selectionDirection(Context& c, Element& self, const std::optional<std::string>& value) {
  setSelection(c, self, selectionAt(self, true).value_or(0), selectionAt(self, false).value_or(0), value.value_or("none"));
}
void TextControl_setSelectionRange(Context& c, Element& self, const std::optional<uint32_t>& start, const std::optional<uint32_t>& end,
                                   const std::optional<std::string>& direction) {
  setSelection(c, self, start.value_or(0), end.value_or(0), direction.value_or("none"));
}
void TextControl_setRangeText(Context& c, Element& self, const std::string& text, const std::optional<uint32_t>& start,
                              const std::optional<uint32_t>& end, const std::string& mode) {
  if (!hasSelection(self)) return domError(c, "InvalidStateError", "this control has no selection");
  const std::string value = dom::valueOf(self);
  size_t selected[] = {self.control().selectionStart, self.control().selectionEnd};
  const size_t from = start ? toByteOffset(value, *start) : std::min(value.size(), selected[0]);
  const size_t to = start && end ? toByteOffset(value, *end) : std::min(value.size(), selected[1]);
  if (from > to) return domError(c, "IndexSizeError", "the start is behind the end");
  dom::setValue(self, value.substr(0, from) + text + value.substr(to));
  const size_t after = from + text.size();
  for (size_t& s : selected) {
    if (s > to) {
      s = s + text.size() - (to - from);
    } else if (s > from) {
      s = &s == selected ? from : after;
    }
  }
  dom::ControlState& s = self.control();
  const auto before = std::pair(s.selectionStart, s.selectionEnd);
  s.selectionStart = mode == "select" || mode == "start" ? from : mode == "end" ? after : selected[0];
  s.selectionEnd = mode == "select" || mode == "end" ? after : mode == "start" ? from : selected[1];
  if (before != std::pair(s.selectionStart, s.selectionEnd)) c.controlSelected(self);
}

// ---- <input> ----

namespace {
// Where its FileList is, or null if there is none yet.
Object*& filesPart(Context& c, Element& input) {
  auto& parts = c.wrap(input)->parts;
  for (auto& [name, o] : parts) {
    if (name == std::string_view("files")) return o;
  }
  return parts.emplace_back("files", nullptr).second;
}
}  // namespace

bool HTMLInputElement_checked(Context&, Element& self) {
  const dom::ControlState* s = self.controlState();
  return s && s->hasChecked ? s->isChecked : self.hasAttribute("checked");
}
void HTMLInputElement_set_checked(Context& c, Element& self, bool value) {
  dom::setChecked(self, value);
  c.client().documentChanged();
}
Value HTMLInputElement_files(Context& c, Element& self) {
  if (!dom::isInput(self, dom::InputType::File)) return Value::null();
  const auto& files = dom::filesOf(self);
  auto& known = filesPart(c, self);
  if (known && static_cast<FileList*>(known)->from == files) return known;
  // Another one, as scripts may go on with the old one.
  auto* const list = c.make<FileList>(Id::FileList);
  known = list;
  list->from = files;
  for (const auto& f : files) {
    auto* const file = c.make<Blob>(Id::File, f->content, f->type);
    file->name = f->name;
    file->lastModified = f->modified;
    list->files.push_back(file);
  }
  return list;
}
void HTMLInputElement_set_files(Context& c, Element& self, Value value) {
  if (value.isNullish()) return;
  auto* const list = objectOf<FileList>(c, value, Id::FileList);
  if (!list) return typeError(c, "that is no FileList");
  if (!dom::isInput(self, dom::InputType::File)) return;
  std::vector<std::shared_ptr<const dom::File>> files;
  for (const Value v : list->files) {
    const auto& file = *static_cast<Blob*>(v.asObject());
    files.push_back(std::make_shared<const dom::File>(dom::File{file.content, file.name, file.type, file.lastModified}));
  }
  list->from = files;
  filesPart(c, self) = list;
  dom::setFiles(self, std::move(files));
  c.client().documentChanged();
}
std::string HTMLInputElement_formAction(Context& c, Element& self) { return actionOf(c, self, "formaction"); }
void HTMLInputElement_set_formAction(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("formaction"), value); }
bool HTMLInputElement_indeterminate(Context&, Element& self) { return self.controlState() && self.controlState()->isIndeterminate; }
void HTMLInputElement_set_indeterminate(Context& c, Element& self, bool value) {
  self.control().isIndeterminate = value;
  c.client().documentChanged();
}
Element* HTMLInputElement_list(Context&, Element& self) {
  const std::string* id = self.attribute("list");
  Element* e = id ? dom::elementInTree(self, *id) : nullptr;
  return e && e->isHtml("datalist") ? e : nullptr;
}
std::string HTMLInputElement_type(Context&, Element& self) { return std::string(dom::nameOf(dom::inputType(self))); }
void HTMLInputElement_set_type(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("type"), value); }
std::string HTMLInputElement_value(Context&, Element& self) { return dom::valueOf(self); }
void HTMLInputElement_set_value(Context& c, Element& self, const std::string& value) {
  if (dom::isInput(self, dom::InputType::File)) {
    if (!value.empty()) return domError(c, "InvalidStateError", "a script cannot choose files");
    dom::setFiles(self, {});
    return c.client().documentChanged();
  }
  dom::setValue(self, value);
  if (self.controlState()) self.control().isChangedByUser = false;
  c.client().documentChanged();
}

namespace {

// Milliseconds since 1970, for the types that stand for a time.
std::string timeText(dom::InputType type, double ms) {
  const auto s = static_cast<std::time_t>(std::floor(ms / 1e3));
  std::tm tm{};
  ::gmtime_r(&s, &tm);
  const char* const format = type == dom::InputType::Date    ? "%Y-%m-%d"
                             : type == dom::InputType::Month ? "%Y-%m"
                             : type == dom::InputType::Week  ? "%G-W%V"
                             : type == dom::InputType::Time  ? (tm.tm_sec ? "%H:%M:%S" : "%H:%M")
                                                             : (tm.tm_sec ? "%Y-%m-%dT%H:%M:%S" : "%Y-%m-%dT%H:%M");
  char out[40];
  std::strftime(out, sizeof out, format, &tm);
  return out;
}
bool isNumeric(const Element& e) { return dom::isInput(e, dom::InputType::Number) || dom::isInput(e, dom::InputType::Range); }
std::string numberText(Context& c, double d) { return js::toString(c.vm(), Value::number(d))->toUtf8(); }

// As a time, for a count of months since January 1970.
double monthStart(double months) {
  std::tm tm{};
  tm.tm_mday = 1;
  tm.tm_year = 70 + static_cast<int>(std::floor(std::clamp(months, -23640.0, 3e6) / 12));
  tm.tm_mon = static_cast<int>(std::clamp(months, -23640.0, 3e6) - (tm.tm_year - 70) * 12.0);
  return static_cast<double>(::timegm(&tm)) * 1e3;
}

void step(Context& c, Element& e, int32_t n) {
  if (!isNumeric(e) || equalsIgnoreAsciiCase(e.attributeOrEmpty("step"), "any")) return domError(c, "InvalidStateError", "this control has no steps");
  dom::setValue(e, stepped(e, n));
  c.client().documentChanged();
}

}  // namespace

std::string stepped(const Element& e, int32_t n) {
  double size = dom::parseNumber(e.attributeOrEmpty("step")).value_or(1);
  if (size <= 0) size = 1;
  const auto low = dom::parseNumber(e.attributeOrEmpty("min")), high = dom::parseNumber(e.attributeOrEmpty("max"));
  const double base = low.value_or(0);
  const double old = dom::parseNumber(dom::valueOf(e)).value_or(0);
  double steps = (old - base) / size;
  // Goes to the next multiple first.
  if (std::abs(steps - std::round(steps)) > 1e-9) {
    steps = n > 0 ? std::floor(steps) + n : std::ceil(steps) + n;
  } else {
    steps = std::round(steps) + n;
  }
  double d = base + steps * size;
  if (high && d > *high) d = base + std::floor((*high - base) / size) * size;
  if (low && d < *low) d = *low;
  // Without the noise of binary fractions.
  char out[40];
  std::snprintf(out, sizeof out, "%.12g", d);
  return out;
}

Value HTMLInputElement_valueAsDate(Context& c, Element& self) {
  const dom::InputType type = dom::inputType(self);
  const auto t = type == dom::InputType::DateTimeLocal ? std::nullopt : dom::timeOf(self, dom::valueOf(self));
  if (!t) return Value::null();
  return c.dateFrom(*t);
}
void HTMLInputElement_set_valueAsDate(Context& c, Element& self, Value value) {
  const dom::InputType type = dom::inputType(self);
  if (type < dom::InputType::Date || type >= dom::InputType::DateTimeLocal) return domError(c, "InvalidStateError", "this control has no date");
  if (value.isNull()) return dom::setValue(self, "");
  const double ms = toNumber(c.vm(), value);
  if (!c.vm().hasException()) dom::setValue(self, std::isfinite(ms) ? timeText(type, ms) : "");
}
double HTMLInputElement_valueAsNumber(Context&, Element& self) {
  return dom::numberOf(self, dom::valueOf(self)).value_or(std::nan(""));
}
void HTMLInputElement_set_valueAsNumber(Context& c, Element& self, double value) {
  if (std::isinf(value)) return typeError(c, "the number is not finite");
  const dom::InputType type = dom::inputType(self);
  if (isNumeric(self)) return dom::setValue(self, std::isnan(value) ? "" : numberText(c, value));
  if (type < dom::InputType::Date || type > dom::InputType::DateTimeLocal) return domError(c, "InvalidStateError", "this control has no number");
  dom::setValue(self, std::isnan(value) ? "" : timeText(type, type == dom::InputType::Month ? monthStart(value) : value));
}
void HTMLInputElement_stepUp(Context& c, Element& self, int32_t n) { step(c, self, n); }
void HTMLInputElement_stepDown(Context& c, Element& self, int32_t n) { step(c, self, -n); }
void HTMLInputElement_showPicker(Context& c, Element& self) {
  if (dom::isDisabled(self) || self.hasAttribute("readonly")) return domError(c, "InvalidStateError", "the control cannot be changed");
  const bool isAllowed = dom::isInput(self, dom::InputType::File) ? c.client().showPicker(self) : c.client().mayUseClipboard();
  if (!isAllowed) domError(c, "NotAllowedError", "this is only possible in answer to something that the user does");
}

// ---- <textarea> and <button> ----

std::string HTMLTextAreaElement_type(Context&, Element&) { return "textarea"; }
std::string HTMLTextAreaElement_defaultValue(Context&, Element& self) { return self.textContent(); }
void HTMLTextAreaElement_set_defaultValue(Context& c, Element& self, const std::string& value) { Node_set_textContent(c, self, value); }
std::string HTMLTextAreaElement_value(Context&, Element& self) { return dom::valueOf(self); }
void HTMLTextAreaElement_set_value(Context& c, Element& self, const std::string& value) {
  dom::setValue(self, value);
  self.control().isChangedByUser = false;
  c.client().documentChanged();
}
uint32_t HTMLTextAreaElement_textLength(Context&, Element& self) { return static_cast<uint32_t>(utf16Length(dom::valueOf(self))); }
std::string HTMLButtonElement_formAction(Context& c, Element& self) { return actionOf(c, self, "formaction"); }
void HTMLButtonElement_set_formAction(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("formaction"), value); }

// ---- <select> ----

std::string HTMLSelectElement_type(Context&, Element& self) { return self.hasAttribute("multiple") ? "select-multiple" : "select-one"; }
Collection* HTMLSelectElement_options(Context& c, Element& self) {
  return c.part(self, "options", [&] {
    return makeCollection(c, Id::HTMLOptionsCollection, self, [&self](std::vector<Node*>& out) {
      for (Element* e : dom::optionsOf(self)) out.push_back(e);
    });
  });
}
uint32_t HTMLSelectElement_length(Context&, Element& self) { return static_cast<uint32_t>(dom::optionsOf(self).size()); }
void HTMLSelectElement_set_length(Context&, Element& self, uint32_t value) {
  auto options = dom::optionsOf(self);
  while (options.size() > value) {
    options.back()->remove();
    options.pop_back();
  }
  if (value > 100000) return;
  for (size_t i = options.size(); i < value; ++i) self.append(self.document().createElement("option"));
}
Element* HTMLSelectElement_item(Context&, Element& self, uint32_t index) {
  const auto options = dom::optionsOf(self);
  return index < options.size() ? options[index] : nullptr;
}
Element* HTMLSelectElement_namedItem(Context&, Element& self, const std::string& name) {
  for (Element* e : dom::optionsOf(self)) {
    if (!name.empty() && (e->id() == name || e->attributeOrEmpty("name") == name)) return e;
  }
  return nullptr;
}
void HTMLSelectElement_add(Context& c, Element& self, Element* element, Value before) {
  Node* reference = objectOf<Node>(c, before, Id::HTMLElement);
  if (!reference && before.isNumber()) {
    const auto options = dom::optionsOf(self);
    const double i = before.asNumber();
    if (i >= 0 && i < static_cast<double>(options.size())) reference = options[static_cast<size_t>(i)];
  }
  if (reference && !self.contains(*reference)) return domError(c, "NotFoundError", "the option is not in this list");
  insert(c, reference && reference->parent() ? *reference->parent() : self, *element, reference);
}
void HTMLSelectElement_remove(Context&, Element& self, const std::optional<int32_t>& index) {
  if (!index) return self.remove();
  const auto options = dom::optionsOf(self);
  if (*index >= 0 && *index < static_cast<int32_t>(options.size())) options[static_cast<size_t>(*index)]->remove();
}
Collection* HTMLSelectElement_selectedOptions(Context& c, Element& self) {
  return c.part(self, "selectedOptions", [&] {
    return elementsBelow(c, self, [](const Element& e) { return e.isHtml("option") && dom::isSelected(e); });
  });
}
int32_t HTMLSelectElement_selectedIndex(Context&, Element& self) { return dom::selectedIndex(self); }
void HTMLSelectElement_set_selectedIndex(Context& c, Element& self, int32_t value) {
  dom::select(self, value);
  c.client().documentChanged();
}
std::string HTMLSelectElement_value(Context&, Element& self) { return dom::valueOf(self); }
void HTMLSelectElement_set_value(Context& c, Element& self, const std::string& value) {
  dom::setValue(self, value);
  c.client().documentChanged();
}
Collection* HTMLDataListElement_options(Context& c, Element& self) {
  return c.part(self, "options", [&] { return elementsBelow(c, self, [](const Element& e) { return e.isHtml("option"); }); });
}

Element* HTMLOptionElement_form(Context&, Element& self) {
  const Element* list = dom::selectOf(self);
  return list ? dom::formOwner(*list) : nullptr;
}
std::string HTMLOptionElement_label(Context&, Element& self) { return dom::labelOf(self); }
void HTMLOptionElement_set_label(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("label"), value); }
bool HTMLOptionElement_selected(Context&, Element& self) { return dom::isSelected(self); }
void HTMLOptionElement_set_selected(Context& c, Element& self, bool value) {
  dom::setSelected(self, value);
  c.client().documentChanged();
}
std::string HTMLOptionElement_value(Context&, Element& self) { return dom::valueOf(self); }
void HTMLOptionElement_set_value(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("value"), value); }
std::string HTMLOptionElement_text(Context&, Element& self) {
  std::string out;
  for (const std::string& word : splitSpaces(self.textContent())) out += (out.empty() ? "" : " ") + word;
  return out;
}
void HTMLOptionElement_set_text(Context& c, Element& self, const std::string& value) { Node_set_textContent(c, self, value); }
int32_t HTMLOptionElement_index(Context&, Element& self) {
  const Element* list = dom::selectOf(self);
  if (!list) return 0;
  const auto options = dom::optionsOf(*list);
  return static_cast<int32_t>(std::find(options.begin(), options.end(), &self) - options.begin());
}

// ---- Others ----

Element* HTMLLabelElement_control(Context&, Element& self) { return dom::controlOfLabel(self); }
Element* HTMLLabelElement_form(Context&, Element& self) {
  const Element* control = dom::controlOfLabel(self);
  return control && dom::isListed(*control) ? dom::formOwner(*control) : nullptr;
}
std::string HTMLFieldSetElement_type(Context&, Element&) { return "fieldset"; }
Collection* HTMLFieldSetElement_elements(Context& c, Element& self) {
  return c.part(self, "elements", [&] { return elementsBelow(c, self, [](const Element& e) { return dom::isListed(e); }); });
}
Element* HTMLLegendElement_form(Context&, Element& self) {
  const Element* p = self.parentElement();
  return p && p->isHtml("fieldset") ? dom::formOwner(*p) : nullptr;
}
std::string HTMLOutputElement_type(Context&, Element&) { return "output"; }
std::string HTMLOutputElement_value(Context&, Element& self) { return self.textContent(); }
void HTMLOutputElement_set_value(Context& c, Element& self, const std::string& value) {
  if (!self.control().hasValue) {
    self.control().value = self.textContent();
    self.control().hasValue = true;
  }
  Node_set_textContent(c, self, value);
}
std::string HTMLOutputElement_defaultValue(Context&, Element& self) {
  return self.controlState() && self.controlState()->hasValue ? self.controlState()->value : self.textContent();
}
void HTMLOutputElement_set_defaultValue(Context& c, Element& self, const std::string& value) {
  if (self.controlState() && self.controlState()->hasValue) {
    self.control().value = value;
  } else {
    Node_set_textContent(c, self, value);
  }
}

}  // namespace twb::bindings
