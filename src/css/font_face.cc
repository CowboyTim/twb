#include "css/font_face.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "base/strings.h"
#include "css/properties.h"
#include "css/serialize.h"
#include "dom/dom.h"

namespace twb::css {
namespace {

constexpr size_t kMaxSources = 50;
constexpr size_t kMaxRanges = 1000;
constexpr size_t kMaxName = 200;
constexpr char32_t kLastCharacter = 0x10FFFF;

struct Descriptor {
  std::string_view name, initial;
};
constexpr Descriptor kDescriptors[] = {
    {"font-family", ""},         {"src", ""},
    {"font-style", "normal"},    {"font-weight", "normal"},
    {"font-stretch", "normal"},  {"unicode-range", "U+0-10FFFF"},
    {"font-display", "auto"},    {"font-feature-settings", "normal"},
    {"font-variation-settings", "normal"},
    {"ascent-override", "normal"}, {"descent-override", "normal"},
    {"line-gap-override", "normal"}, {"size-adjust", "100%"}};

const Descriptor* find(std::string_view name) {
  if (name == "font-width") name = "font-stretch";
  const auto it = std::find_if(std::begin(kDescriptors), std::end(kDescriptors), [&](const Descriptor& d) { return d.name == name; });
  return it == std::end(kDescriptors) ? nullptr : it;
}

// The value of url(), or a string.
bool parseFamily(Reader& c, std::string& out) {
  if (c.done()) return false;
  if (c.peek()->is(TokenType::String)) {
    out = c.peek()->text.substr(0, kMaxName);
    c.next();
    return true;
  }
  out.clear();
  while (!c.done() && c.peek()->is(TokenType::Ident)) {
    if (!out.empty()) out += ' ';
    out += c.peek()->text.substr(0, kMaxName);
    c.next();
  }
  return !out.empty() && out.size() <= kMaxName;
}

bool isKnownFormat(std::string_view name) {
  if (name.ends_with("-variations")) name.remove_suffix(11);
  return name == "woff" || name == "woff2" || name == "truetype" || name == "opentype" || name == "collection";
}

bool parseSource(Tokens tokens, const ParseContext& context, FontFaceRule::Source& source, std::string& text, bool& isUsable) {
  Reader c(tokens);
  isUsable = true;
  if (c.done()) return false;
  if (isFunction(*c.peek(), "local")) {
    Reader inner(c.contents());
    source.isLocal = true;
    if (!parseFamily(inner, source.name) || !inner.done()) return false;
    text = "local(" + quoted(source.name) + ")";
    c.next();
    return c.done();
  }
  if (!parseUrl(c, context, source.name)) return false;
  text = "url(" + quoted(source.name) + ")";
  if (!c.done() && isFunction(*c.peek(), "format")) {
    Reader inner(c.contents());
    if (inner.done() || !(inner.peek()->is(TokenType::String) || inner.peek()->is(TokenType::Ident))) return false;
    const std::string format = toAsciiLower(inner.peek()->text);
    isUsable = isKnownFormat(format);
    text += " format(" + quoted(format) + ")";
    inner.next();
    if (!inner.done()) return false;
    c.next();
  }
  if (!c.done() && isFunction(*c.peek(), "tech")) {
    for (const Tokens part : splitCommas(c.contents())) {
      Reader inner(part);
      if (inner.done() || !inner.peek()->is(TokenType::Ident)) return false;
      const std::string tech = toAsciiLower(inner.peek()->text);
      if (tech != "variations" && tech != "features-opentype") isUsable = false;
    }
    c.next();
  }
  if (source.name.empty()) isUsable = false;
  return c.done();
}

bool parseSources(Tokens value, const ParseContext& context, FontFaceRule& rule, std::string& text) {
  std::vector<FontFaceRule::Source> sources;
  for (const Tokens part : splitCommas(value)) {
    FontFaceRule::Source source;
    std::string one;
    bool isUsable = false;
    // What is not known may be something new.
    if (!parseSource(part, context, source, one, isUsable)) continue;
    text += (text.empty() ? "" : ", ") + one;
    if (isUsable && sources.size() < kMaxSources) sources.push_back(std::move(source));
  }
  if (text.empty()) return false;
  rule.sources = std::move(sources);
  return true;
}

bool parseWeight(Reader& c, ParseContext& context, uint16_t& weight, std::string& text) {
  if (c.consumeIdent("normal")) {
    text += "normal";
    weight = 400;
  } else if (c.consumeIdent("bold")) {
    text += "bold";
    weight = 700;
  } else {
    Value v;
    if (!parseNumeric(c, kNumber, context, v)) return false;
    const double n = toNumber(v);
    if (!(n >= 1 && n <= 1000)) return false;
    text += serialize(n);
    weight = static_cast<uint16_t>(std::lround(n));
  }
  return true;
}

// "U+4??" and the like, which are no tokens of their own.
bool parseRange(std::string_view s, std::pair<char32_t, char32_t>& out) {
  if (s.size() < 3 || asciiLower(s[0]) != 'u' || s[1] != '+') return false;
  s.remove_prefix(2);
  const auto number = [](std::string_view digits, char filler) -> std::optional<char32_t> {
    if (digits.empty() || digits.size() > 6) return std::nullopt;
    char32_t n = 0;
    for (char d : digits) {
      if (d == '?') d = filler;
      const int v = d >= '0' && d <= '9' ? d - '0' : asciiLower(d) >= 'a' && asciiLower(d) <= 'f' ? asciiLower(d) - 'a' + 10 : -1;
      if (v < 0) return std::nullopt;
      n = n * 16 + static_cast<char32_t>(v);
    }
    return n;
  };
  const size_t wild = s.find('?'), dash = s.find('-');
  std::optional<char32_t> first, last;
  if (wild != std::string_view::npos) {
    if (dash != std::string_view::npos || s.find_first_not_of('?', wild) != std::string_view::npos) return false;
    first = number(s, '0');
    last = number(s, 'f');
  } else {
    first = number(s.substr(0, dash), '0');
    last = dash == std::string_view::npos ? first : number(s.substr(dash + 1), '0');
  }
  if (!first || !last || *last > kLastCharacter || *first > *last) return false;
  out = {*first, *last};
  return true;
}

bool parseRanges(Tokens value, const ParseContext& context, FontFaceRule& rule, std::string& text) {
  if (value.empty() || !context.text) return false;
  const std::string_view source = context.text->source;
  std::string_view s = source.substr(value.front().start);
  s = s.substr(0, s.find_first_of(";}"));
  std::vector<std::pair<char32_t, char32_t>> ranges;
  while (true) {
    const size_t comma = s.find(',');
    std::string_view one = s.substr(0, comma);
    while (!one.empty() && dom::isHtmlSpace(one.front())) one.remove_prefix(1);
    while (!one.empty() && dom::isHtmlSpace(one.back())) one.remove_suffix(1);
    std::pair<char32_t, char32_t> range;
    if (!parseRange(one, range) || ranges.size() >= kMaxRanges) return false;
    ranges.push_back(range);
    char buffer[40];
    if (range.first == range.second) {
      std::snprintf(buffer, sizeof buffer, "U+%X", static_cast<unsigned>(range.first));
    } else {
      std::snprintf(buffer, sizeof buffer, "U+%X-%X", static_cast<unsigned>(range.first), static_cast<unsigned>(range.second));
    }
    text += (text.empty() ? "" : ", ") + std::string(buffer);
    if (comma == std::string_view::npos) break;
    s.remove_prefix(comma + 1);
  }
  rule.ranges = std::move(ranges);
  return true;
}

// "font-variation-settings" and "font-feature-settings". They are kept, but not used yet.
bool parseSettings(Reader& c, ParseContext& context, std::string& text) {
  if (c.consumeIdent("normal")) {
    text = "normal";
    return c.done();
  }
  for (const Tokens part : splitCommas(c.rest())) {
    Reader one(part);
    if (one.done() || !one.peek()->is(TokenType::String) || one.peek()->text.size() != 4) return false;
    text += (text.empty() ? "" : ", ") + quoted(one.peek()->text);
    one.next();
    if (one.done()) continue;
    Value v;
    if (one.consumeIdent("on")) {
    } else if (one.consumeIdent("off")) {
      text += " 0";
    } else if (parseNumeric(one, kNumber, context, v)) {
      text += " " + serialize(toNumber(v));
    }
    if (!one.done()) return false;
  }
  return true;
}

}  // namespace

bool FontFaceRule::covers(char32_t c) const {
  return ranges.empty() ||
         std::any_of(ranges.begin(), ranges.end(), [&](const auto& r) { return c >= r.first && c <= r.second; });
}

std::string FontFaceRule::text(std::string_view descriptor) const {
  for (const auto& [name, value] : texts) {
    if (name == descriptor) return value;
  }
  const Descriptor* d = find(descriptor);
  return d ? std::string(d->initial) : "";
}

bool setDescriptor(FontFaceRule& rule, std::string_view name, Tokens value, const ParseContext& given) {
  const Descriptor* descriptor = find(name);
  if (!descriptor) return false;
  name = descriptor->name;
  value = trimSpace(value);
  ParseContext context = given;
  FontFaceRule next = rule;
  Reader c(value);
  std::string text;
  if (name == "font-family") {
    if (!parseFamily(c, next.family) || !c.done()) return false;
    text = next.family;
  } else if (name == "src") {
    if (!parseSources(value, context, next, text)) return false;
  } else if (name == "font-weight") {
    if (!parseWeight(c, context, next.minWeight, text)) return false;
    next.maxWeight = next.minWeight;
    if (!c.done()) {
      text += " ";
      if (!parseWeight(c, context, next.maxWeight, text) || !c.done()) return false;
      if (next.maxWeight < next.minWeight) std::swap(next.minWeight, next.maxWeight);
    }
  } else if (name == "font-style") {
    if (c.done() || !c.peek()->is(TokenType::Ident)) return false;
    text = toAsciiLower(c.peek()->text);
    if (text != "normal" && text != "italic" && text != "oblique") return false;
    next.italic = text != "normal";
    c.next();
    for (int i = 0; i < 2 && !c.done(); ++i, c.next()) {
      if (text == "normal" || text == "italic" || !c.peek()->is(TokenType::Dimension) || !equalsIgnoreAsciiCase(c.peek()->text, "deg")) return false;
      if (std::abs(c.peek()->number) > 90) return false;
      text += " " + serialize(c.peek()->number) + "deg";
      if (c.peek()->number == 0 && i == 0) next.italic = false;
    }
    if (!c.done()) return false;
  } else if (name == "font-stretch") {
    // Condensed and expanded faces are not told apart yet.
    for (int i = 0; i < 2 && !c.done(); ++i, c.next()) {
      if (i) text += " ";
      if (c.peek()->is(TokenType::Percentage) && c.peek()->number >= 0) {
        text += serialize(c.peek()->number) + "%";
      } else if (c.peek()->is(TokenType::Ident)) {
        const std::string word = toAsciiLower(c.peek()->text);
        if (word != "normal" && !word.ends_with("condensed") && !word.ends_with("expanded")) return false;
        text += word;
      } else {
        return false;
      }
    }
    if (text.empty() || !c.done()) return false;
  } else if (name == "unicode-range") {
    if (!parseRanges(value, context, next, text)) return false;
  } else if (name == "font-display") {
    if (c.done() || !c.peek()->is(TokenType::Ident)) return false;
    text = toAsciiLower(c.peek()->text);
    c.next();
    if (!c.done() || !(text == "auto" || text == "block" || text == "swap" || text == "fallback" || text == "optional")) return false;
  } else if (name == "font-feature-settings" || name == "font-variation-settings") {
    if (!parseSettings(c, context, text)) return false;
  } else {
    std::optional<float> amount;
    if (name != "size-adjust" && c.consumeIdent("normal")) {
      text = "normal";
    } else {
      if (c.done() || !c.peek()->is(TokenType::Percentage) || !(c.peek()->number >= 0)) return false;
      amount = finite(c.peek()->number / 100);
      text = serialize(c.peek()->number) + "%";
      c.next();
    }
    if (!c.done()) return false;
    if (name == "size-adjust") {
      next.sizeAdjust = *amount;
    } else {
      (name == "ascent-override" ? next.ascent : name == "descent-override" ? next.descent : next.lineGap) = amount;
    }
  }
  std::erase_if(next.texts, [&](const auto& t) { return t.first == name; });
  next.texts.emplace_back(name, std::move(text));
  rule = std::move(next);
  return true;
}

bool setDescriptor(FontFaceRule& rule, std::string_view name, std::string_view value, const UrlResolver& resolve) {
  const TokenList list = tokenize(value);
  ParseContext context;
  context.resolve = resolve ? &resolve : nullptr;
  context.text = list.texts[0];
  return setDescriptor(rule, name, list.tokens, context);
}

std::optional<ComputedStyle> parseFont(std::string_view font, const ComputedStyle& parent) { return parseOnto(Prop::Font, font, parent); }

std::optional<ComputedStyle> parseOnto(Prop prop, std::string_view text, const ComputedStyle& parent) {
  const TokenList list = tokenize(text);
  ParseContext context;
  context.text = list.texts[0];
  std::vector<Declaration> parsed;
  if (wideKeyword(list.tokens) != Wide::None || !parseValue(prop, trimSpace(list.tokens), context, parsed)) return std::nullopt;
  ComputedStyle out = parent;
  ComputeContext compute;
  compute.parent = &parent;
  compute.lengths.em = compute.lengths.rem = parent.fontSize;
  for (const Declaration& d : parsed) applyValue(d.prop, d.value, compute, out);
  return out;
}

}  // namespace twb::css
