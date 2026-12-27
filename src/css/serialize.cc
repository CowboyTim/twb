#include "css/serialize.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>

#include "base/strings.h"
#include "css/grid_values.h"
#include "css/parser.h"
#include "css/terms.h"

namespace twb::css {

std::string quoted(std::string_view s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    if (c == '\n') {
      out += "\\a ";
    } else {
      out += c;
    }
  }
  return out + '"';
}

namespace {

std::string pixels(double v) { return serialize(v) + "px"; }

std::string families(const std::vector<std::string>& list) {
  std::string out;
  for (const std::string& f : list) {
    if (!out.empty()) out += ", ";
    const bool isPlain = std::all_of(f.begin(), f.end(), [](char c) { return isAsciiAlnum(c) || c == '-'; }) && !f.empty() && !isAsciiDigit(f[0]);
    out += isPlain ? f : quoted(f);
  }
  return out;
}

std::string decorationLines(unsigned lines) {
  std::string out;
  constexpr std::string_view kLines[] = {"underline", "overline", "line-through", "blink"};
  for (unsigned i = 0; i < 4; ++i) {
    if (lines >> i & 1) out += (out.empty() ? "" : " ") + std::string(kLines[i]);
  }
  return out.empty() ? "none" : out;
}

template <typename E>
std::string keyword(Prop p, E e) { return std::string(keywordName(p, static_cast<uint8_t>(e))); }

std::string longhand(Prop p, const ComputedStyle& s) {
  const auto side = [&](const BorderSide& b, int what) {
    return what == 0 ? pixels(b.width) : what == 1 ? keyword(Prop::BorderTopStyle, b.style) : serialize(b.color);
  };
  switch (p) {
    case Prop::Direction: return keyword(p, s.direction);
    case Prop::FontFamily: return families(s.fontFamilies);
    case Prop::FontSize: return pixels(s.fontSize);
    case Prop::Color: return s.colorData ? serialize(*s.colorData) : serialize(s.color);
    case Prop::FontWeight: return std::to_string(s.fontWeight);
    case Prop::FontStyle: return s.italic ? "italic" : "normal";
    case Prop::LineHeight:
      return s.lineHeight.kind == LineHeight::Kind::Normal   ? "normal"
             : s.lineHeight.kind == LineHeight::Kind::Number ? pixels(s.lineHeight.value * s.fontSize)
                                                             : pixels(s.lineHeight.value);
    case Prop::LetterSpacing: return s.letterSpacing == 0 ? "normal" : pixels(s.letterSpacing);
    case Prop::WordSpacing: return pixels(s.wordSpacing);
    case Prop::TextIndent: return serialize(s.textIndent, "0px");
    case Prop::TextAlign: return keyword(p, s.textAlign);
    case Prop::TextTransform: return keyword(p, s.textTransform);
    case Prop::WhiteSpace: return keyword(p, s.whiteSpace);
    case Prop::OverflowWrap: return keyword(p, s.overflowWrap);
    case Prop::WordBreak: return keyword(p, s.wordBreak);
    case Prop::TabSize: return std::to_string(s.tabSize);
    case Prop::Visibility: return keyword(p, s.visibility);
    case Prop::ListStyleType: return keyword(p, s.listStyleType);
    case Prop::ListStylePosition: return keyword(p, s.listStylePosition);
    // Which of the others it was is not kept.
    case Prop::Cursor: return s.cursor == Cursor::Other ? "default" : keyword(p, s.cursor);
    case Prop::BorderCollapse: return keyword(p, s.borderCollapse);
    case Prop::BorderSpacingX: return pixels(s.borderSpacingX);
    case Prop::BorderSpacingY: return pixels(s.borderSpacingY);
    case Prop::CaptionSide: return keyword(p, s.captionSide);
    case Prop::EmptyCells: return keyword(p, s.emptyCells);
    case Prop::TableLayout: return keyword(p, s.tableLayout);
    case Prop::Display: return keyword(p, s.display);
    case Prop::Position: return keyword(p, s.position);
    case Prop::Float: return keyword(p, s.floating);
    case Prop::Clear: return keyword(p, s.clear);
    case Prop::BoxSizing: return keyword(p, s.boxSizing);
    case Prop::Appearance: return keyword(p, s.appearance);
    case Prop::OverflowX: return keyword(p, s.overflowX);
    case Prop::OverflowY: return keyword(p, s.overflowY);
    case Prop::Width: return serialize(s.width, "auto");
    case Prop::Height: return serialize(s.height, "auto");
    case Prop::MinWidth: return serialize(s.minWidth, "auto");
    case Prop::MinHeight: return serialize(s.minHeight, "auto");
    case Prop::MaxWidth: return serialize(s.maxWidth, "none");
    case Prop::MaxHeight: return serialize(s.maxHeight, "none");
    case Prop::AspectRatio: {
      if (s.aspectTerms[0] == 0 && s.aspectTerms[1] == 0 && s.aspectRatioAuto) return "auto";
      return (s.aspectRatioAuto ? "auto " : "") + serialize(static_cast<double>(s.aspectTerms[0])) + " / " +
             serialize(static_cast<double>(s.aspectTerms[1]));
    }
    case Prop::FlexDirection: return keyword(p, s.flexDirection);
    case Prop::FlexWrap: return keyword(p, s.flexWrap);
    case Prop::FlexGrow: return serialize(static_cast<double>(s.flexGrow));
    case Prop::FlexShrink: return serialize(static_cast<double>(s.flexShrink));
    case Prop::FlexBasis: return serialize(s.flexBasis, "auto");
    case Prop::Order: return std::to_string(s.order);
    case Prop::AlignContent: return alignmentText(s.alignContent);
    case Prop::JustifyContent: return alignmentText(s.justifyContent);
    case Prop::AlignItems: return alignmentText(s.alignItems);
    case Prop::JustifyItems: return alignmentText(s.justifyItems);
    case Prop::AlignSelf: return alignmentText(s.alignSelf);
    case Prop::JustifySelf: return alignmentText(s.justifySelf);
    case Prop::RowGap: return serialize(s.rowGap, "normal");
    case Prop::ColumnGap: return serialize(s.columnGap, "normal");
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::GridTemplateAreas:
    case Prop::GridAutoRows:
    case Prop::GridAutoColumns:
    case Prop::GridAutoFlow:
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd: return gridText(p, s);
    case Prop::MarginTop: return serialize(s.margin.top, "auto");
    case Prop::MarginRight: return serialize(s.margin.right, "auto");
    case Prop::MarginBottom: return serialize(s.margin.bottom, "auto");
    case Prop::MarginLeft: return serialize(s.margin.left, "auto");
    case Prop::PaddingTop: return serialize(s.padding.top, "0px");
    case Prop::PaddingRight: return serialize(s.padding.right, "0px");
    case Prop::PaddingBottom: return serialize(s.padding.bottom, "0px");
    case Prop::PaddingLeft: return serialize(s.padding.left, "0px");
    case Prop::Top: return serialize(s.inset.top, "auto");
    case Prop::Right: return serialize(s.inset.right, "auto");
    case Prop::Bottom: return serialize(s.inset.bottom, "auto");
    case Prop::Left: return serialize(s.inset.left, "auto");
    case Prop::BorderTopWidth: return side(s.border.top, 0);
    case Prop::BorderRightWidth: return side(s.border.right, 0);
    case Prop::BorderBottomWidth: return side(s.border.bottom, 0);
    case Prop::BorderLeftWidth: return side(s.border.left, 0);
    case Prop::BorderTopStyle: return side(s.border.top, 1);
    case Prop::BorderRightStyle: return side(s.border.right, 1);
    case Prop::BorderBottomStyle: return side(s.border.bottom, 1);
    case Prop::BorderLeftStyle: return side(s.border.left, 1);
    case Prop::BorderTopColor: return side(s.border.top, 2);
    case Prop::BorderRightColor: return side(s.border.right, 2);
    case Prop::BorderBottomColor: return side(s.border.bottom, 2);
    case Prop::BorderLeftColor: return side(s.border.left, 2);
    case Prop::BackgroundColor: return s.backgroundColorData ? serialize(*s.backgroundColorData) : serialize(s.backgroundColor);
    case Prop::TextDecorationLine:
      return decorationLines((s.textDecoration.underline ? 1u : 0u) | (s.textDecoration.overline ? 2u : 0u) |
                             (s.textDecoration.lineThrough ? 4u : 0u));
    case Prop::TextDecorationColor: return serialize(s.textDecoration.color);
    case Prop::VerticalAlign:
      return s.verticalAlign == VerticalAlign::Length ? serialize(s.verticalAlignLength, "0px") : keyword(p, s.verticalAlign);
    case Prop::Opacity: return serialize(static_cast<double>(s.opacity));
    case Prop::ZIndex: return s.zIndexAuto ? "auto" : std::to_string(s.zIndex);
    case Prop::Content: {
      if (!s.contentInserts) return s.content.empty() ? "normal" : quoted(s.content);
      std::string out;
      const auto add = [&](const std::string& part) { out += (out.empty() ? "" : " ") + part; };
      size_t at = 0;
      for (const ContentInsert& i : *s.contentInserts) {
        if (i.at > at) add(quoted(std::string_view(s.content).substr(at, i.at - at)));
        at = i.at;
        const std::string style = i.style == ListStyleType::Decimal ? "" : ", " + keyword(Prop::ListStyleType, i.style);
        add(i.kind == ContentInsert::Kind::Image     ? "url(" + quoted(i.name) + ")"
            : i.kind == ContentInsert::Kind::Counter ? "counter(" + escapeIdentifier(i.name) + style + ")"
                                                     : "counters(" + escapeIdentifier(i.name) + ", " + quoted(i.separator) + style + ")");
      }
      if (at < s.content.size()) add(quoted(std::string_view(s.content).substr(at)));
      return out;
    }
    default: {
      if (p == Prop::CaretColor && isInitial(s, p)) return serialize(s.color);
      if (hasTerms(p)) return serialize(termsOf(s, p), s.color);
      const Prop physical = toPhysical(p, s.direction);
      return physical == p ? "" : longhand(physical, s);
    }
  }
}

// Where an item ends if only this is said about where it starts.
std::string opposite(const std::string& line) {
  const bool isName = line != "auto" && line.find(' ') == std::string::npos && !isAsciiDigit(line[0]) &&
                      !(line[0] == '-' && line.size() > 1 && isAsciiDigit(line[1]));
  return isName ? line : "auto";
}

// The parts of a list, as text.
std::vector<std::string> layersOf(const std::string& list) {
  std::vector<std::string> out(1);
  int depth = 0;
  bool isQuoted = false;
  for (size_t i = 0; i < list.size(); ++i) {
    const char c = list[i];
    if (c == '\\' && i + 1 < list.size()) {
      out.back() += c;
      out.back() += list[++i];
      continue;
    }
    if (c == '"') isQuoted = !isQuoted;
    if (!isQuoted) depth += c == '(' ? 1 : c == ')' ? -1 : 0;
    if (c == ',' && depth == 0 && !isQuoted) {
      out.emplace_back();
      ++i;  // the space
      continue;
    }
    out.back() += c;
  }
  return out;
}

// Whether something that means an animation could be taken for a value of this property.
bool isWordOf(Prop p, const std::string& name) {
  if (name == "none") return false;
  const TokenList tokens = tokenize(name);
  Reader r(tokens.tokens);
  ParseContext context;
  Terms unused;
  return parseLayer(p, r, context, unused);
}

// Of a shorthand with layers, in which all but the first of these may be left out if
// they have their initial value.
std::string layered(Prop prop, std::span<const Prop> props, const std::vector<std::string>& values) {
  std::vector<std::vector<std::string>> all;
  for (const std::string& v : values) all.push_back(layersOf(v));
  std::string out;
  const auto indexOf = [&](Prop p) { return static_cast<size_t>(std::find(props.begin(), props.end(), p) - props.begin()); };
  const bool isBackground = prop == Prop::Background;
  const size_t first = isBackground ? 1 : 0;  // the colour is not a layer
  const size_t count = all[first].size();
  for (size_t i = first; i < all.size(); ++i) {
    if (all[i].size() != count && props[i] != Prop::AnimationComposition) return "";
  }
  for (size_t n = 0; n < count; ++n) {
    std::string one;
    const auto add = [&](const std::string& s) { one += (one.empty() ? "" : " ") + s; };
    const auto isPlain = [&](size_t i) { return all[i][n] == serialize(initialTerms(props[i])); };
    for (size_t i = first; i < props.size(); ++i) {
      const Prop p = props[i];
      if (p == Prop::AnimationComposition) continue;  // may have another number of them
      const std::string& v = all[i][n];
      switch (p) {
        case Prop::BackgroundPositionX:
        case Prop::MaskPosition: {
          const size_t size = indexOf(isBackground ? Prop::BackgroundSize : Prop::MaskSize);
          const bool hasPlace = !isPlain(i) || (isBackground && !isPlain(i + 1));
          if (hasPlace || !isPlain(size)) add(isBackground ? v + " " + all[i + 1][n] : v);
          if (!isPlain(size)) one += " / " + all[size][n];
          break;
        }
        case Prop::BackgroundPositionY:
        case Prop::BackgroundSize:
        case Prop::MaskSize:
        case Prop::BackgroundClip:
        case Prop::MaskClip: break;
        case Prop::BackgroundOrigin:
        case Prop::MaskOrigin: {
          const std::string& clip = all[i + 1][n];
          if (v == clip) {
            if (!isPlain(i) || !isPlain(i + 1)) add(v);
          } else if (clip == "no-clip" || clip == "text") {
            if (!isPlain(i)) add(v);
            add(clip);
          } else if (!isPlain(i) || !isPlain(i + 1)) {
            add(v + " " + clip);
          }
          break;
        }
        case Prop::TransitionDuration:
        case Prop::AnimationDuration:
          if (!isPlain(i) || !isPlain(indexOf(p == Prop::TransitionDuration ? Prop::TransitionDelay : Prop::AnimationDelay))) add(v);
          break;
        case Prop::AnimationName: break;
        default:
          if (!isPlain(i) || (prop == Prop::Animation && isWordOf(p, all[first][n]))) add(v);
      }
    }
    if (prop == Prop::Animation && (one.empty() || !isPlain(first))) add(all[first][n]);
    if (isBackground && n + 1 == count && all[0][0] != "rgba(0, 0, 0, 0)") add(all[0][0]);
    if (one.empty()) one = all[first][n];
    out += (n ? ", " : "") + one;
  }
  return out;
}

// Puts the values of longhands together, or returns "" if that is not possible.
template <typename Get>
std::string shorthand(Prop prop, std::span<const Prop> parts, Get get) {
  std::vector<std::string> v;
  for (const Prop p : parts) {
    v.push_back(get(p));
    if (v.back().empty()) return "";
  }
  switch (prop) {
    case Prop::Margin:
    case Prop::Padding:
    case Prop::Inset:
    case Prop::BorderWidth:
    case Prop::BorderStyle:
    case Prop::BorderColor: {
      if (v[3] != v[1]) return v[0] + " " + v[1] + " " + v[2] + " " + v[3];
      if (v[2] != v[0]) return v[0] + " " + v[1] + " " + v[2];
      return v[1] != v[0] ? v[0] + " " + v[1] : v[0];
    }
    case Prop::MarginInline:
    case Prop::MarginBlock:
    case Prop::PaddingInline:
    case Prop::PaddingBlock:
    case Prop::InsetInline:
    case Prop::InsetBlock:
    case Prop::BorderInlineWidth:
    case Prop::BorderInlineStyle:
    case Prop::BorderInlineColor:
    case Prop::BorderBlockWidth:
    case Prop::BorderBlockStyle:
    case Prop::BorderBlockColor:
    case Prop::Gap:
    case Prop::BorderSpacing:
    case Prop::PlaceContent:
    case Prop::PlaceItems:
    case Prop::PlaceSelf:
    case Prop::OverscrollBehavior:
    case Prop::Overflow: return v[0] == v[1] ? v[0] : v[0] + " " + v[1];
    case Prop::Marker: return v[0] == v[1] && v[1] == v[2] ? v[0] : "";
    case Prop::BorderTop:
    case Prop::BorderRight:
    case Prop::BorderBottom:
    case Prop::BorderLeft:
    case Prop::BorderInlineStart:
    case Prop::BorderInlineEnd: return v[0] + " " + v[1] + " " + v[2];
    case Prop::Border:
      for (size_t i = 0; i < 12; i += 4) {
        if (v[i] != v[i + 1] || v[i] != v[i + 2] || v[i] != v[i + 3]) return "";
      }
      return v[0] + " " + v[4] + " " + v[8];
    case Prop::BorderRadius: {
      // Each may have one radius for across and one for down.
      std::string text[2];
      bool isRound = true;
      for (size_t k = 0; k < 2; ++k) {
        std::string x[4];
        for (size_t i = 0; i < 4; ++i) {
          size_t at = 0;
          for (int depth = 0; at < v[i].size() && (v[i][at] != ' ' || depth > 0); ++at) depth += v[i][at] == '(' ? 1 : v[i][at] == ')' ? -1 : 0;
          x[i] = at == v[i].size() || k == 0 ? v[i].substr(0, at) : v[i].substr(at + 1);
          isRound &= at == v[i].size();
        }
        text[k] = x[3] != x[1]   ? x[0] + " " + x[1] + " " + x[2] + " " + x[3]
                  : x[2] != x[0] ? x[0] + " " + x[1] + " " + x[2]
                  : x[1] != x[0] ? x[0] + " " + x[1]
                                 : x[0];
      }
      return isRound ? text[0] : text[0] + " / " + text[1];
    }
    case Prop::BackgroundPosition: {
      const auto x = layersOf(v[0]), y = layersOf(v[1]);
      if (x.size() != y.size()) return "";
      std::string out;
      for (size_t i = 0; i < x.size(); ++i) out += (i ? ", " : "") + x[i] + " " + y[i];
      return out;
    }
    case Prop::Background:
    case Prop::Mask:
    case Prop::Transition:
    case Prop::Animation: return layered(prop, parts, v);
    case Prop::BorderImage: {
      std::string out = v[0];
      const auto isPlain = [&](size_t i) { return v[i] == serialize(initialTerms(parts[i])); };
      if (!isPlain(1) || !isPlain(2) || !isPlain(3)) {
        out += " " + v[1];
        if (!isPlain(2) || !isPlain(3)) out += " / " + v[2];
        if (!isPlain(3)) out += " / " + v[3];
      }
      return isPlain(4) ? out : out + " " + v[4];
    }
    case Prop::Outline: {  // width, style, colour
      std::string out;
      if (v[0] != "medium" && v[0] != "3px") out = v[0];
      if (v[1] != "none") out += (out.empty() ? "" : " ") + v[1];
      if (v[2] != "auto") out += (out.empty() ? "" : " ") + v[2];
      return out.empty() ? "none" : out;
    }
    case Prop::Font:  // family, size, weight, style, line height
      return (v[3] == "normal" ? "" : v[3] + " ") + (v[2] == "400" || v[2] == "normal" ? "" : v[2] + " ") + v[1] +
             (v[4] == "normal" ? "" : " / " + v[4]) + " " + v[0];
    case Prop::Display:
    case Prop::AspectRatio:
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::GridTemplateAreas:
    case Prop::GridAutoRows:
    case Prop::GridAutoColumns:
    case Prop::GridAutoFlow:
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd: return v[0];
    case Prop::GridRow:
    case Prop::GridColumn: return v[1] == opposite(v[0]) ? v[0] : v[0] + " / " + v[1];
    case Prop::GridArea: {
      size_t n = 4;
      while (n > 1 && v[n - 1] == opposite(v[n > 2 ? n - 3 : 0])) --n;
      std::string out = v[0];
      for (size_t i = 1; i < n; ++i) out += " / " + v[i];
      return out;
    }
    case Prop::Flex: return v[0] + " " + v[1] + " " + v[2];
    case Prop::FlexFlow: return v[1] == "nowrap" ? v[0] : v[0] == "row" ? v[1] : v[0] + " " + v[1];
    case Prop::ListStyle: return v[1] + (v[2] == "none" ? "" : " " + v[2]) + " " + v[0];
    case Prop::TextDecoration: {  // lines, colour, style, thickness
      std::string out = v[0];
      if (v[3] != "auto") out += " " + v[3];
      if (v[2] != "solid") out += " " + v[2];
      return v[1] == "currentcolor" ? out : out + " " + v[1];
    }
    default: return hasTerms(prop) ? v[0] : "";
  }
}

std::string_view unitName(Unit u) {
  switch (u) {
    case Unit::Number: return "";
    case Unit::Px: return "px";
    case Unit::Percent: return "%";
    case Unit::Em: return "em";
    case Unit::Rem: return "rem";
    case Unit::Vw: return "vw";
    case Unit::Vh: return "vh";
    case Unit::Vmin: return "vmin";
    case Unit::Vmax: return "vmax";
    case Unit::Deg: return "deg";
    case Unit::Ms: return "ms";
  }
  return "";
}

// What one longhand got from a shorthand.
std::string specified(const Declaration& d) {
  constexpr std::string_view kWide[] = {"", "inherit", "initial", "unset", "revert", "revert-layer"};
  if (d.wide != Wide::None) return std::string(kWide[static_cast<size_t>(d.wide)]);
  if (d.raw) return "";  // only known when it is used
  switch (d.value.kind) {
    case Value::Kind::Numeric: return serialize(d.value.number) + std::string(unitName(d.value.unit));
    case Value::Kind::Color: return colorText(d.value);
    case Value::Kind::CurrentColor: return "currentcolor";
    case Value::Kind::Terms: return serialize(*d.value.data->terms);
    default: break;
  }
  const std::string_view name = keywordName(d.prop, d.value.keyword);
  if (d.value.kind == Value::Kind::Keyword && !name.empty()) return std::string(name);
  ComputedStyle style = initialStyle();
  ComputeContext context;
  applyValue(toPhysical(d.prop, Direction::Ltr), d.value, context, style);
  return serialize(toPhysical(d.prop, Direction::Ltr), style);
}

std::string_view sourceOf(const TokenList& list, Tokens tokens) {
  const std::string_view source = list.texts[0]->source;
  const Token* const end = &tokens.back() + 1;
  const bool isLast = end == list.tokens.data() + list.tokens.size();
  const size_t to = isLast ? source.size() : end->start;
  std::string_view s = source.substr(tokens.front().start, std::max<size_t>(to, tokens.front().start) - tokens.front().start);
  while (!s.empty() && dom::isHtmlSpace(s.back())) s.remove_suffix(1);
  return s;
}

// Whether nothing is missing where the text ends: a bracket, a quote, or what comes after a backslash.
bool isWhole(const TokenList& list, Tokens tokens) {
  const std::string& source = list.texts[0]->source;
  const Token& last = tokens.back();
  const Token* const next = &last + 1;
  if (next != list.tokens.data() + list.tokens.size() && next->start < source.size()) return true;
  if (last.isClose() && last.start >= source.size()) return false;
  const std::string_view text = sourceOf(list, tokens);
  if (text.ends_with('\\') || text.find("/*") != std::string_view::npos) return false;
  if (last.is(TokenType::String)) return source.size() > last.start + 1 && text.back() == source[last.start];
  return !(last.is(TokenType::Url) || last.is(TokenType::BadUrl)) || text.back() == ')';
}

// The value as it was written, but always in the same way.
std::string normalized(const TokenList& list, Tokens tokens, Prop prop, const std::vector<Declaration>& parsed) {
  if (tokens.empty()) return "";
  if (prop == Prop::Custom || std::any_of(parsed.begin(), parsed.end(), [](const Declaration& d) { return d.raw != nullptr; })) {
    return sourceText(list, tokens);
  }
  const bool hasLengths = std::any_of(parsed.begin(), parsed.end(), [](const Declaration& d) {
    return d.value.kind == Value::Kind::Numeric && d.value.unit == Unit::Px && d.value.number == 0;
  });
  const bool keepsCase = prop == Prop::FontFamily || prop == Prop::Font;
  // A percentage is a number: opacity is written as the number that it is.
  if (prop == Prop::Opacity && tokens.size() == 1 && parsed.size() == 1 && parsed[0].value.kind == Value::Kind::Numeric &&
      (tokens[0].is(TokenType::Number) || tokens[0].is(TokenType::Percentage))) {
    return serialize(parsed[0].value.number);
  }
  std::string out;
  ParseContext context;
  context.text = list.texts[0];
  for (Reader r(tokens); !r.done();) {
    const Token& t = *r.peek();
    std::string piece;
    Value color;
    Reader inner(r.current());
    if ((t.is(TokenType::Hash) || t.is(TokenType::Function)) && parseColor(inner, context, color) && color.kind == Value::Kind::Color) {
      piece = colorText(color);
    } else if (t.is(TokenType::Ident)) {
      piece = keepsCase ? std::string(t.text) : toAsciiLower(t.text);
    } else if (t.is(TokenType::Dimension)) {
      piece = serialize(t.number) + toAsciiLower(t.text);
    } else if (t.is(TokenType::Percentage)) {
      piece = serialize(t.number) + "%";
    } else if (t.is(TokenType::Number)) {
      piece = serialize(t.number) + (t.number == 0 && hasLengths ? "px" : "");
    } else if (t.is(TokenType::String)) {
      piece = quoted(t.text);
    } else if (t.is(TokenType::Url)) {
      piece = "url(" + quoted(t.text) + ")";
    } else {
      piece = sourceOf(list, r.current());
    }
    if (!out.empty() && !t.is(TokenType::Comma)) out += ' ';
    out += piece;
    r.next();
  }
  return out;
}

// Names that mean exactly the same as a newer one, which is then the one that is written.
bool isOldName(std::string_view name) {
  return (name.starts_with("-webkit-") && name != "-webkit-box-orient" && !name.ends_with("-spacing") && name != "-webkit-line-clamp" && name != "-webkit-text-fill-color") || name.starts_with("-moz-") || name.starts_with("-ms-") || (name.starts_with("grid-") && name.ends_with("gap")) || name == "word-wrap";
}

// Whether a shorthand is put together from its parts again, rather than kept as it was written.
bool isRewritten(Prop p) {
  switch (p) {
    case Prop::Margin:
    case Prop::Padding:
    case Prop::Inset:
    case Prop::BorderWidth:
    case Prop::BorderStyle:
    case Prop::MarginInline:
    case Prop::MarginBlock:
    case Prop::PaddingInline:
    case Prop::PaddingBlock:
    case Prop::InsetInline:
    case Prop::InsetBlock:
    case Prop::OverscrollBehavior:
    case Prop::Overflow:
    case Prop::Display:
    case Prop::AspectRatio:
    case Prop::BorderSpacing:
    case Prop::Flex:
    case Prop::FlexFlow:
    case Prop::Gap:
    case Prop::GridTemplateAreas:
    case Prop::GridAutoFlow:
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd:
    case Prop::GridArea:
    case Prop::GridRow:
    case Prop::GridColumn:
    case Prop::PlaceContent:
    case Prop::PlaceItems:
    case Prop::PlaceSelf:
    case Prop::Background:
    case Prop::BackgroundPosition:
    case Prop::Mask:
    case Prop::BorderImage:
    case Prop::BorderRadius:
    case Prop::Outline:
    case Prop::Transition:
    case Prop::Animation:
    case Prop::TextDecorationLine:
    case Prop::TextDecoration: return true;
    default: return hasTerms(p);
  }
}

bool parseEntry(std::string_view name, const TokenList& list, Tokens value, InlineStyle::Entry& out) {
  const auto prop = propertyFromName(name);
  if (!prop) return false;
  ParseContext context;
  context.text = list.texts[0];
  DeclarationBlock block;
  if (!parseDeclaration(name, value, context, block) || block.list.empty()) return false;
  value = trimSpace(value);
  out.isImportant = block.hasImportant;
  if (out.isImportant) {
    // Without "!important".
    value = trimSpace(value.first(value.size() - 1));
    value = trimSpace(value.first(value.size() - 1));
  }
  out.name = *prop == Prop::Custom ? std::string(name) : toAsciiLower(name);
  if (isOldName(out.name)) out.name = nameOf(*prop);
  out.prop = *prop;
  out.parsed = std::move(block.list);
  out.value = normalized(list, value, *prop, out.parsed);
  if (isRewritten(*prop) && std::none_of(out.parsed.begin(), out.parsed.end(),
                                         [](const Declaration& d) { return d.raw || d.wide != Wide::None; })) {
    const std::string parts = shorthand(*prop, longhandsOf(*prop), [&](Prop p) {
      for (const Declaration& d : out.parsed) {
        if (d.prop == p) return specified(d);
      }
      return std::string();
    });
    if (!parts.empty()) out.value = parts;
  }
  return true;
}

bool sets(const InlineStyle::Entry& e, Prop longhand) {
  const auto all = longhandsOf(e.prop);
  return std::find(all.begin(), all.end(), longhand) != all.end();
}

}  // namespace

std::string serialize(double number) {
  if (!std::isfinite(number)) return "0";
  char out[64];
  // Six digits, of which none are left out before the point.
  int places = 6;
  for (double n = std::abs(number); n >= 1 && places > 0; n /= 10) --places;
  std::snprintf(out, sizeof out, "%.*f", places, number);
  std::string s = out;
  while (places > 0 && s.ends_with('0')) s.pop_back();
  if (s.ends_with('.')) s.pop_back();
  return s == "-0" ? "0" : s;
}

std::string serialize(const Length& l, std::string_view automatic) {
  if (l.intrinsic != Intrinsic::None) return std::string(keywordName(Prop::FlexBasis, static_cast<uint8_t>(l.intrinsic)));
  if (l.isAuto) return std::string(automatic);
  if (l.percent == 0) return pixels(l.px);
  if (l.px == 0) return serialize(static_cast<double>(l.percent)) + "%";
  return "calc(" + serialize(static_cast<double>(l.percent)) + "% " + (l.px < 0 ? "- " : "+ ") + pixels(std::abs(l.px)) + ")";
}

std::string serialize(const ColorData& d) {
  using Space = ColorData::Space;
  const auto channel = [&](int i) { return d.none >> i & 1 ? std::string("none") : serialize(d.c[i]); };
  std::string name, args;
  switch (d.space) {
    case Space::Srgb: name = "srgb"; break;
    case Space::SrgbLinear: name = "srgb-linear"; break;
    case Space::DisplayP3: name = "display-p3"; break;
    case Space::DisplayP3Linear: name = "display-p3-linear"; break;
    case Space::A98Rgb: name = "a98-rgb"; break;
    case Space::Rec2020: name = "rec2020"; break;
    case Space::ProPhotoRgb: name = "prophoto-rgb"; break;
    case Space::XyzD50: name = "xyz-d50"; break;
    case Space::XyzD65: name = "xyz-d65"; break;
    case Space::Hsl: name = "hsl"; break;
    case Space::Hwb: name = "hwb"; break;
    case Space::Lab: name = "lab"; break;
    case Space::Lch: name = "lch"; break;
    case Space::Oklab: name = "oklab"; break;
    case Space::Oklch: name = "oklch"; break;
  }
  const bool color = d.space <= Space::XyzD65;
  const bool percent = d.space == Space::Hsl || d.space == Space::Hwb;
  for (int i = 0; i < 3; ++i) {
    args += (i ? " " : "") + channel(i);
    if (percent && i > 0 && !(d.none >> i & 1)) args += "%";
  }
  if (d.none & 8) {
    args += " / none";
  } else if (d.alpha != 1) {
    args += " / " + serialize(d.alpha);
  }
  return (color ? "color(" + name + " " : name + "(") + args + ")";
}

std::string serialize(gfx::Color c) {
  const std::string rgb = std::to_string(c.r) + ", " + std::to_string(c.g) + ", " + std::to_string(c.b);
  if (c.a == 255) return "rgb(" + rgb + ")";
  // Two digits if they are enough to give the same value.
  double alpha = std::round(c.a / 2.55) / 100;
  if (std::lround(alpha * 255) != c.a) alpha = std::round(c.a / 0.255) / 1000;
  return "rgba(" + rgb + ", " + serialize(alpha) + ")";
}

std::string serialize(Prop prop, const ComputedStyle& style) {
  const auto parts = longhandsOf(prop);
  if (parts.size() == 1) return longhand(parts[0], style);
  if (prop == Prop::Grid || prop == Prop::GridTemplate) return gridText(prop, style);
  return shorthand(prop, parts, [&](Prop p) { return longhand(p, style); });
}

std::string serialize(const Declaration& d) { return specified(d); }

std::string sourceText(const TokenList& list, Tokens tokens) {
  if (tokens.empty()) return "";
  return isWhole(list, tokens) ? std::string(sourceOf(list, tokens)) : serializeTokens(trimSpace(tokens));
}

std::string serializeTokens(Tokens tokens) {
  // Whether these would become something else without a comment between them.
  const auto merges = [](const Token& a, const Token& b) {
    using T = TokenType;
    const bool isNumeric = b.is(T::Number) || b.is(T::Percentage) || b.is(T::Dimension);
    const bool isWord = b.is(T::Ident) || b.is(T::Function) || b.is(T::Url) || b.is(T::BadUrl);
    switch (a.type) {
      case T::Ident: return isWord || isNumeric || b.isDelim('-') || b.is(T::Cdc) || b.is(T::OpenParen);
      case T::AtKeyword:
      case T::Hash:
      case T::Dimension: return isWord || isNumeric || b.isDelim('-') || b.is(T::Cdc);
      case T::Number: return isWord || isNumeric || b.isDelim('%');
      case T::Delim:
        switch (a.delim) {
          case '#':
          case '-': return isWord || isNumeric || b.isDelim('-');
          case '@': return isWord || b.isDelim('-');
          case '.':
          case '+': return isNumeric;
          case '/': return b.isDelim('*');
          default: return false;
        }
      default: return false;
    }
  };
  const auto number = [](const Token& t) {
    char text[40];
    const auto end = std::to_chars(std::begin(text), std::end(text), t.number).ptr;
    return (t.hasSign && t.number >= 0 ? "+" : "") + std::string(text, end);
  };
  std::string out;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const Token& t = tokens[i];
    if (i > 0 && merges(tokens[i - 1], t)) out += "/**/";
    const std::string text(t.text);
    switch (t.type) {
      case TokenType::Ident: out += escapeIdentifier(text); break;
      case TokenType::Function: out += escapeIdentifier(text) + "("; break;
      case TokenType::AtKeyword: out += "@" + escapeIdentifier(text); break;
      case TokenType::Hash: out += "#" + (t.isId ? escapeIdentifier(text) : text); break;
      case TokenType::BadString:
      case TokenType::String: out += quoted(text); break;
      case TokenType::BadUrl:
      case TokenType::Url: out += "url(" + quoted(text) + ")"; break;
      case TokenType::Delim: out += t.delim; break;
      case TokenType::Number: out += number(t); break;
      case TokenType::Percentage: out += number(t) + "%"; break;
      case TokenType::Dimension: out += number(t) + escapeIdentifier(text); break;
      case TokenType::Whitespace: out += ' '; break;
      case TokenType::Cdo: out += "<!--"; break;
      case TokenType::Cdc: out += "-->"; break;
      case TokenType::Colon: out += ':'; break;
      case TokenType::Semicolon: out += ';'; break;
      case TokenType::Comma: out += ','; break;
      case TokenType::OpenSquare: out += '['; break;
      case TokenType::CloseSquare: out += ']'; break;
      case TokenType::OpenParen: out += '('; break;
      case TokenType::CloseParen: out += ')'; break;
      case TokenType::OpenCurly: out += '{'; break;
      case TokenType::CloseCurly: out += '}'; break;
    }
  }
  return out;
}

InlineStyle InlineStyle::parse(std::string_view source) {
  InlineStyle out;
  const TokenList list = tokenize(source);
  const Tokens tokens = list.tokens;
  for (size_t i = 0; i < tokens.size();) {
    size_t end = i;
    while (end < tokens.size() && !tokens[end].is(TokenType::Semicolon)) end += tokens[end].skip;
    const Tokens declaration = trimSpace(tokens.subspan(i, end - i));
    i = end + 1;
    if (declaration.empty() || !declaration[0].is(TokenType::Ident)) continue;
    size_t colon = 1;
    while (colon < declaration.size() && declaration[colon].is(TokenType::Whitespace)) ++colon;
    if (colon >= declaration.size() || !declaration[colon].is(TokenType::Colon)) continue;
    Entry e;
    if (!parseEntry(declaration[0].text, list, declaration.subspan(colon + 1), e)) continue;
    // Later ones win, unless they are less important.
    const auto same = std::find_if(out.entries_.begin(), out.entries_.end(), [&](const Entry& o) { return o.name == e.name; });
    if (same != out.entries_.end()) {
      if (same->isImportant && !e.isImportant) continue;
      out.entries_.erase(same);
    }
    out.entries_.push_back(std::move(e));
  }
  return out;
}

std::string InlineStyle::text() const {
  std::string out;
  for (const Entry& e : entries_) {
    out += (out.empty() ? "" : " ") + e.name + ": " + e.value + (e.isImportant ? " !important" : "") + ";";
  }
  return out;
}

std::string InlineStyle::get(std::string_view name) const {
  const auto prop = propertyFromName(name);
  if (!prop) return "";
  if (*prop == Prop::Custom) {
    for (const Entry& e : entries_) {
      if (e.name == name) return e.value;
    }
    return "";
  }
  const auto find = [&](Prop p) {
    const Entry* found = nullptr;
    for (const Entry& e : entries_) {
      if (sets(e, p) && (!found || e.isImportant || !found->isImportant)) found = &e;
    }
    return found;
  };
  const auto one = [&](Prop p) -> std::string {
    const Entry* e = find(p);
    if (!e) return "";
    if (e->prop == p) return e->value;
    for (const Declaration& d : e->parsed) {
      if (d.prop == p) return specified(d);
    }
    return "";
  };
  const auto parts = longhandsOf(*prop);
  if (parts.size() == 1) return one(parts[0]);
  // As it was written, if nothing else has changed a part of it.
  const Entry* first = find(parts[0]);
  if (first && first->prop == *prop && std::all_of(parts.begin(), parts.end(), [&](Prop p) { return find(p) == first; })) return first->value;
  return shorthand(*prop, parts, one);
}

bool InlineStyle::isImportant(std::string_view name) const {
  const auto prop = propertyFromName(name);
  if (!prop) return false;
  if (*prop == Prop::Custom) {
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.name == name && e.isImportant; });
  }
  const auto parts = longhandsOf(*prop);
  return std::all_of(parts.begin(), parts.end(), [&](Prop p) {
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.isImportant && sets(e, p); });
  });
}

bool InlineStyle::set(std::string_view name, std::string_view value, bool isImportant) {
  const TokenList list = tokenize(value);
  Entry e;
  if (std::any_of(list.tokens.begin(), list.tokens.end(), [](const Token& t) { return t.isDelim('!'); })) return false;
  if (!parseEntry(name, list, list.tokens, e)) return false;
  e.isImportant = isImportant;
  for (Declaration& d : e.parsed) d.important = isImportant;
  // In the same place, if it is the same property and nothing after it matters.
  for (Entry& o : entries_) {
    if (o.name != e.name) continue;
    const bool isOverridden = &o != &entries_.back() && longhandsOf(o.prop).size() > 1;
    if (isOverridden) break;
    if (o.value == e.value && o.isImportant == e.isImportant) return false;
    o = std::move(e);
    return true;
  }
  remove(name);
  entries_.push_back(std::move(e));
  return true;
}

bool InlineStyle::remove(std::string_view name) {
  const auto prop = propertyFromName(name);
  if (!prop) return false;
  if (*prop == Prop::Custom) return std::erase_if(entries_, [&](const Entry& e) { return e.name == name; }) > 0;
  const auto gone = longhandsOf(*prop);
  const auto isGone = [&](Prop p) { return std::find(gone.begin(), gone.end(), p) != gone.end(); };
  std::vector<Entry> kept;
  bool hasChanged = false;
  for (Entry& e : entries_) {
    const auto parts = longhandsOf(e.prop);
    if (e.prop == Prop::Custom || std::none_of(parts.begin(), parts.end(), isGone)) {
      kept.push_back(std::move(e));
      continue;
    }
    hasChanged = true;
    // What is left of a shorthand becomes several declarations.
    for (const Declaration& d : e.parsed) {
      if (isGone(d.prop)) continue;
      const std::string text = specified(d);
      if (!text.empty()) kept.push_back({std::string(nameOf(d.prop)), d.prop, text, e.isImportant, {d}});
    }
  }
  entries_ = std::move(kept);
  return hasChanged;
}

std::vector<std::string> InlineStyle::names() const {
  std::vector<std::string> out;
  for (const Entry& e : entries_) {
    if (e.prop == Prop::Custom) {
      out.push_back(e.name);
      continue;
    }
    for (const Prop p : longhandsOf(e.prop)) {
      const std::string name(nameOf(p));
      if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    }
  }
  return out;
}

std::string escapeIdentifier(const std::string& text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    const auto byte = static_cast<unsigned char>(ch);
    const bool isDigit = isAsciiDigit(ch);
    if (ch == 0) {
      out += "\xEF\xBF\xBD";
    } else if (byte < 0x20 || byte == 0x7F || (isDigit && (i == 0 || (i == 1 && text[0] == '-')))) {
      char buffer[8];
      std::snprintf(buffer, sizeof buffer, "\\%x ", byte);
      out += buffer;
    } else if (byte >= 0x80 || isDigit || ch == '_' || (ch == '-' && !(i == 0 && text.size() == 1)) || isAsciiAlnum(ch)) {
      out += ch;
    } else {
      out += '\\';
      out += ch;
    }
  }
  return out;
}

}  // namespace twb::css
