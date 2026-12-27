#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "css/properties.h"

// Styles as text, the way scripts see them.
namespace twb::css {

struct ColorData;

std::string serialize(gfx::Color c);
std::string serialize(const ColorData& color);  // a colour in its own space
std::string serialize(double number);
std::string quoted(std::string_view text);
std::string serialize(const Length& length, std::string_view automatic = "auto");
// A computed value. Of a shorthand: "" if it cannot be written as one.
std::string serialize(Prop prop, const ComputedStyle& style);
// Of one longhand, as it was written.
std::string serialize(const Declaration& d);

// The declarations of a style attribute. Those that are not valid are left out.
class InlineStyle {
 public:
  struct Entry {
    std::string name;  // lower case, unless it is custom; may be a shorthand
    Prop prop;
    std::string value;
    bool isImportant = false;
    std::vector<Declaration> parsed;
  };
  static InlineStyle parse(std::string_view source);
  std::string text() const;

  // "" if it is not set.
  std::string get(std::string_view name) const;
  bool isImportant(std::string_view name) const;
  // Returns whether anything is different.
  bool set(std::string_view name, std::string_view value, bool isImportant);
  bool remove(std::string_view name);
  // The names of all longhands that are set.
  std::vector<std::string> names() const;

 private:
  std::vector<Entry> entries_;
};

// So that the same tokens come out again, as those of custom properties.
std::string serializeTokens(Tokens tokens);
// These, which are some of the list, as they were written; but nothing is missing at the end.
std::string sourceText(const TokenList& list, Tokens tokens);

// As it has to be written to be read as one identifier.
std::string escapeIdentifier(const std::string& text);

}  // namespace twb::css
