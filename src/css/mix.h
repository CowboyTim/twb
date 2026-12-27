#pragma once

#include "css/properties.h"
#include "css/terms.h"
#include "css/style.h"

// What is between two values of a property, for animations.
// https://www.w3.org/TR/web-animations-1/#animating-properties

namespace twb::css {

// Those of animations and transitions themselves cannot be animated.
bool isAnimatable(Prop longhand);
// Whether a box with another value stays where it is, and all others as they are.
bool isPaintOnly(Prop p);
bool isSame(Prop longhand, const ComputedStyle& a, const ComputedStyle& b);

// Sets the property in `out`, which must not be one of the others. `at` is 0 for `from` and 1
// for `to`, and may be beyond them. Returns false if there is nothing in between, so that the
// value changes half-way.
bool mix(Prop longhand, const ComputedStyle& from, const ComputedStyle& to, double at, ComputedStyle& out);
// Whether the property has a colour that is not plain sRGB, which is mixed in oklab.
bool hasOklabColor(Prop longhand, const ComputedStyle& s);

enum class Composite : uint8_t { Replace, Add, Accumulate };
// `value` on top of `under`.
void combine(Prop longhand, const ComputedStyle& under, const ComputedStyle& value, Composite how, ComputedStyle& out);

// The same for the values of a type of registered custom properties, which are all computed.
// Nothing if there is nothing in between.
std::optional<Terms> mixValues(std::string_view grammar, const Terms& from, const Terms& to, double at, gfx::Color current);
std::optional<Terms> combineValues(std::string_view grammar, const Terms& under, const Terms& value, Composite how, gfx::Color current);

// A timing function. `isBefore`: the animation has yet to begin, or has ended backwards.
double ease(const Term& function, double at, bool isBefore = false);

}  // namespace twb::css
