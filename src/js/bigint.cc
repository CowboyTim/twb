#include "js/bigint.h"

#include <algorithm>
#include <bit>
#include <cmath>

#include "js/numbers.h"

namespace twb::js {
namespace {

using Digits = BigInt::Digits;

void normalise(Digits& d) {
  while (!d.empty() && d.back() == 0) d.pop_back();
}

int compareDigits(const Digits& a, const Digits& b) {
  if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
  for (size_t i = a.size(); i-- > 0;) {
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  }
  return 0;
}

Digits addDigits(const Digits& a, const Digits& b) {
  const Digits &l = a.size() >= b.size() ? a : b, &s = a.size() >= b.size() ? b : a;
  Digits out(l.size() + 1);
  uint64_t carry = 0;
  for (size_t i = 0; i < l.size(); ++i) {
    carry += uint64_t{l[i]} + (i < s.size() ? s[i] : 0);
    out[i] = static_cast<uint32_t>(carry);
    carry >>= 32;
  }
  out[l.size()] = static_cast<uint32_t>(carry);
  normalise(out);
  return out;
}

// a >= b
Digits subDigits(const Digits& a, const Digits& b) {
  Digits out(a.size());
  int64_t borrow = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    borrow += int64_t{a[i]} - (i < b.size() ? b[i] : 0);
    out[i] = static_cast<uint32_t>(borrow);
    borrow >>= 32;
  }
  normalise(out);
  return out;
}

Digits mulDigits(const Digits& a, const Digits& b) {
  Digits out(a.size() + b.size());
  for (size_t i = 0; i < a.size(); ++i) {
    uint64_t carry = 0;
    for (size_t j = 0; j < b.size(); ++j) {
      carry += uint64_t{a[i]} * b[j] + out[i + j];
      out[i + j] = static_cast<uint32_t>(carry);
      carry >>= 32;
    }
    out[i + b.size()] = static_cast<uint32_t>(carry);
  }
  normalise(out);
  return out;
}

// Divides in place and returns the remainder.
uint32_t divSmall(Digits& a, uint32_t b) {
  uint64_t rest = 0;
  for (size_t i = a.size(); i-- > 0;) {
    rest = rest << 32 | a[i];
    a[i] = static_cast<uint32_t>(rest / b);
    rest %= b;
  }
  normalise(a);
  return static_cast<uint32_t>(rest);
}

Digits shiftLeft(const Digits& a, size_t bits) {
  if (a.empty()) return {};
  const size_t words = bits / 32;
  const unsigned rest = bits % 32;
  Digits out(a.size() + words + 1);
  for (size_t i = 0; i < a.size(); ++i) {
    const uint64_t v = uint64_t{a[i]} << rest;
    out[i + words] |= static_cast<uint32_t>(v);
    out[i + words + 1] = static_cast<uint32_t>(v >> 32);
  }
  normalise(out);
  return out;
}

Digits shiftRight(const Digits& a, size_t bits) {
  const size_t words = bits / 32;
  const unsigned rest = bits % 32;
  if (words >= a.size()) return {};
  Digits out(a.size() - words);
  for (size_t i = 0; i < out.size(); ++i) {
    const uint64_t v = uint64_t{a[i + words]} | (i + words + 1 < a.size() ? uint64_t{a[i + words + 1]} << 32 : 0);
    out[i] = static_cast<uint32_t>(v >> rest);
  }
  normalise(out);
  return out;
}

// Knuth's algorithm D. Leaves the remainder in `a`.
Digits divDigits(Digits& a, const Digits& divisor) {
  if (compareDigits(a, divisor) < 0) return {};
  if (divisor.size() == 1) {
    Digits q = a;
    const uint32_t r = divSmall(q, divisor[0]);
    a = r ? Digits{r} : Digits{};
    return q;
  }
  const auto shift = static_cast<unsigned>(std::countl_zero(divisor.back()));
  const Digits b = shiftLeft(divisor, shift);
  Digits u = shiftLeft(a, shift);
  const size_t n = b.size();
  u.resize(std::max(u.size(), a.size()) + 1);
  const size_t m = u.size() - n;
  Digits q(m);
  for (size_t j = m; j-- > 0;) {
    const uint64_t top = uint64_t{u[j + n]} << 32 | u[j + n - 1];
    uint64_t guess = top / b[n - 1], rest = top % b[n - 1];
    while (guess >> 32 || guess * b[n - 2] > (rest << 32 | u[j + n - 2])) {
      --guess;
      rest += b[n - 1];
      if (rest >> 32) break;
    }
    int64_t borrow = 0;
    uint64_t carry = 0;
    for (size_t i = 0; i < n; ++i) {
      carry += guess * b[i];
      borrow += int64_t{u[i + j]} - static_cast<int64_t>(carry & 0xFFFFFFFF);
      u[i + j] = static_cast<uint32_t>(borrow);
      borrow >>= 32;
      carry >>= 32;
    }
    borrow += int64_t{u[j + n]} - static_cast<int64_t>(carry);
    u[j + n] = static_cast<uint32_t>(borrow);
    if (borrow < 0) {
      --guess;
      uint64_t c = 0;
      for (size_t i = 0; i < n; ++i) {
        c += uint64_t{u[i + j]} + b[i];
        u[i + j] = static_cast<uint32_t>(c);
        c >>= 32;
      }
      u[j + n] += static_cast<uint32_t>(c);
    }
    q[j] = static_cast<uint32_t>(guess);
  }
  normalise(q);
  normalise(u);
  a = shiftRight(u, shift);
  return q;
}

// Two's complement with this many digits.
Digits toTwos(const Digits& d, bool negative, size_t size) {
  Digits out = d;
  out.resize(size);
  if (!negative) return out;
  uint64_t carry = 1;
  for (auto& w : out) {
    carry += static_cast<uint32_t>(~w);
    w = static_cast<uint32_t>(carry);
    carry >>= 32;
  }
  return out;
}

}  // namespace

BigInt::BigInt(Digits digits, bool negative)
    : Cell(CellKind::BigInt), digits_(std::move(digits)), isNegative_(negative && !digits_.empty()) {
  Heap::addExternal(static_cast<std::ptrdiff_t>(digits_.capacity() * 4));
}
BigInt::~BigInt() { Heap::addExternal(-static_cast<std::ptrdiff_t>(digits_.capacity() * 4)); }

BigInt* BigInt::from(VM& vm, Digits digits, bool negative) {
  normalise(digits);
  if (digits.size() > kMaxDigits) return vm.throwRangeError("BigInt is too large");
  return vm.heap().make<BigInt>(std::move(digits), negative);
}

BigInt* BigInt::fromUint64(VM& vm, uint64_t n) {
  return from(vm, {static_cast<uint32_t>(n), static_cast<uint32_t>(n >> 32)}, false);
}

BigInt* BigInt::fromInt64(VM& vm, int64_t n) {
  const uint64_t u = n < 0 ? 0 - static_cast<uint64_t>(n) : static_cast<uint64_t>(n);
  return from(vm, {static_cast<uint32_t>(u), static_cast<uint32_t>(u >> 32)}, n < 0);
}

BigInt* BigInt::fromDouble(VM& vm, double d) {
  int exponent = 0;
  const double m = std::frexp(std::fabs(d), &exponent);
  if (d == 0) return from(vm, {}, false);
  const auto bits = static_cast<uint64_t>(std::ldexp(m, 53));
  Digits digits{static_cast<uint32_t>(bits), static_cast<uint32_t>(bits >> 32)};
  digits = exponent >= 53 ? shiftLeft(digits, static_cast<size_t>(exponent - 53))
                          : shiftRight(digits, static_cast<size_t>(53 - exponent));
  return from(vm, std::move(digits), d < 0);
}

BigInt* BigInt::fromDigits(VM& vm, Chars s, int radix, bool negative) {
  Digits digits;
  uint32_t i = 0;
  while (i < s.size) {
    // As many at once as fit.
    uint32_t factor = 1, chunk = 0;
    while (i < s.size && factor < 0xFFFFFFFF / 36) {
      chunk = chunk * static_cast<uint32_t>(radix) + static_cast<uint32_t>(digitValue(s[i++]));
      factor *= static_cast<uint32_t>(radix);
    }
    uint64_t carry = chunk;
    for (auto& d : digits) {
      carry += uint64_t{d} * factor;
      d = static_cast<uint32_t>(carry);
      carry >>= 32;
    }
    if (carry) digits.push_back(static_cast<uint32_t>(carry));
    if (digits.size() > kMaxDigits) break;
  }
  return from(vm, std::move(digits), negative);
}

BigInt* BigInt::fromString(VM& vm, Chars s) {
  s = trim(s);
  int radix = 10;
  bool negative = false;
  if (s.size > 1 && (s[0] == '-' || s[0] == '+')) {
    negative = s[0] == '-';
    s = s.sub(1);
  } else if (s.size > 2 && s[0] == '0') {
    radix = (s[1] | 32) == 'x' ? 16 : (s[1] | 32) == 'o' ? 8 : (s[1] | 32) == 'b' ? 2 : 10;
    if (radix != 10) s = s.sub(2);
  }
  for (uint32_t i = 0; i < s.size; ++i) {
    if (digitValue(s[i]) >= radix) return nullptr;
  }
  return fromDigits(vm, s, radix, negative);
}

double BigInt::toDouble() const {
  if (isZero()) return 0;
  // Bits below the 64 highest only matter as "something".
  const size_t bits = digits_.size() * 32 - static_cast<size_t>(std::countl_zero(digits_.back()));
  if (bits > 1024) return isNegative_ ? -HUGE_VAL : HUGE_VAL;
  uint64_t top = 0;
  int exponent = 0;
  if (bits <= 64) {
    top = digits_[0] | (digits_.size() > 1 ? uint64_t{digits_[1]} << 32 : 0);
  } else {
    exponent = static_cast<int>(bits - 64);
    const Digits high = shiftRight(digits_, bits - 64);
    top = high[0] | uint64_t{high[1]} << 32;
    if (shiftLeft(high, bits - 64) != digits_) top |= 1;
  }
  const double d = std::ldexp(static_cast<double>(top), exponent);
  return isNegative_ ? -d : d;
}

uint64_t BigInt::toUint64() const {
  uint64_t v = 0;
  if (!digits_.empty()) v = digits_[0];
  if (digits_.size() > 1) v |= uint64_t{digits_[1]} << 32;
  return isNegative_ ? 0 - v : v;
}

std::string BigInt::toString(int radix) const {
  if (isZero()) return "0";
  constexpr char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  std::string out;
  Digits d = digits_;
  uint32_t factor = static_cast<uint32_t>(radix);
  int count = 1;
  while (uint64_t{factor} * static_cast<uint32_t>(radix) < 0xFFFFFFFF) {
    factor *= static_cast<uint32_t>(radix);
    ++count;
  }
  while (!d.empty()) {
    uint32_t chunk = divSmall(d, factor);
    for (int i = 0; i < count && (chunk || !d.empty()); ++i) {
      out += kDigits[chunk % static_cast<uint32_t>(radix)];
      chunk /= static_cast<uint32_t>(radix);
    }
  }
  if (isNegative_) out += '-';
  std::reverse(out.begin(), out.end());
  return out;
}

bool BigInt::equals(const BigInt* a, const BigInt* b) {
  return a->isNegative_ == b->isNegative_ && a->digits_ == b->digits_;
}

int BigInt::compare(const BigInt* a, const BigInt* b) {
  if (a->isNegative_ != b->isNegative_) return a->isNegative_ ? -1 : 1;
  const int c = compareDigits(a->digits_, b->digits_);
  return a->isNegative_ ? -c : c;
}

Order BigInt::compare(const BigInt* a, double b) {
  if (b != b) return Order::Undefined;
  if (std::isinf(b)) return b > 0 ? Order::Less : Order::Greater;
  const double whole = std::trunc(b);
  int exponent = 0;
  const double m = std::frexp(std::fabs(whole), &exponent);
  Digits digits;
  if (whole != 0) {
    const auto bits = static_cast<uint64_t>(std::ldexp(m, 53));
    digits = {static_cast<uint32_t>(bits), static_cast<uint32_t>(bits >> 32)};
    digits = exponent >= 53 ? shiftLeft(digits, static_cast<size_t>(exponent - 53))
                            : shiftRight(digits, static_cast<size_t>(53 - exponent));
  }
  const bool negative = whole < 0;
  int c = 0;
  if (a->isNegative_ != negative) {
    c = a->isNegative_ ? -1 : a->isZero() && digits.empty() ? 0 : 1;
  } else {
    c = compareDigits(a->digits_, digits);
    if (negative) c = -c;
  }
  if (c == 0 && whole != b) c = b > whole ? -1 : 1;
  return c < 0 ? Order::Less : c > 0 ? Order::Greater : Order::Equal;
}

BigInt* BigInt::negate(VM& vm, const BigInt* a) { return from(vm, a->digits_, !a->isNegative_); }

BigInt* BigInt::binary(VM& vm, BinaryOp op, const BigInt* a, const BigInt* b) {
  const auto sum = [&](bool negativeB) {
    if (a->isNegative_ == negativeB) return from(vm, addDigits(a->digits_, b->digits_), negativeB);
    if (compareDigits(a->digits_, b->digits_) >= 0) return from(vm, subDigits(a->digits_, b->digits_), a->isNegative_);
    return from(vm, subDigits(b->digits_, a->digits_), negativeB);
  };
  const auto shift = [&](bool left) -> BigInt* {
    if (a->isZero() || b->isZero()) return from(vm, a->digits_, a->isNegative_);
    const bool isHuge = b->digits_.size() > 1;
    if (left) {
      if (isHuge || b->digits_[0] / 32 > kMaxDigits) return vm.throwRangeError("BigInt is too large");
      return from(vm, shiftLeft(a->digits_, b->digits_[0]), a->isNegative_);
    }
    Digits out = isHuge ? Digits{} : shiftRight(a->digits_, b->digits_[0]);
    // Towards minus infinity.
    if (a->isNegative_ && (isHuge || shiftLeft(out, b->digits_[0]) != a->digits_)) out = addDigits(out, {1});
    return from(vm, std::move(out), a->isNegative_);
  };
  switch (op) {
    case BinaryOp::Add: return sum(b->isNegative_);
    case BinaryOp::Sub: return sum(!b->isNegative_);
    case BinaryOp::Mul:
      if (a->digits_.size() + b->digits_.size() > kMaxDigits + 1) return vm.throwRangeError("BigInt is too large");
      return from(vm, mulDigits(a->digits_, b->digits_), a->isNegative_ != b->isNegative_);
    case BinaryOp::Div:
    case BinaryOp::Mod: {
      if (b->isZero()) return vm.throwRangeError("division by zero");
      Digits rest = a->digits_;
      Digits q = divDigits(rest, b->digits_);
      return op == BinaryOp::Div ? from(vm, std::move(q), a->isNegative_ != b->isNegative_)
                                 : from(vm, std::move(rest), a->isNegative_);
    }
    case BinaryOp::Exp: {
      if (b->isNegative_) return vm.throwRangeError("exponent must not be negative");
      if (b->isZero()) return fromInt64(vm, 1);
      if (a->isZero()) return from(vm, {}, false);
      const bool negative = a->isNegative_ && (b->digits_[0] & 1);
      if (a->digits_ == Digits{1}) return from(vm, {1}, negative);
      if (b->digits_.size() > 1 || b->digits_[0] / 32 > kMaxDigits) return vm.throwRangeError("BigInt is too large");
      Digits result{1}, base = a->digits_;
      for (uint32_t e = b->digits_[0];;) {
        if (e & 1) result = mulDigits(result, base);
        e >>= 1;
        if (e == 0) break;
        base = mulDigits(base, base);
        if (base.size() > kMaxDigits + 1) return vm.throwRangeError("BigInt is too large");
      }
      return from(vm, std::move(result), negative);
    }
    case BinaryOp::Shl: return shift(!b->isNegative_);
    case BinaryOp::Shr: return shift(b->isNegative_);
    case BinaryOp::UShr: return vm.throwTypeError("BigInts have no unsigned right shift");
    case BinaryOp::BitAnd:
    case BinaryOp::BitOr:
    case BinaryOp::BitXor: {
      const size_t n = std::max(a->digits_.size(), b->digits_.size()) + 1;
      Digits x = toTwos(a->digits_, a->isNegative_, n);
      const Digits y = toTwos(b->digits_, b->isNegative_, n);
      for (size_t i = 0; i < n; ++i) {
        x[i] = op == BinaryOp::BitAnd ? x[i] & y[i] : op == BinaryOp::BitOr ? x[i] | y[i] : x[i] ^ y[i];
      }
      const bool negative = x.back() >> 31;
      return from(vm, toTwos(x, negative, n), negative);
    }
  }
  return nullptr;
}

BigInt* BigInt::asN(VM& vm, double bits, const BigInt* a, bool isSigned) {
  if (bits == 0) return from(vm, {}, false);
  const double size = static_cast<double>(a->digits_.size()) * 32;
  if (bits > size + 1 && (!a->isNegative_ || isSigned)) return from(vm, a->digits_, a->isNegative_);
  if (bits > static_cast<double>(kMaxDigits) * 32) return vm.throwRangeError("BigInt is too large");
  const auto n = static_cast<size_t>(bits);
  const size_t words = (n + 31) / 32;
  Digits d = toTwos(a->digits_, a->isNegative_, std::max(words, a->digits_.size() + 1));
  d.resize(words);
  if (n % 32) d.back() &= (1u << n % 32) - 1;
  const bool negative = isSigned && (d[(n - 1) / 32] >> (n - 1) % 32 & 1);
  if (!negative) return from(vm, std::move(d), false);
  if (n % 32) d.back() |= ~((1u << n % 32) - 1);
  return from(vm, toTwos(d, true, words), true);
}

namespace {
Value orNothing(const BigInt* b) { return b ? Value(b) : Value(); }
}  // namespace

Value negateBigInt(VM& vm, Value v) { return orNothing(BigInt::negate(vm, v.asBigInt())); }
Value addToBigInt(VM& vm, Value v, int32_t n) {
  return orNothing(BigInt::binary(vm, BinaryOp::Add, v.asBigInt(), BigInt::fromInt64(vm, n)));
}
// ~x is -x - 1.
Value notBigInt(VM& vm, Value v) {
  TRY(v, negateBigInt(vm, v));
  return addToBigInt(vm, v, -1);
}

BigInt* toBigInt(VM& vm, Value v) {
  TRY(v, toPrimitive(vm, v, Hint::Number));
  if (v.isBigInt()) return v.asBigInt();
  if (v.isBool()) return BigInt::fromInt64(vm, v.asBool());
  if (v.isString()) {
    TRY(BigInt* b, BigInt::fromString(vm, v.asString()->chars()));
    if (!b) return vm.throwSyntaxError("cannot convert the string to a BigInt");
    return b;
  }
  return vm.throwTypeError("cannot convert " + describe(v) + " to a BigInt");
}

}  // namespace twb::js
