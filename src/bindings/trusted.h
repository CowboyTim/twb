#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bindings/wrapper.h"
#include "dom/dom.h"

// Trusted Types: where text becomes HTML or code, the policy of a page can demand
// that one of a few functions of the page has seen it.
namespace twb::bindings {

enum class TrustedKind : uint8_t { Html, Script, ScriptUrl };

// TrustedHTML and so on, by their id.
class TrustedText final : public Wrapper {
 public:
  TrustedText(js::Shape* shape, Id i, std::string t) : Wrapper(shape, i), text(std::move(t)) {}
  const std::string text;
};

class TrustedTypePolicy final : public Wrapper {
 public:
  TrustedTypePolicy(js::Shape* shape, Id i, std::string n) : Wrapper(shape, i), name(std::move(n)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    for (const js::Value f : functions) t.visit(f);
  }
  const std::string name;
  std::array<js::Value, 3> functions;  // by TrustedKind; undefined if missing
};

class TrustedTypePolicyFactory final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(defaultPolicy);
    for (const TrustedText* e : empty) t.visit(e);
  }
  TrustedTypePolicy* defaultPolicy = nullptr;
  std::array<TrustedText*, 2> empty = {};
  std::vector<std::string> names;  // of all policies that were made
};

// The text of a value for a sink such as "Element innerHTML". Only text that is not
// trusted yet goes through the default policy, and only if that is demanded. Throws.
std::string trusted(Context& c, js::Value v, TrustedKind kind, const char* sink);
std::string checkUntrusted(Context& c, const std::string& text, TrustedKind kind, const std::string& sink);

// What an attribute has to be, and the name of the sink. Empty URIs are none.
struct AttributeSink {
  TrustedKind kind;
  std::string name;
};
std::optional<AttributeSink> attributeSink(const Context& c, std::string_view elementUri, std::string_view element,
                                           std::string_view attributeUri, const std::string& attribute);
// The value that the attribute gets. Throws.
std::string trustedAttribute(Context& c, const dom::Element& e, std::string_view uri, const std::string& name, js::Value v);
std::string trustedAttribute(Context& c, const dom::Element& e, std::string_view uri, const std::string& name, const std::string& value);

}  // namespace twb::bindings
