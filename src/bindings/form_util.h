#pragma once

#include <string>

#include "bindings/objects.h"
#include "dom/forms.h"

namespace twb::bindings {

dom::PatternMatcher patternMatcher(Context& c);
// Sends an `invalid` event if the control is not as it should be.
bool checkValidity(Context& c, dom::Element& e);
// As if the user had pressed the button: checks and asks first.
void requestSubmit(Context& c, dom::Element& form, dom::Element* submitter);
// Unless a listener objects.
void resetForm(Context& c, dom::Element& form);
// The value of a number `n` steps further.
std::string stepped(const dom::Element& e, int32_t n);

}  // namespace twb::bindings
