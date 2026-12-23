#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "base/unique_fd.h"

// Binary encoding for messages between processes of the same build.
//
// A serialisable struct lists its fields once, for both directions:
//
//   struct Resize {
//     uint32_t width = 0, height = 0;
//     template <typename V> void visit(V& v) { v(width, height); }
//   };
//
// Decoding treats its input as hostile: every read is bounds-checked, bools and
// enums must hold a valid value, floats must be finite, and nothing may be left
// over. An enum needs a kLast enumerator equal to its highest value.
//
// A std::variant is encoded as its index and then the value, which is how a
// channel tells its messages apart.

namespace twb::ipc {

namespace detail {
template <typename T>
struct IsVector : std::false_type {};
template <typename T>
struct IsVector<std::vector<T>> : std::true_type {};
template <typename T>
struct IsVariant : std::false_type {};
template <typename... T>
struct IsVariant<std::variant<T...>> : std::true_type {};
}  // namespace detail

class Writer {
 public:
  template <typename... T>
  void operator()(T&... fields) {
    (put(fields), ...);
  }

  template <typename T>
  void put(T& v) {
    if constexpr (std::is_same_v<T, bool>) {
      raw(static_cast<uint8_t>(v));
    } else if constexpr (std::is_arithmetic_v<T>) {
      raw(v);
    } else if constexpr (std::is_enum_v<T>) {
      raw(static_cast<std::underlying_type_t<T>>(v));
    } else if constexpr (std::is_same_v<T, std::string> || detail::IsVector<T>::value) {
      raw(static_cast<uint32_t>(v.size()));
      if constexpr (sizeof(typename T::value_type) == 1) {
        append(v.data(), v.size());
      } else {
        for (auto& e : v) put(e);
      }
    } else if constexpr (detail::IsVariant<T>::value) {
      raw(static_cast<uint32_t>(v.index()));
      std::visit([this](auto& alternative) { this->put(alternative); }, v);
    } else if constexpr (std::is_same_v<T, UniqueFd>) {
      fds.push_back(std::move(v));
    } else {
      v.visit(*this);
    }
  }

  std::vector<uint8_t> bytes;
  std::vector<UniqueFd> fds;  // taken out of the message

 private:
  template <typename T>
  void raw(T v) {
    append(&v, sizeof v);
  }
  void append(const void* data, size_t size) {
    const size_t at = bytes.size();
    bytes.resize(at + size);
    if (size) std::memcpy(bytes.data() + at, data, size);
  }
};

class Reader {
 public:
  explicit Reader(std::span<const uint8_t> in, std::span<UniqueFd> fds = {})
      : in_(in), fds_(fds) {}

  // True if everything so far was valid and all input was used.
  bool finished() const { return ok_ && in_.empty() && fds_.empty(); }

  template <typename... T>
  void operator()(T&... fields) {
    (get(fields), ...);
  }

  template <typename T>
  void get(T& v) {
    if (!ok_) return;
    if constexpr (std::is_same_v<T, bool>) {
      uint8_t b = 0;
      raw(b);
      if (b > 1) ok_ = false;
      v = b == 1;
    } else if constexpr (std::is_floating_point_v<T>) {
      raw(v);
      if (!std::isfinite(v)) fail(v);
    } else if constexpr (std::is_arithmetic_v<T>) {
      raw(v);
    } else if constexpr (std::is_enum_v<T>) {
      std::underlying_type_t<T> n{};
      raw(n);
      if (n < 0 || n > static_cast<std::underlying_type_t<T>>(T::kLast)) return fail(v);
      v = static_cast<T>(n);
    } else if constexpr (std::is_same_v<T, std::string> || detail::IsVector<T>::value) {
      using E = typename T::value_type;
      uint32_t size = 0;
      raw(size);
      // Every element takes at least a byte, so this bounds the loop below.
      if (size > in_.size()) return fail(v);
      if constexpr (sizeof(E) == 1) {
        v.resize(size);
        if (size) std::memcpy(v.data(), in_.data(), size);
        in_ = in_.subspan(size);
      } else {
        v.clear();
        for (uint32_t i = 0; i < size && ok_; ++i) get(v.emplace_back());
      }
    } else if constexpr (detail::IsVariant<T>::value) {
      uint32_t index = 0;
      raw(index);
      if (ok_) alternative(v, index, std::make_index_sequence<std::variant_size_v<T>>());
    } else if constexpr (std::is_same_v<T, UniqueFd>) {
      if (fds_.empty()) return fail(v);
      v = std::move(fds_.front());
      fds_ = fds_.subspan(1);
    } else {
      v.visit(*this);
    }
  }

 private:
  template <typename T>
  void fail(T& v) {
    ok_ = false;
    v = T{};
  }
  template <typename T>
  void raw(T& v) {
    if (in_.size() < sizeof v) return fail(v);
    std::memcpy(&v, in_.data(), sizeof v);
    in_ = in_.subspan(sizeof v);
  }
  template <typename T, size_t... I>
  void alternative(T& v, uint32_t index, std::index_sequence<I...>) {
    const bool known = ((index == I && (get(v.template emplace<I>()), true)) || ...);
    if (!known) ok_ = false;
  }

  std::span<const uint8_t> in_;
  std::span<UniqueFd> fds_;
  bool ok_ = true;
};

template <typename T>
std::vector<uint8_t> encode(T value) {
  Writer w;
  w.put(value);
  return std::move(w.bytes);
}

template <typename T>
std::optional<T> decode(std::span<const uint8_t> bytes, std::span<UniqueFd> fds = {}) {
  std::optional<T> value(std::in_place);
  Reader r(bytes, fds);
  r.get(*value);
  if (!r.finished()) value.reset();
  return value;
}

}  // namespace twb::ipc
