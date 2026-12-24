#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dom/dom.h"

// What form controls contain, and what a form sends. Works the same with and
// without scripts.

namespace twb::dom {

enum class InputType : uint8_t {
  Text, Search, Tel, Url, Email, Password, Number, Date, Month, Week, Time, DateTimeLocal,
  Range, Color, Checkbox, Radio, File, Hidden, Submit, Image, Reset, Button
};
InputType inputType(const Element& input);  // Text if unknown
std::string_view nameOf(InputType type);
bool isInput(const Element& e, InputType type);

// <textarea>, or an <input> that shows its value as text that can be edited.
bool isTextControl(const Element& e);
bool isCheckable(const Element& e);  // a checkbox or radio button
bool isSubmitButton(const Element& e);
// A button of any kind, also as an <input>.
bool isButton(const Element& e);
// Controls that a form lists as its elements.
bool isListed(const Element& e);
bool isDisabled(const Element& e);
// A text control that the user may change.
bool isEditable(const Element& e);

// The form of a control, or null.
Element* formOwner(const Element& control);
// In document order, also those outside of it that name it. Without image buttons.
std::vector<Element*> controlsOf(const Element& form);
Element* defaultButton(const Element& form);

// ---- Values ----

// The value of an <input>, <textarea>, <select>, <option> or <button>.
std::string valueOf(const Element& e);
// Without what a user could not have typed, such as line breaks in <input>.
void setValue(Element& e, std::string value);
std::string sanitized(const Element& input, std::string value);
// What a text control shows and the user edits. The value, unless they have
// typed something that is none.
std::string textOf(const Element& e);
void setTypedText(Element& e, std::string text);
size_t utf16Length(std::string_view utf8);
std::optional<size_t> lengthAttribute(const Element& e, std::string_view name);

bool isChecked(const Element& e);  // for <option>: selected
// Also unchecks the other radio buttons of the group.
void setChecked(Element& e, bool checked);
std::vector<Element*> radioGroup(const Element& radio);  // with itself

bool isDropDown(const Element& select);  // rather than a list of several lines
std::vector<Element*> optionsOf(const Element& select);
Element* selectOf(const Element& option);
bool isSelected(const Element& option);  // as shown, so by default the first one
int selectedIndex(const Element& select);
void select(Element& select, int index);  // -1: none
void setSelected(Element& option, bool selected);
std::string labelOf(const Element& option);

void resetControl(Element& e);

// The control that a <label> is for, or null.
Element* controlOfLabel(const Element& label);

// Between 0 and 1, where the value of <input type=range> is.
double rangePosition(const Element& range);
// The nearest value to such a place that the steps allow.
void setRangePosition(Element& range, double position);

// ---- Checking ----

struct Validity {
  bool valueMissing = false, typeMismatch = false, patternMismatch = false, tooLong = false, tooShort = false,
       rangeUnderflow = false, rangeOverflow = false, stepMismatch = false, badInput = false, customError = false;
  bool isValid() const {
    return !(valueMissing || typeMismatch || patternMismatch || tooLong || tooShort || rangeUnderflow ||
             rangeOverflow || stepMismatch || badInput || customError);
  }
  std::string message;  // for the user; empty if valid
};
// Whether a whole text matches a `pattern` attribute. An invalid pattern matches
// everything.
using PatternMatcher = std::function<bool(const std::string& pattern, const std::string& text)>;
bool willValidate(const Element& e);
// What the text says to an <input> of its type: a time in milliseconds, from the
// start of 1970 or of the day; or a number, which for months counts them.
std::optional<double> timeOf(const Element& e, const std::string& text);
std::optional<double> numberOf(const Element& e, const std::string& text);
Validity validityOf(const Element& e, const PatternMatcher& matches);

// ---- Sending ----

struct FormEntry {
  std::string name, value;
  bool isFile = false;
  std::string fileName, fileType;
};
// `submitter` is the button that was used, or null. The coordinates are those of
// a click on an image button.
std::vector<FormEntry> entriesOf(const Element& form, const Element* submitter, int x = 0, int y = 0);

std::string urlEncoded(const std::vector<FormEntry>& entries);
std::string multipart(const std::vector<FormEntry>& entries, const std::string& boundary);
std::string plainText(const std::vector<FormEntry>& entries);

struct Submission {
  std::string url;     // not resolved yet, without the entries of a GET
  bool isPost = false;
  bool isDialog = false;
  std::string query;        // for a GET
  std::string body;         // for a POST
  std::string contentType;  // likewise
  std::string target;
};
Submission submissionOf(const Element& form, const Element* submitter, std::vector<FormEntry> entries,
                        const std::string& boundary);

// A finite number as HTML writes it, or nothing.
std::optional<double> parseNumber(std::string_view s);

}  // namespace twb::dom
