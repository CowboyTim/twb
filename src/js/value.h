#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace twb::js {

class Cell;
class Object;
class String;
class Symbol;
class BigInt;
class VM;

// A JavaScript value in 64 bits. Doubles are stored as they are; everything else
// hides in the bit patterns of negative NaNs, which no operation produces.
class Value {
 public:
  constexpr Value() : bits_(kUndefined) {}
  constexpr Value(bool b) : bits_(b ? kTrue : kFalse) {}
  constexpr Value(int32_t i) : bits_(kInt << 48 | static_cast<uint32_t>(i)) {}
  Value(const Object* o) : bits_(kObject << 48 | reinterpret_cast<uintptr_t>(o)) {}
  Value(const String* s) : bits_(kString << 48 | reinterpret_cast<uintptr_t>(s)) {}
  Value(const Symbol* s) : bits_(kSymbol << 48 | reinterpret_cast<uintptr_t>(s)) {}
  Value(const BigInt* b) : bits_(kBigInt << 48 | reinterpret_cast<uintptr_t>(b)) {}
  Value(const void*) = delete;  // any other pointer, which would become a bool

  static constexpr Value null() { return fromBits(kNull); }
  // What holes in arrays and variables that are not initialised yet contain. No
  // script ever sees it.
  static constexpr Value empty() { return fromBits(kEmpty); }
  // For cells that are no values of the language, such as environments.
  static Value cell(const Cell* c) { return fromBits(kCell << 48 | reinterpret_cast<uintptr_t>(c)); }
  // Whole numbers become integers, so that they work as indices.
  static Value number(double d) {
    if (d >= -2147483648.0 && d <= 2147483647.0) {
      const auto i = static_cast<int32_t>(d);
      if (i == d && (i != 0 || !std::signbit(d))) return Value(i);
    }
    return fromDouble(d);
  }
  static Value number(uint32_t u) { return u <= 0x7FFFFFFF ? Value(static_cast<int32_t>(u)) : fromDouble(u); }
  static Value number(size_t n) { return number(static_cast<double>(n)); }
  static Value number(int64_t n) { return number(static_cast<double>(n)); }
  static Value fromDouble(double d) {
    return fromBits(d != d ? 0x7FF8000000000000ull : std::bit_cast<uint64_t>(d));
  }
  static Value nan() { return fromDouble(std::numeric_limits<double>::quiet_NaN()); }
  static constexpr Value fromBits(uint64_t bits) {
    Value v;
    v.bits_ = bits;
    return v;
  }

  constexpr uint64_t bits() const { return bits_; }
  constexpr bool isInt() const { return tag() == kInt; }
  constexpr bool isDouble() const { return tag() < kInt; }
  constexpr bool isNumber() const { return tag() <= kInt; }
  constexpr bool isUndefined() const { return bits_ == kUndefined; }
  constexpr bool isNull() const { return bits_ == kNull; }
  constexpr bool isNullish() const { return isUndefined() || isNull(); }
  constexpr bool isBool() const { return bits_ == kTrue || bits_ == kFalse; }
  constexpr bool isEmpty() const { return bits_ == kEmpty; }
  constexpr bool isObject() const { return tag() == kObject; }
  constexpr bool isString() const { return tag() == kString; }
  constexpr bool isSymbol() const { return tag() == kSymbol; }
  constexpr bool isBigInt() const { return tag() == kBigInt; }
  constexpr bool isCell() const { return tag() >= kObject; }
  constexpr bool isInternal() const { return tag() == kCell; }  // made by cell()

  constexpr int32_t asInt() const { return static_cast<int32_t>(bits_); }
  constexpr bool asBool() const { return bits_ == kTrue; }
  double asDouble() const { return std::bit_cast<double>(bits_); }
  double asNumber() const { return isInt() ? asInt() : asDouble(); }
  Cell* asCell() const { return reinterpret_cast<Cell*>(bits_ & kPointer); }
  Object* asObject() const { return reinterpret_cast<Object*>(bits_ & kPointer); }
  String* asString() const { return reinterpret_cast<String*>(bits_ & kPointer); }
  Symbol* asSymbol() const { return reinterpret_cast<Symbol*>(bits_ & kPointer); }
  BigInt* asBigInt() const { return reinterpret_cast<BigInt*>(bits_ & kPointer); }

  // The same bits; not one of the comparisons of the language.
  constexpr bool operator==(const Value& o) const = default;

 private:
  static constexpr uint64_t kInt = 0xFFF9, kSpecial = 0xFFFA, kObject = 0xFFFB, kString = 0xFFFC,
                            kSymbol = 0xFFFD, kBigInt = 0xFFFE, kCell = 0xFFFF;
  static constexpr uint64_t kUndefined = kSpecial << 48, kNull = kUndefined | 1, kFalse = kUndefined | 2,
                            kTrue = kUndefined | 3, kEmpty = kUndefined | 4;
  static constexpr uint64_t kPointer = 0xFFFFFFFFFFFFull;
  constexpr uint64_t tag() const { return bits_ >> 48; }

  uint64_t bits_;
};

}  // namespace twb::js
