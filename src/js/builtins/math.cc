#include <sys/random.h>

#include <bit>
#include <array>
#include <cmath>
#include <random>

#include "js/builtins/builtins.h"

namespace twb::js {
namespace {

template <double (*F)(double)>
Value unary(VM& vm, Args& args) {
  TRY(const double x, toNumber(vm, args[0]));
  return Value::number(F(x));
}

double roundUp(double x) {
  if (!std::isfinite(x) || std::abs(x) >= 4503599627370496.0) return x;
  const double floor = std::floor(x);
  const double r = x - floor >= 0.5 ? floor + 1 : floor;
  return std::copysign(r, x);
}
double sign(double x) { return x > 0 ? 1 : x < 0 ? -1 : x; }

template <bool IsMax>
Value extreme(VM& vm, Args& args) {
  double out = IsMax ? -INFINITY : INFINITY;
  bool isNan = false;
  for (uint32_t i = 0; i < args.count; ++i) {
    TRY(const double x, toNumber(vm, args[i]));
    isNan |= x != x;
    if (IsMax ? x > out || (x == 0 && out == 0 && !std::signbit(x)) : x < out || (x == 0 && out == 0 && std::signbit(x))) out = x;
  }
  return isNan ? Value::nan() : Value::number(out);
}

// Adds without losing anything, in the way of Python's fsum(): partial sums that
// do not overlap.
// A sum without rounding: a whole number of 2^-1074, in digits of 32 bits that
// carry over only now and then.
class ExactSum {
 public:
  void add(double d) {
    int exponent = 0;
    const auto mantissa = static_cast<int64_t>(std::ldexp(std::frexp(std::abs(d), &exponent), 53));
    // The lowest bit of the smallest numbers is below that of the sum, and zero.
    int shift = exponent - 53 + 1074;
    uint64_t m = static_cast<uint64_t>(mantissa);
    if (shift < 0) {
      m >>= -shift;
      shift = 0;
    }
    const uint64_t low = (m & 0xFFFFFFFF) << (shift % 32), high = (m >> 32) << (shift % 32);
    const uint64_t parts[] = {low & 0xFFFFFFFF, (low >> 32) + (high & 0xFFFFFFFF), high >> 32};
    const auto at = static_cast<size_t>(shift / 32);
    for (size_t i = 0; i < 3; ++i) {
      const auto digit = static_cast<int64_t>(parts[i]);
      digits_[at + i] += d < 0 ? -digit : digit;
    }
    if (++pending_ == 1u << 29) carry();
  }

  double result() {
    carry();
    const bool isNegative = digits_.back() < 0;
    if (isNegative) {
      for (int64_t& d : digits_) d = -d;
      carry();
    }
    size_t top = digits_.size();
    while (top > 0 && digits_[top - 1] == 0) --top;
    if (top == 0) return 0;
    const auto bit = [&](int i) { return i >= 0 && (digits_[static_cast<size_t>(i / 32)] >> (i % 32) & 1); };
    int highest = static_cast<int>(top) * 32 - 1;
    while (!bit(highest)) --highest;
    // The 53 bits that fit, and what the rest makes of the last one.
    const int lowest = std::max(highest - 52, 0);
    uint64_t m = 0;
    for (int i = highest; i >= lowest; --i) m = m << 1 | bit(i);
    if (bit(lowest - 1)) {
      bool isMore = false;
      for (int i = lowest - 2; i >= 0 && !isMore; --i) isMore = bit(i);
      if (isMore || (m & 1)) ++m;
    }
    const double d = std::ldexp(static_cast<double>(m), lowest - 1074);
    return isNegative ? -d : d;
  }

 private:
  void carry() {
    for (size_t i = 0; i + 1 < digits_.size(); ++i) {
      const int64_t over = digits_[i] >> 32;
      digits_[i] -= over * (int64_t{1} << 32);
      digits_[i + 1] += over;
    }
    pending_ = 0;
  }

  // 2098 bits for one number, and room for the sum of 2^53 of them.
  std::array<int64_t, 69> digits_{};
  uint32_t pending_ = 0;
};

Value sumPrecise(VM& vm, Args& args) {
  if (args[0].isNullish()) return vm.throwTypeError(describe(args[0]) + " is not iterable");
  ExactSum sum;
  bool onlyMinusZero = true, isNan = false, hasPlus = false, hasMinus = false;
  double count = 0;
  TRY_VOID(iterate(vm, args[0], [&](Value v) -> bool {
    if (!v.isNumber()) return vm.throwTypeError(describe(v) + " is not a number");
    if (++count > 9007199254740991.0) return vm.throwRangeError("too many numbers");
    const double x = v.asNumber();
    if (x != x) isNan = true;
    if (std::isinf(x)) (x > 0 ? hasPlus : hasMinus) = true;
    if (x != 0 || !std::signbit(x)) onlyMinusZero = false;
    if (std::isfinite(x) && x != 0) sum.add(x);
    return true;
  }));
  if (isNan || (hasPlus && hasMinus)) return Value::nan();
  if (hasPlus) return Value::number(INFINITY);
  if (hasMinus) return Value::number(-INFINITY);
  return Value::number(onlyMinusZero ? -0.0 : sum.result());
}

}  // namespace

double toHalf(double d) {
  // To 11 bits, half to even. Below 2^-14 the steps stay the same.
  if (!std::isfinite(d) || d == 0) return d;
  const int exponent = std::max(std::ilogb(d), -14);
  const double step = std::ldexp(1.0, exponent - 10);
  const double r = std::nearbyint(d / step) * step;
  return std::abs(r) >= 65536 ? std::copysign(INFINITY, d) : std::copysign(r, d);
}

void setupMath(VM& v) {
  Object* m = v.object();
  v.realm()->global->setDirect(v, v.key("Math"), m, kHidden);
  for (const auto& [name, value] : std::initializer_list<std::pair<const char*, double>>{
           {"E", M_E}, {"LN10", M_LN10}, {"LN2", M_LN2}, {"LOG10E", M_LOG10E}, {"LOG2E", M_LOG2E}, {"PI", M_PI},
           {"SQRT1_2", M_SQRT1_2}, {"SQRT2", M_SQRT2}}) {
    m->setDirect(v, v.key(name), Value::number(value), kNone);
  }
  defineFunctions(v, m, {
      {"abs", unary<std::fabs>, 1},
      {"acos", unary<std::acos>, 1},
      {"acosh", unary<std::acosh>, 1},
      {"asin", unary<std::asin>, 1},
      {"asinh", unary<std::asinh>, 1},
      {"atan", unary<std::atan>, 1},
      {"atan2", [](VM& vm, Args& args) -> Value {
         TRY(const double y, toNumber(vm, args[0]));
         TRY(const double x, toNumber(vm, args[1]));
         return Value::number(std::atan2(y, x));
       }, 2},
      {"atanh", unary<std::atanh>, 1},
      {"cbrt", unary<std::cbrt>, 1},
      {"ceil", unary<std::ceil>, 1},
      {"clz32", [](VM& vm, Args& args) -> Value {
         TRY(const uint32_t x, toUint32(vm, args[0]));
         return std::countl_zero(x);
       }, 1},
      {"cos", unary<std::cos>, 1},
      {"cosh", unary<std::cosh>, 1},
      {"exp", unary<std::exp>, 1},
      {"expm1", unary<std::expm1>, 1},
      {"f16round", unary<toHalf>, 1},
      {"floor", unary<std::floor>, 1},
      {"fround", unary<[](double x) -> double { return static_cast<float>(x); }>, 1},
      {"hypot", [](VM& vm, Args& args) -> Value {
         std::vector<double> xs;
         double largest = 0;
         bool isInfinite = false, isNan = false;
         for (uint32_t i = 0; i < args.count; ++i) {
           TRY(const double x, toNumber(vm, args[i]));
           isInfinite |= std::isinf(x);
           isNan |= x != x;
           largest = std::max(largest, std::abs(x));
           xs.push_back(x);
         }
         if (isInfinite) return Value::number(INFINITY);
         if (isNan) return Value::nan();
         if (largest == 0) return 0;
         // Scaled, so that squares do not overflow, and with what rounding loses.
         double sum = 0, lost = 0;
         for (const double x : xs) {
           const double y = x / largest * (x / largest) - lost, t = sum + y;
           lost = (t - sum) - y;
           sum = t;
         }
         return Value::number(std::sqrt(sum) * largest);
       }, 2},
      {"imul", [](VM& vm, Args& args) -> Value {
         TRY(const uint32_t a, toUint32(vm, args[0]));
         TRY(const uint32_t b, toUint32(vm, args[1]));
         return static_cast<int32_t>(a * b);
       }, 2},
      {"log", unary<std::log>, 1},
      {"log10", unary<std::log10>, 1},
      {"log1p", unary<std::log1p>, 1},
      {"log2", unary<std::log2>, 1},
      {"max", extreme<true>, 2},
      {"min", extreme<false>, 2},
      {"pow", [](VM& vm, Args& args) -> Value {
         TRY(const double x, toNumber(vm, args[0]));
         TRY(const double y, toNumber(vm, args[1]));
         return Value::number(power(x, y));
       }, 2},
      {"random", [](VM&, Args&) -> Value {
         thread_local std::mt19937_64 generator([] {
           uint64_t seed = 0;
           if (getrandom(&seed, sizeof(seed), 0) != sizeof(seed)) seed = std::random_device{}();
           return seed;
         }());
         return Value::fromDouble(static_cast<double>(generator() >> 11) * 0x1p-53);
       }, 0},
      {"round", unary<roundUp>, 1},
      {"sign", unary<sign>, 1},
      {"sin", unary<std::sin>, 1},
      {"sinh", unary<std::sinh>, 1},
      {"sqrt", unary<std::sqrt>, 1},
      {"sumPrecise", sumPrecise, 1},
      {"tan", unary<std::tan>, 1},
      {"tanh", unary<std::tanh>, 1},
      {"trunc", unary<std::trunc>, 1},
  });
  defineTag(v, m, "Math");
}

}  // namespace twb::js
