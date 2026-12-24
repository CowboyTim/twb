#pragma once

#include <string>
#include <vector>

#include "js/heap.h"
#include "js/operations.h"
#include "js/string.h"

namespace twb::js {

// A whole number of any size: a sign and digits of 32 bits, the lowest first,
// without zeros at the end.
class BigInt final : public Cell {
 public:
  using Digits = std::vector<uint32_t>;
  // Larger results throw. Generous, but with an end to how long operations take.
  static constexpr size_t kMaxDigits = size_t{1} << 15;

  BigInt(Digits digits, bool negative);
  ~BigInt() override;

  bool isNegative() const { return isNegative_; }
  bool isZero() const { return digits_.empty(); }
  const Digits& digits() const { return digits_; }

  static BigInt* from(VM& vm, Digits digits, bool negative);  // throws if too large
  static BigInt* fromInt64(VM& vm, int64_t n);
  static BigInt* fromUint64(VM& vm, uint64_t n);
  static BigInt* fromDouble(VM& vm, double d);  // must be a whole number
  // Digits of one base, after any prefix.
  static BigInt* fromDigits(VM& vm, Chars s, int radix, bool negative = false);
  // Null if the text is no number.
  static BigInt* fromString(VM& vm, Chars s);

  double toDouble() const;
  uint64_t toUint64() const;  // the lowest 64 bits, in two's complement
  std::string toString(int radix = 10) const;

  static bool equals(const BigInt* a, const BigInt* b);
  static int compare(const BigInt* a, const BigInt* b);
  static Order compare(const BigInt* a, double b);

  static BigInt* negate(VM& vm, const BigInt* a);
  static BigInt* binary(VM& vm, BinaryOp op, const BigInt* a, const BigInt* b);
  static BigInt* asN(VM& vm, double bits, const BigInt* a, bool isSigned);

 private:
  const Digits digits_;
  const bool isNegative_;
};

BigInt* toBigInt(VM& vm, Value v);

// For the interpreter: v has to be a BigInt.
Value negateBigInt(VM& vm, Value v);
Value notBigInt(VM& vm, Value v);
Value addToBigInt(VM& vm, Value v, int32_t n);

}  // namespace twb::js
