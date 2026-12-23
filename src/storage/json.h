#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace twb::storage {

// A JSON value. Objects keep the order of their members.
class Json {
 public:
  using Array = std::vector<Json>;
  using Object = std::vector<std::pair<std::string, Json>>;

  Json() = default;  // null
  Json(bool v) : value_(v) {}
  Json(double v) : value_(v) {}
  Json(int64_t v) : value_(static_cast<double>(v)) {}
  Json(int v) : value_(static_cast<double>(v)) {}
  Json(std::string v) : value_(std::move(v)) {}
  Json(const char* v) : value_(std::string(v)) {}
  Json(Array v) : value_(std::move(v)) {}
  Json(Object v) : value_(std::move(v)) {}

  // Returns nullopt unless all of the text is one valid value.
  static std::optional<Json> parse(std::string_view text);
  std::string toString(bool pretty = false) const;

  // These return null if the value has another type.
  const bool* asBool() const { return std::get_if<bool>(&value_); }
  const double* asNumber() const { return std::get_if<double>(&value_); }
  const std::string* asString() const { return std::get_if<std::string>(&value_); }
  const Array* asArray() const { return std::get_if<Array>(&value_); }
  const Object* asObject() const { return std::get_if<Object>(&value_); }
  // The member of an object, or null.
  const Json* find(std::string_view key) const;

 private:
  void write(std::string& out, bool pretty, int depth) const;
  std::variant<std::monostate, bool, double, std::string, Array, Object> value_;
};

}  // namespace twb::storage
