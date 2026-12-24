#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "js/heap.h"

namespace twb::js {

// UTF-16 code units, stored in one byte each if all are below 256.
struct Chars {
  const void* data = nullptr;
  uint32_t size = 0;
  bool isWide = false;

  Chars() = default;
  Chars(const void* d, uint32_t n, bool wide) : data(d), size(n), isWide(wide) {}
  // ASCII only.
  Chars(std::string_view s) : data(s.data()), size(static_cast<uint32_t>(s.size())) {}
  Chars(const char* s) : Chars(std::string_view(s)) {}
  Chars(std::u16string_view s) : data(s.data()), size(static_cast<uint32_t>(s.size())), isWide(true) {}

  const uint8_t* narrow() const { return static_cast<const uint8_t*>(data); }
  const char16_t* wide() const { return static_cast<const char16_t*>(data); }
  char16_t operator[](size_t i) const { return isWide ? wide()[i] : narrow()[i]; }
  Chars sub(size_t from, size_t count = SIZE_MAX) const {
    const auto n = static_cast<uint32_t>(std::min<size_t>(count, size - from));
    return isWide ? Chars(wide() + from, n, true) : Chars(narrow() + from, n, false);
  }
  // Joins surrogate pairs, and moves `at` behind the character.
  char32_t codePointAt(size_t& at) const {
    const char16_t c = (*this)[at++];
    if ((c & 0xFC00) == 0xD800 && at < size && ((*this)[at] & 0xFC00) == 0xDC00) {
      return 0x10000 + ((c & 0x3FFu) << 10) + ((*this)[at++] & 0x3FFu);
    }
    return c;
  }
  bool operator==(const Chars& o) const;
  int compare(const Chars& o) const;  // by code units
  size_t find(const Chars& what, size_t from = 0) const;       // SIZE_MAX if not there
  size_t findLast(const Chars& what, size_t from) const;       // likewise
  uint32_t hash() const;
  std::u16string toU16() const;
  std::string toUtf8() const;  // lone surrogates become U+FFFD
};

std::u16string fromUtf8(std::string_view s);

class String final : public Cell {
 public:
  static constexpr uint32_t kMaxLength = (1u << 29) - 24;

  uint32_t length() const { return length_; }
  bool empty() const { return length_ == 0; }
  Chars chars() const {
    if (!data_) flatten();
    return {data_, length_, isWide_};
  }
  char16_t operator[](size_t i) const { return chars()[i]; }
  uint32_t hash() const {
    if (hash_ == 0) hash_ = chars().hash();
    return hash_;
  }
  bool isInterned() const { return flags_ & kInterned; }
  std::u16string toU16() const { return chars().toU16(); }
  std::string toUtf8() const { return chars().toUtf8(); }

  void trace(Tracer& t) override {
    t.visit(left_);
    t.visit(right_);
  }

 private:
  friend class Heap;
  friend class VM;
  static constexpr uint8_t kInterned = 1;

  // Makes space for the characters behind the object.
  String(uint32_t length, bool wide) : Cell(CellKind::String), length_(length), isWide_(wide), data_(this + 1) {}
  // A part of another one.
  String(String* owner, Chars part)
      : Cell(CellKind::String), length_(part.size), isWide_(part.isWide), data_(part.data), left_(owner) {}
  // Both together, put into one piece when needed.
  String(String* left, String* right)
      : Cell(CellKind::String), length_(left->length_ + right->length_), isWide_(left->isWide_ || right->isWide_),
        left_(left), right_(right) {}
  void flatten() const;
  void* storage() { return this + 1; }

  const uint32_t length_;
  mutable uint32_t hash_ = 0;  // 0: not known yet
  const bool isWide_;
  mutable bool ownsData_ = false;  // from malloc()
  bool keyIsName_ = false;         // interned, and no index
  mutable const void* data_ = nullptr;
  mutable String *left_ = nullptr, *right_ = nullptr;

 public:
  ~String() override;
};

class Symbol final : public Cell {
 public:
  String* description() const { return description_; }  // may be null
  bool isPrivate() const { return flags_ & kPrivate; }
  bool isRegistered() const { return flags_ & kRegistered; }
  void trace(Tracer& t) override { t.visit(description_); }

 private:
  friend class Heap;
  friend class VM;
  static constexpr uint8_t kPrivate = 1, kRegistered = 2;
  Symbol(String* description, uint8_t flags) : Cell(CellKind::Symbol), description_(description) { flags_ = flags; }
  String* const description_;
};

// Builds a string piece by piece.
class StringBuilder {
 public:
  void add(char16_t c) {
    if (isWide_) {
      wide_ += c;
    } else if (c < 256) {
      narrow_ += static_cast<char>(c);
    } else {
      widen();
      wide_ += c;
    }
  }
  void addCodePoint(char32_t c) {
    if (c < 0x10000) return add(static_cast<char16_t>(c));
    add(static_cast<char16_t>(0xD7C0 + (c >> 10)));
    add(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
  }
  void add(const Chars& s);
  void add(const String* s) { add(s->chars()); }
  size_t size() const { return isWide_ ? wide_.size() : narrow_.size(); }
  // Throws a RangeError if it is too long.
  String* finish(VM& vm);

 private:
  void widen();
  std::string narrow_;  // Latin-1
  std::u16string wide_;
  bool isWide_ = false;
};

// The name of a property: an array index, or an interned string or symbol, so
// that comparing the bits is enough.
class PropertyKey {
 public:
  static constexpr uint32_t kMaxIndex = 0xFFFFFFFE;

  PropertyKey() = default;
  explicit PropertyKey(uint32_t index) : bits_(uint64_t{index} << 1 | 1) {}
  PropertyKey(const Symbol* s) : bits_(reinterpret_cast<uintptr_t>(s)) {}
  // Must be interned, and not the canonical form of an index.
  static PropertyKey fromInterned(const String* s) {
    PropertyKey k;
    k.bits_ = reinterpret_cast<uintptr_t>(s);
    return k;
  }

  bool isValid() const { return bits_ != 0; }
  bool isIndex() const { return bits_ & 1; }
  uint32_t index() const { return static_cast<uint32_t>(bits_ >> 1); }
  Cell* cell() const { return isIndex() ? nullptr : reinterpret_cast<Cell*>(bits_); }
  bool isString() const { return !isIndex() && cell()->kind() == CellKind::String; }
  bool isSymbol() const { return !isIndex() && cell()->kind() == CellKind::Symbol; }
  bool isPrivate() const { return isSymbol() && symbol()->isPrivate(); }
  String* string() const { return static_cast<String*>(cell()); }
  Symbol* symbol() const { return static_cast<Symbol*>(cell()); }

  uint64_t bits() const { return bits_; }
  size_t hash() const { return static_cast<size_t>((bits_ >> 4 ^ bits_) * 0x9E3779B97F4A7C15ull >> 32); }
  bool operator==(const PropertyKey& o) const = default;

  // A string, or the symbol itself.
  Value toValue(VM& vm) const;
  // For messages.
  std::string toUtf8() const;

 private:
  uint64_t bits_ = 0;
};

}  // namespace twb::js
