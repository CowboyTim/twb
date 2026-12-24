#include "js/string.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "base/log.h"
#include "js/vm.h"

namespace twb::js {

// ---- Chars ----

bool Chars::operator==(const Chars& o) const {
  if (size != o.size) return false;
  if (isWide == o.isWide) return size == 0 || std::memcmp(data, o.data, size_t{size} << isWide) == 0;
  for (uint32_t i = 0; i < size; ++i) {
    if ((*this)[i] != o[i]) return false;
  }
  return true;
}

int Chars::compare(const Chars& o) const {
  const uint32_t n = std::min(size, o.size);
  for (uint32_t i = 0; i < n; ++i) {
    const int d = int{(*this)[i]} - int{o[i]};
    if (d != 0) return d;
  }
  return size < o.size ? -1 : size > o.size;
}

size_t Chars::find(const Chars& what, size_t from) const {
  if (what.size > size || from > size - what.size) return SIZE_MAX;
  if (what.size == 0) return from;
  if (!isWide && !what.isWide) {
    const void* p = ::memmem(narrow() + from, size - from, what.data, what.size);
    return p ? static_cast<size_t>(static_cast<const uint8_t*>(p) - narrow()) : SIZE_MAX;
  }
  const char16_t first = what[0];
  for (size_t i = from; i <= size - what.size; ++i) {
    if ((*this)[i] == first && sub(i, what.size) == what) return i;
  }
  return SIZE_MAX;
}

size_t Chars::findLast(const Chars& what, size_t from) const {
  if (what.size > size) return SIZE_MAX;
  for (size_t i = std::min<size_t>(from, size - what.size) + 1; i-- > 0;) {
    if (sub(i, what.size) == what) return i;
  }
  return SIZE_MAX;
}

uint32_t Chars::hash() const {
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < size; ++i) h = (h ^ (*this)[i]) * 16777619u;
  h ^= h >> 15;
  return h ? h : 1;
}

std::u16string Chars::toU16() const {
  if (isWide) return {wide(), size};
  return {narrow(), narrow() + size};
}

std::string Chars::toUtf8() const {
  std::string out;
  out.reserve(size);
  for (size_t at = 0; at < size;) {
    char32_t c = codePointAt(at);
    if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += {static_cast<char>(0xC0 | c >> 6), static_cast<char>(0x80 | (c & 0x3F))};
    } else if (c < 0x10000) {
      out += {static_cast<char>(0xE0 | c >> 12), static_cast<char>(0x80 | (c >> 6 & 0x3F)),
              static_cast<char>(0x80 | (c & 0x3F))};
    } else {
      out += {static_cast<char>(0xF0 | c >> 18), static_cast<char>(0x80 | (c >> 12 & 0x3F)),
              static_cast<char>(0x80 | (c >> 6 & 0x3F)), static_cast<char>(0x80 | (c & 0x3F))};
    }
  }
  return out;
}

std::u16string fromUtf8(std::string_view s) {
  std::u16string out;
  out.reserve(s.size());
  for (size_t at = 0; at < s.size();) {
    const auto lead = static_cast<uint8_t>(s[at++]);
    char32_t c = lead;
    if (lead >= 0x80) {
      const int more = lead >= 0xF0 && lead < 0xF5 ? 3 : lead >= 0xE0 && lead < 0xF0 ? 2 : lead >= 0xC2 && lead < 0xE0 ? 1 : 0;
      c = more == 3 ? lead & 7 : more == 2 ? lead & 15 : lead & 31;
      int read = 0;
      while (read < more && at < s.size() && (static_cast<uint8_t>(s[at]) & 0xC0) == 0x80) {
        c = c << 6 | (static_cast<uint8_t>(s[at++]) & 0x3F);
        ++read;
      }
      constexpr char32_t kLeast[] = {0, 0x80, 0x800, 0x10000};
      if (more == 0 || read < more || c < kLeast[more] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) c = 0xFFFD;
    }
    if (c >= 0x10000) {
      out += static_cast<char16_t>(0xD7C0 + (c >> 10));
      out += static_cast<char16_t>(0xDC00 + (c & 0x3FF));
    } else {
      out += static_cast<char16_t>(c);
    }
  }
  return out;
}

// ---- String ----

String::~String() {
  if (!ownsData_) return;
  std::free(const_cast<void*>(data_));
  Heap::addExternal(-(static_cast<std::ptrdiff_t>(length_) << isWide_));
}

void String::flatten() const {
  // Not through the heap: this may be called where a collection would hurt.
  const size_t bytes = size_t{length_} << isWide_;
  void* data = std::malloc(bytes);
  TWB_CHECK(data) << "out of memory";
  Heap::addExternal(static_cast<std::ptrdiff_t>(bytes));
  // From the end, as strings mostly grow there: this keeps the list short.
  std::vector<const String*> parts{this};
  uint32_t end = length_;
  while (!parts.empty()) {
    const String* s = parts.back();
    parts.pop_back();
    if (!s->data_) {
      parts.push_back(s->left_);
      parts.push_back(s->right_);
      continue;
    }
    end -= s->length_;
    const Chars c{s->data_, s->length_, s->isWide_};
    if (!isWide_) {
      std::memcpy(static_cast<uint8_t*>(data) + end, c.data, c.size);
    } else if (c.isWide) {
      std::memcpy(static_cast<char16_t*>(data) + end, c.data, size_t{c.size} * 2);
    } else {
      std::copy_n(c.narrow(), c.size, static_cast<char16_t*>(data) + end);
    }
  }
  data_ = data;
  ownsData_ = true;
  left_ = right_ = nullptr;
}

// ---- StringBuilder ----

void StringBuilder::widen() {
  isWide_ = true;
  wide_.reserve(narrow_.size() + 16);
  for (const char c : narrow_) wide_ += static_cast<char16_t>(static_cast<uint8_t>(c));
  narrow_ = {};
}

void StringBuilder::add(const Chars& s) {
  if (size() + s.size > String::kMaxLength + size_t{1}) return isWide_ ? wide_.resize(String::kMaxLength + 1) : narrow_.resize(String::kMaxLength + 1);
  if (s.isWide && !isWide_) {
    // It may still fit; most often it does not.
    for (uint32_t i = 0; i < s.size; ++i) add(s.wide()[i]);
  } else if (s.isWide) {
    wide_.append(s.wide(), s.size);
  } else if (isWide_) {
    wide_.append(s.narrow(), s.narrow() + s.size);
  } else {
    narrow_.append(reinterpret_cast<const char*>(s.narrow()), s.size);
  }
}

String* StringBuilder::finish(VM& vm) {
  if (size() > String::kMaxLength) {
    vm.throwRangeError("Invalid string length");
    return vm.emptyString();
  }
  return isWide_ ? vm.string(Chars(std::u16string_view(wide_)))
                 : vm.string(Chars(narrow_.data(), static_cast<uint32_t>(narrow_.size()), false));
}

// ---- PropertyKey ----

Value PropertyKey::toValue(VM& vm) const {
  if (isIndex()) return vm.string(std::to_string(index()));
  if (isSymbol()) return symbol();
  return string();
}

std::string PropertyKey::toUtf8() const {
  if (isIndex()) return std::to_string(index());
  if (isString()) return string()->toUtf8();
  const std::string description = symbol()->description() ? symbol()->description()->toUtf8() : "";
  return symbol()->isPrivate() ? description : "Symbol(" + description + ")";
}

}  // namespace twb::js
