#include <cmath>

#include "js/builtins/builtins.h"
#include "js/numbers.h"

namespace twb::js {
namespace {

constexpr char kLetters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

bool isOneOf(char16_t c, std::string_view set) { return c < 128 && c != 0 && set.find(static_cast<char>(c)) != std::string_view::npos; }

void percent(StringBuilder& b, uint32_t byte) {
  constexpr char kHex[] = "0123456789ABCDEF";
  b.add(u'%');
  b.add(static_cast<char16_t>(kHex[byte >> 4]));
  b.add(static_cast<char16_t>(kHex[byte & 15]));
}

Value encode(VM& vm, Value v, std::string_view alsoPlain) {
  TRY(const String* s, toString(vm, v));
  const Chars c = s->chars();
  StringBuilder b;
  for (size_t i = 0; i < c.size;) {
    if (isOneOf(c[i], kLetters) || isOneOf(c[i], alsoPlain)) {
      b.add(c[i++]);
      continue;
    }
    const char32_t code = c.codePointAt(i);
    if (code >= 0xD800 && code < 0xE000) return vm.throwError(ErrorType::URIError, "the text has half a character");
    if (code < 0x80) {
      percent(b, code);
    } else {
      const int more = code < 0x800 ? 1 : code < 0x10000 ? 2 : 3;
      constexpr uint32_t kFirst[] = {0, 0xC0, 0xE0, 0xF0};
      percent(b, kFirst[more] | code >> (6 * more));
      for (int k = more - 1; k >= 0; --k) percent(b, 0x80 | (code >> (6 * k) & 0x3F));
    }
  }
  return b.finish(vm);
}

Value decode(VM& vm, Value v, std::string_view kept) {
  TRY(const String* s, toString(vm, v));
  const Chars c = s->chars();
  StringBuilder b;
  const auto fail = [&]() -> Value { return vm.throwError(ErrorType::URIError, "invalid escape sequence"); };
  const auto byteAt = [&](size_t i) -> int {
    if (i + 2 >= c.size || c[i] != '%') return -1;
    const int high = digitValue(c[i + 1]), low = digitValue(c[i + 2]);
    return high > 15 || low > 15 ? -1 : high * 16 + low;
  };
  for (size_t i = 0; i < c.size;) {
    if (c[i] != '%') {
      b.add(c[i++]);
      continue;
    }
    const size_t from = i;
    const int first = byteAt(i);
    if (first < 0) return fail();
    i += 3;
    if (first < 0x80) {
      if (isOneOf(static_cast<char16_t>(first), kept)) {
        b.add(c.sub(from, 3));
      } else {
        b.add(static_cast<char16_t>(first));
      }
      continue;
    }
    const int more = first >= 0xF0 && first < 0xF8 ? 3 : first >= 0xE0 && first < 0xF0 ? 2 : first >= 0xC0 && first < 0xE0 ? 1 : 0;
    if (more == 0) return fail();
    char32_t code = static_cast<char32_t>(first) & (0x3Fu >> more);
    for (int k = 0; k < more; ++k, i += 3) {
      const int next = byteAt(i);
      if (next < 0 || (next & 0xC0) != 0x80) return fail();
      code = code << 6 | (static_cast<uint32_t>(next) & 0x3F);
    }
    constexpr char32_t kLeast[] = {0, 0x80, 0x800, 0x10000};
    if (code < kLeast[more] || code > 0x10FFFF || (code >= 0xD800 && code < 0xE000)) return fail();
    b.addCodePoint(code);
  }
  return b.finish(vm);
}

}  // namespace

void setupGlobals(VM& v) {
  Object* g = v.realm()->global;
  g->setDirect(v, v.names.Infinity, Value::number(INFINITY), kNone);
  g->setDirect(v, v.names.NaN, Value::nan(), kNone);
  g->setDirect(v, v.names.undefined, Value(), kNone);
  defineFunctions(v, g, {
      {"decodeURI", [](VM& vm, Args& args) -> Value { return decode(vm, args[0], ";/?:@&=+$,#"); }, 1},
      {"decodeURIComponent", [](VM& vm, Args& args) -> Value { return decode(vm, args[0], ""); }, 1},
      {"encodeURI", [](VM& vm, Args& args) -> Value { return encode(vm, args[0], ";/?:@&=+$,#-_.!~*'()"); }, 1},
      {"encodeURIComponent", [](VM& vm, Args& args) -> Value { return encode(vm, args[0], "-_.!~*'()"); }, 1},
      {"escape", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, toString(vm, args[0]));
         const Chars c = s->chars();
         StringBuilder b;
         for (uint32_t i = 0; i < c.size; ++i) {
           if (isOneOf(c[i], kLetters) || isOneOf(c[i], "@*_+-./")) {
             b.add(c[i]);
           } else if (c[i] < 256) {
             percent(b, c[i]);
           } else {
             b.add(Chars("%u"));
             for (int shift = 12; shift >= 0; shift -= 4) b.add(static_cast<char16_t>("0123456789ABCDEF"[c[i] >> shift & 15]));
           }
         }
         return b.finish(vm);
       }, 1},
      // Calls to it by its name are direct and do not come here.
      {"eval", [](VM& vm, Args& args) -> Value { return evaluate(vm, args[0], false, false, nullptr, vm.realm()->global); }, 1},
      {"isFinite", [](VM& vm, Args& args) -> Value {
         TRY(const double d, toNumber(vm, args[0]));
         return std::isfinite(d);
       }, 1},
      {"isNaN", [](VM& vm, Args& args) -> Value {
         TRY(const double d, toNumber(vm, args[0]));
         return d != d;
       }, 1},
      {"unescape", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, toString(vm, args[0]));
         const Chars c = s->chars();
         StringBuilder b;
         const auto hex = [&](uint32_t from, uint32_t count) -> int {
           if (from + count > c.size) return -1;
           int n = 0;
           for (uint32_t i = 0; i < count; ++i) {
             const int d = digitValue(c[from + i]);
             if (d > 15) return -1;
             n = n * 16 + d;
           }
           return n;
         };
         for (uint32_t i = 0; i < c.size; ++i) {
           if (c[i] == '%') {
             const bool isLong = i + 1 < c.size && c[i + 1] == 'u';
             const int n = isLong ? hex(i + 2, 4) : hex(i + 1, 2);
             if (n >= 0) {
               b.add(static_cast<char16_t>(n));
               i += isLong ? 5 : 2;
               continue;
             }
           }
           b.add(c[i]);
         }
         return b.finish(vm);
       }, 1},
  });
  v.realm()->set(Intrinsic::Eval, g->get(v, v.names.eval).asObject());
}

}  // namespace twb::js
