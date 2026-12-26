#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace twb {

// An interned string: copying and comparing cost no more than for a pointer.
// Used for names (elements, attributes, classes). Never freed. Any thread may make and
// compare them.
class Atom {
 public:
  Atom() : text_(intern({})) {}
  explicit Atom(std::string_view s) : text_(intern(s)) {}

  const std::string& str() const { return *text_; }
  bool empty() const { return text_->empty(); }
  bool operator==(const Atom& o) const { return text_ == o.text_; }
  bool operator==(std::string_view s) const { return *text_ == s; }

 private:
  friend struct std::hash<Atom>;
  static const std::string* intern(std::string_view s);
  const std::string* text_;
};

}  // namespace twb

template <>
struct std::hash<twb::Atom> {
  size_t operator()(const twb::Atom& a) const noexcept {
    return std::hash<const void*>()(a.text_);
  }
};
