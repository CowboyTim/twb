#pragma once

#include <string>

#include "js/string.h"

// Numbers from and to text.
namespace twb::js {

// White space and line ends, as trim() sees them.
bool isSpace(char16_t c);
Chars trim(Chars s, bool start = true, bool end = true);

// As Number(): the whole text has to be a number, or this is NaN.
double stringToNumber(Chars s);
// As parseFloat().
double parseFloatPrefix(Chars s);
// Digits only, of any base up to 36. Exact for powers of two and for 10.
double digitsToNumber(Chars digits, int radix);
int digitValue(char16_t c);  // 36 if it is none

std::string numberToString(double d);
std::string numberToRadixString(double d, int radix);
std::string toFixed(double d, int digits);
// `digits` < 0: as many as needed.
std::string toExponential(double d, int digits);
std::string toPrecision(double d, int precision);

}  // namespace twb::js
