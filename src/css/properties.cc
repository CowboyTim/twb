#include "css/properties.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <unordered_map>

#include "base/strings.h"
#include "css/grid_values.h"
#include "css/variables.h"

namespace twb::css {
namespace {

constexpr size_t kMaxFamilies = 64;
constexpr size_t kMaxFamilyName = 1024;
constexpr size_t kMaxContent = size_t{1} << 16;

struct Named {
  std::string_view name;
  Prop prop;
};
constexpr Named kNames[] = {
#define X(name, css, inherited) {css, Prop::name},
    TWB_CSS_LONGHANDS(X)
#undef X
    {"margin-inline-start", Prop::MarginInlineStart},
    {"margin-inline-end", Prop::MarginInlineEnd},
    {"padding-inline-start", Prop::PaddingInlineStart},
    {"padding-inline-end", Prop::PaddingInlineEnd},
    {"inset-inline-start", Prop::InsetInlineStart},
    {"inset-inline-end", Prop::InsetInlineEnd},
    {"border-inline-start-width", Prop::BorderInlineStartWidth},
    {"border-inline-end-width", Prop::BorderInlineEndWidth},
    {"border-inline-start-style", Prop::BorderInlineStartStyle},
    {"border-inline-end-style", Prop::BorderInlineEndStyle},
    {"border-inline-start-color", Prop::BorderInlineStartColor},
    {"border-inline-end-color", Prop::BorderInlineEndColor},
    {"border-start-start-radius", Prop::RadiusStartStart},
    {"border-start-end-radius", Prop::RadiusStartEnd},
    {"border-end-end-radius", Prop::RadiusEndEnd},
    {"border-end-start-radius", Prop::RadiusEndStart},
    {"all", Prop::All},
    {"margin", Prop::Margin},
    {"margin-inline", Prop::MarginInline},
    {"margin-block", Prop::MarginBlock},
    {"padding", Prop::Padding},
    {"padding-inline", Prop::PaddingInline},
    {"padding-block", Prop::PaddingBlock},
    {"inset", Prop::Inset},
    {"inset-inline", Prop::InsetInline},
    {"inset-block", Prop::InsetBlock},
    {"border", Prop::Border},
    {"border-top", Prop::BorderTop},
    {"border-right", Prop::BorderRight},
    {"border-bottom", Prop::BorderBottom},
    {"border-left", Prop::BorderLeft},
    {"border-inline", Prop::BorderInline},
    {"border-block", Prop::BorderBlock},
    {"border-inline-start", Prop::BorderInlineStart},
    {"border-inline-end", Prop::BorderInlineEnd},
    {"border-width", Prop::BorderWidth},
    {"border-style", Prop::BorderStyle},
    {"border-color", Prop::BorderColor},
    {"border-inline-width", Prop::BorderInlineWidth},
    {"border-inline-style", Prop::BorderInlineStyle},
    {"border-inline-color", Prop::BorderInlineColor},
    {"border-block-width", Prop::BorderBlockWidth},
    {"border-block-style", Prop::BorderBlockStyle},
    {"border-block-color", Prop::BorderBlockColor},
    {"border-radius", Prop::BorderRadius},
    {"border-spacing", Prop::BorderSpacing},
    {"flex", Prop::Flex},
    {"flex-flow", Prop::FlexFlow},
    {"gap", Prop::Gap},
    {"place-content", Prop::PlaceContent},
    {"place-items", Prop::PlaceItems},
    {"place-self", Prop::PlaceSelf},
    {"grid", Prop::Grid},
    {"grid-template", Prop::GridTemplate},
    {"grid-area", Prop::GridArea},
    {"grid-row", Prop::GridRow},
    {"grid-column", Prop::GridColumn},
    {"background", Prop::Background},
    {"font", Prop::Font},
    {"list-style", Prop::ListStyle},
    {"text-decoration", Prop::TextDecoration},
    {"overflow", Prop::Overflow},
    // Text is always horizontal, so the block axis is known.
    {"margin-block-start", Prop::MarginTop},
    {"margin-block-end", Prop::MarginBottom},
    {"padding-block-start", Prop::PaddingTop},
    {"padding-block-end", Prop::PaddingBottom},
    {"inset-block-start", Prop::Top},
    {"inset-block-end", Prop::Bottom},
    {"border-block-start", Prop::BorderTop},
    {"border-block-end", Prop::BorderBottom},
    {"border-block-start-width", Prop::BorderTopWidth},
    {"border-block-end-width", Prop::BorderBottomWidth},
    {"border-block-start-style", Prop::BorderTopStyle},
    {"border-block-end-style", Prop::BorderBottomStyle},
    {"border-block-start-color", Prop::BorderTopColor},
    {"border-block-end-color", Prop::BorderBottomColor},
    {"inline-size", Prop::Width},
    {"block-size", Prop::Height},
    {"min-inline-size", Prop::MinWidth},
    {"min-block-size", Prop::MinHeight},
    {"max-inline-size", Prop::MaxWidth},
    {"max-block-size", Prop::MaxHeight},
    {"overflow-inline", Prop::OverflowX},
    {"overflow-block", Prop::OverflowY},
    // Other names for the same thing.
    {"word-wrap", Prop::OverflowWrap},
    {"-moz-tab-size", Prop::TabSize},
    {"-webkit-box-sizing", Prop::BoxSizing},
    {"-moz-box-sizing", Prop::BoxSizing},
    {"-webkit-appearance", Prop::Appearance},
    {"-moz-appearance", Prop::Appearance},
    {"-webkit-border-radius", Prop::BorderRadius},
    {"-moz-border-radius", Prop::BorderRadius},
    {"-webkit-opacity", Prop::Opacity},
    {"grid-gap", Prop::Gap},
    {"grid-row-gap", Prop::RowGap},
    {"grid-column-gap", Prop::ColumnGap},
    {"-webkit-flex", Prop::Flex},
    {"-webkit-flex-flow", Prop::FlexFlow},
    {"-webkit-flex-direction", Prop::FlexDirection},
    {"-webkit-flex-wrap", Prop::FlexWrap},
    {"-webkit-flex-grow", Prop::FlexGrow},
    {"-webkit-flex-shrink", Prop::FlexShrink},
    {"-webkit-flex-basis", Prop::FlexBasis},
    {"-webkit-order", Prop::Order},
    {"-webkit-align-content", Prop::AlignContent},
    {"-webkit-justify-content", Prop::JustifyContent},
    {"-webkit-align-items", Prop::AlignItems},
    {"-webkit-align-self", Prop::AlignSelf},
    // From before there was flexbox. Goes with display: -webkit-box, which is a flex container here.
    {"-webkit-box-orient", Prop::FlexDirection},
};

struct Keyword {
  std::string_view name;
  uint8_t value;
};
template <typename E>
constexpr Keyword kw(std::string_view name, E value) {
  return {name, static_cast<uint8_t>(value)};
}

// text-align values that do more than set TextAlign.
constexpr uint8_t kAlignBlocks = 16;  // plus the TextAlign
constexpr uint8_t kMatchParent = 32;
constexpr uint8_t kCenterUnlessSet = 33;  // for <th>

constexpr uint8_t kLarger = 8, kSmaller = 9;
constexpr uint8_t kBolder = 1, kLighter = 2;
constexpr uint8_t kContentNone = 1;

constexpr Keyword kDirection[] = {kw("ltr", Direction::Ltr), kw("rtl", Direction::Rtl)};
constexpr Keyword kFontSize[] = {{"xx-small", 0}, {"x-small", 1},  {"small", 2},
                                 {"medium", 3},   {"large", 4},    {"x-large", 5},
                                 {"xx-large", 6}, {"xxx-large", 7}, {"larger", kLarger},
                                 {"smaller", kSmaller}};
constexpr Keyword kFontWeight[] = {{"bolder", kBolder}, {"lighter", kLighter}};
constexpr Keyword kTextAlign[] = {
    kw("start", TextAlign::Start),
    kw("end", TextAlign::End),
    kw("left", TextAlign::Left),
    kw("right", TextAlign::Right),
    kw("center", TextAlign::Center),
    kw("justify", TextAlign::Justify),
    {"-webkit-left", kAlignBlocks + static_cast<uint8_t>(TextAlign::Left)},
    {"-webkit-right", kAlignBlocks + static_cast<uint8_t>(TextAlign::Right)},
    {"-webkit-center", kAlignBlocks + static_cast<uint8_t>(TextAlign::Center)},
    {"-moz-center", kAlignBlocks + static_cast<uint8_t>(TextAlign::Center)},
    {"match-parent", kMatchParent},
    {"-webkit-match-parent", kMatchParent}};
constexpr Keyword kTextTransform[] = {
    kw("none", TextTransform::None), kw("uppercase", TextTransform::Uppercase),
    kw("lowercase", TextTransform::Lowercase), kw("capitalize", TextTransform::Capitalize)};
constexpr Keyword kWhiteSpace[] = {
    kw("normal", WhiteSpace::Normal),      kw("nowrap", WhiteSpace::Nowrap),
    kw("pre", WhiteSpace::Pre),            kw("pre-wrap", WhiteSpace::PreWrap),
    kw("pre-line", WhiteSpace::PreLine),   kw("break-spaces", WhiteSpace::BreakSpaces),
    kw("-moz-pre-wrap", WhiteSpace::PreWrap)};
constexpr Keyword kOverflowWrap[] = {kw("normal", OverflowWrap::Normal),
                                     kw("break-word", OverflowWrap::BreakWord),
                                     kw("anywhere", OverflowWrap::Anywhere)};
constexpr Keyword kWordBreak[] = {kw("normal", WordBreak::Normal),
                                  kw("break-all", WordBreak::BreakAll),
                                  kw("keep-all", WordBreak::KeepAll)};
constexpr Keyword kVisibility[] = {kw("visible", Visibility::Visible),
                                   kw("hidden", Visibility::Hidden),
                                   kw("collapse", Visibility::Collapse)};
constexpr Keyword kListStyleType[] = {
    kw("none", ListStyleType::None),
    kw("disc", ListStyleType::Disc),
    kw("circle", ListStyleType::Circle),
    kw("square", ListStyleType::Square),
    kw("decimal", ListStyleType::Decimal),
    kw("decimal-leading-zero", ListStyleType::DecimalLeadingZero),
    kw("lower-alpha", ListStyleType::LowerAlpha),
    kw("lower-latin", ListStyleType::LowerAlpha),
    kw("upper-alpha", ListStyleType::UpperAlpha),
    kw("upper-latin", ListStyleType::UpperAlpha),
    kw("lower-roman", ListStyleType::LowerRoman),
    kw("upper-roman", ListStyleType::UpperRoman),
    kw("disclosure-open", ListStyleType::Disc),
    kw("disclosure-closed", ListStyleType::Disc)};
constexpr Keyword kListStylePosition[] = {kw("outside", ListStylePosition::Outside),
                                          kw("inside", ListStylePosition::Inside)};
constexpr Keyword kCursor[] = {
    kw("auto", Cursor::Auto),
    kw("default", Cursor::Default),
    kw("pointer", Cursor::Pointer),
    kw("text", Cursor::Text),
#define X(name) kw(name, Cursor::Other)
    X("none"), X("context-menu"), X("help"), X("progress"), X("wait"), X("cell"), X("crosshair"),
    X("vertical-text"), X("alias"), X("copy"), X("move"), X("no-drop"), X("not-allowed"),
    X("grab"), X("grabbing"), X("-webkit-grab"), X("-webkit-grabbing"), X("e-resize"),
    X("n-resize"), X("ne-resize"), X("nw-resize"), X("s-resize"), X("se-resize"), X("sw-resize"),
    X("w-resize"), X("ew-resize"), X("ns-resize"), X("nesw-resize"), X("nwse-resize"),
    X("col-resize"), X("row-resize"), X("all-scroll"), X("zoom-in"), X("zoom-out")
#undef X
};
constexpr Keyword kDisplay[] = {
    kw("none", Display::None),
    kw("contents", Display::Contents),
    kw("inline", Display::Inline),
    kw("block", Display::Block),
    kw("inline-block", Display::InlineBlock),
    kw("list-item", Display::ListItem),
    kw("flow-root", Display::FlowRoot),
    kw("flex", Display::Flex),
    kw("inline-flex", Display::InlineFlex),
    kw("grid", Display::Grid),
    kw("inline-grid", Display::InlineGrid),
    kw("table", Display::Table),
    kw("inline-table", Display::InlineTable),
    kw("table-row-group", Display::TableRowGroup),
    kw("table-header-group", Display::TableHeaderGroup),
    kw("table-footer-group", Display::TableFooterGroup),
    kw("table-row", Display::TableRow),
    kw("table-cell", Display::TableCell),
    kw("table-column-group", Display::TableColumnGroup),
    kw("table-column", Display::TableColumn),
    kw("table-caption", Display::TableCaption),
    kw("-webkit-flex", Display::Flex),
    kw("-webkit-inline-flex", Display::InlineFlex),
    kw("-webkit-box", Display::Flex),
    kw("-webkit-inline-box", Display::InlineFlex)};
constexpr Keyword kPosition[] = {
    kw("static", Position::Static), kw("relative", Position::Relative),
    kw("absolute", Position::Absolute), kw("fixed", Position::Fixed),
    kw("sticky", Position::Sticky), kw("-webkit-sticky", Position::Sticky)};
constexpr Keyword kFloat[] = {kw("none", Float::None), kw("left", Float::Left),
                              kw("right", Float::Right)};
constexpr Keyword kClear[] = {kw("none", Clear::None), kw("left", Clear::Left),
                              kw("right", Clear::Right), kw("both", Clear::Both)};
constexpr Keyword kBoxSizing[] = {kw("content-box", BoxSizing::ContentBox),
                                  kw("border-box", BoxSizing::BorderBox)};
// The names of single controls are old, and mean the same as auto.
constexpr Keyword kAppearance[] = {kw("auto", Appearance::Auto),          kw("none", Appearance::None),
                                   kw("button", Appearance::Auto),        kw("textfield", Appearance::Auto),
                                   kw("textarea", Appearance::Auto),      kw("searchfield", Appearance::Auto),
                                   kw("checkbox", Appearance::Auto),      kw("radio", Appearance::Auto),
                                   kw("menulist", Appearance::Auto),      kw("menulist-button", Appearance::Auto),
                                   kw("listbox", Appearance::Auto),       kw("meter", Appearance::Auto),
                                   kw("progress-bar", Appearance::Auto)};
constexpr Keyword kOverflow[] = {
    kw("visible", Overflow::Visible), kw("hidden", Overflow::Hidden), kw("clip", Overflow::Clip),
    kw("scroll", Overflow::Scroll), kw("auto", Overflow::Auto), kw("overlay", Overflow::Auto)};
constexpr Keyword kBorderStyle[] = {
    kw("none", BorderStyle::None),     kw("hidden", BorderStyle::Hidden),
    kw("solid", BorderStyle::Solid),   kw("dashed", BorderStyle::Dashed),
    kw("dotted", BorderStyle::Dotted), kw("double", BorderStyle::Double),
    kw("groove", BorderStyle::Groove), kw("ridge", BorderStyle::Ridge),
    kw("inset", BorderStyle::Inset),   kw("outset", BorderStyle::Outset)};
constexpr Keyword kVerticalAlign[] = {
    kw("baseline", VerticalAlign::Baseline), kw("sub", VerticalAlign::Sub),
    kw("super", VerticalAlign::Super),       kw("top", VerticalAlign::Top),
    kw("text-top", VerticalAlign::TextTop),  kw("middle", VerticalAlign::Middle),
    kw("bottom", VerticalAlign::Bottom),     kw("text-bottom", VerticalAlign::TextBottom)};
// The names that were there before are taken, but not listed first, so they are not written.
constexpr Keyword kSize[] = {{"auto", 0},
                             kw("min-content", Intrinsic::MinContent),
                             kw("max-content", Intrinsic::MaxContent),
                             kw("fit-content", Intrinsic::FitContent),
                             kw("stretch", Intrinsic::Stretch),
                             kw("-moz-min-content", Intrinsic::MinContent),
                             kw("-webkit-min-content", Intrinsic::MinContent),
                             kw("-moz-max-content", Intrinsic::MaxContent),
                             kw("-webkit-max-content", Intrinsic::MaxContent),
                             kw("-moz-fit-content", Intrinsic::FitContent),
                             kw("-webkit-fit-content", Intrinsic::FitContent),
                             kw("-moz-available", Intrinsic::Stretch),
                             kw("-webkit-fill-available", Intrinsic::Stretch),
                             kw("content", Intrinsic::Content)};
constexpr std::span<const Keyword> kBoxSize = std::span(kSize).first(std::size(kSize) - 1);
constexpr auto kMaxSize = [] {
  std::array<Keyword, std::size(kSize) - 1> a{};
  for (size_t i = 0; i < a.size(); ++i) a[i] = kSize[i];
  a[0].name = "none";
  return a;
}();
constexpr Keyword kBorderCollapse[] = {kw("separate", BorderCollapse::Separate), kw("collapse", BorderCollapse::Collapse)};
constexpr Keyword kCaptionSide[] = {kw("top", CaptionSide::Top), kw("bottom", CaptionSide::Bottom)};
constexpr Keyword kEmptyCells[] = {kw("show", EmptyCells::Show), kw("hide", EmptyCells::Hide)};
constexpr Keyword kTableLayout[] = {kw("auto", TableLayoutMode::Auto), kw("fixed", TableLayoutMode::Fixed)};
constexpr Keyword kFlexDirection[] = {kw("row", FlexDirection::Row), kw("row-reverse", FlexDirection::RowReverse),
                                      kw("column", FlexDirection::Column),
                                      kw("column-reverse", FlexDirection::ColumnReverse),
                                      // -webkit-box-orient
                                      kw("horizontal", FlexDirection::Row), kw("inline-axis", FlexDirection::Row),
                                      kw("vertical", FlexDirection::Column), kw("block-axis", FlexDirection::Column)};
constexpr Keyword kFlexWrap[] = {kw("nowrap", FlexWrap::Nowrap), kw("wrap", FlexWrap::Wrap),
                                 kw("wrap-reverse", FlexWrap::WrapReverse)};
constexpr Keyword kAuto[] = {{"auto", 0}};
constexpr Keyword kNone[] = {{"none", 0}};
constexpr Keyword kNormal[] = {{"normal", 0}};
constexpr Keyword kContent[] = {{"normal", 0}, {"none", kContentNone}};

std::span<const Keyword> keywordsOf(Prop prop) {
  switch (prop) {
    case Prop::Direction: return kDirection;
    case Prop::FontSize: return kFontSize;
    case Prop::FontWeight: return kFontWeight;
    case Prop::LineHeight:
    case Prop::LetterSpacing:
    case Prop::WordSpacing: return kNormal;
    case Prop::TextAlign: return kTextAlign;
    case Prop::TextTransform: return kTextTransform;
    case Prop::WhiteSpace: return kWhiteSpace;
    case Prop::OverflowWrap: return kOverflowWrap;
    case Prop::WordBreak: return kWordBreak;
    case Prop::Visibility: return kVisibility;
    case Prop::ListStyleType: return kListStyleType;
    case Prop::ListStylePosition: return kListStylePosition;
    case Prop::Cursor: return kCursor;
    case Prop::Display: return kDisplay;
    case Prop::Position: return kPosition;
    case Prop::Float: return kFloat;
    case Prop::Clear: return kClear;
    case Prop::BoxSizing: return kBoxSizing;
    case Prop::Appearance: return kAppearance;
    case Prop::OverflowX:
    case Prop::OverflowY: return kOverflow;
    case Prop::Width:
    case Prop::Height:
    case Prop::MinWidth:
    case Prop::MinHeight: return kBoxSize;
    case Prop::FlexBasis: return kSize;
    case Prop::MaxWidth:
    case Prop::MaxHeight: return kMaxSize;
    case Prop::BorderCollapse: return kBorderCollapse;
    case Prop::CaptionSide: return kCaptionSide;
    case Prop::EmptyCells: return kEmptyCells;
    case Prop::TableLayout: return kTableLayout;
    case Prop::FlexDirection: return kFlexDirection;
    case Prop::FlexWrap: return kFlexWrap;
    case Prop::RowGap:
    case Prop::ColumnGap: return kNormal;
    case Prop::MarginTop:
    case Prop::MarginRight:
    case Prop::MarginBottom:
    case Prop::MarginLeft:
    case Prop::Top:
    case Prop::Right:
    case Prop::Bottom:
    case Prop::Left:
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd:
    case Prop::ZIndex: return kAuto;
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::GridTemplateAreas:
    case Prop::BackgroundImage: return kNone;
    case Prop::BorderTopStyle:
    case Prop::BorderRightStyle:
    case Prop::BorderBottomStyle:
    case Prop::BorderLeftStyle: return kBorderStyle;
    case Prop::VerticalAlign: return kVerticalAlign;
    case Prop::Content: return kContent;
    default: return {};
  }
}

// What the logical longhands are parsed as.
Prop representative(Prop p) { return toPhysical(p, Direction::Ltr); }

bool isWide(std::string_view s) {
  constexpr std::string_view kWide[] = {"inherit", "initial",      "unset",
                                         "revert",  "revert-layer", "default"};
  return std::any_of(std::begin(kWide), std::end(kWide),
                     [&](auto n) { return equalsIgnoreAsciiCase(s, n); });
}

bool parseFamilies(Reader& c, Value& out) {
  constexpr std::string_view kGeneric[] = {
      "serif",         "sans-serif", "monospace", "cursive",       "fantasy", "system-ui",
      "ui-sans-serif", "ui-serif",   "ui-rounded", "ui-monospace", "emoji",   "math",
      "fangsong"};
  auto data = std::make_shared<ValueData>();
  do {
    if (c.done()) return false;
    std::string name;
    if (c.peek()->is(TokenType::String)) {
      name = c.peek()->text.substr(0, kMaxFamilyName);
      c.next();
    } else {
      size_t words = 0;
      for (; !c.done() && c.peek()->is(TokenType::Ident); ++words) {
        if (words) name += ' ';
        name += c.peek()->text.substr(0, kMaxFamilyName);
        if (name.size() > kMaxFamilyName) return false;
        c.next();
      }
      if (!words || (words == 1 && isWide(name))) return false;
      for (const std::string_view g : kGeneric) {
        if (equalsIgnoreAsciiCase(name, g)) name = g;
      }
    }
    if (!name.empty() && data->strings.size() < kMaxFamilies) {
      data->strings.push_back(std::move(name));
    }
  } while (c.consume(TokenType::Comma));
  if (data->strings.empty()) return false;
  out = Value();
  out.kind = Value::Kind::Data;
  out.data = std::move(data);
  return true;
}

bool parseContent(Reader& c, Value& out) {
  auto data = std::make_shared<ValueData>();
  using Kind = ContentPart::Kind;
  bool any = false;
  size_t size = 0;
  for (; !c.done() && !c.peek()->isDelim('/'); c.next(), any = true) {
    const Token& t = *c.peek();
    if (t.is(TokenType::String)) {
      size += t.text.size();
      data->content.push_back({Kind::String, std::string(t.text)});
    } else if (isFunction(t, "attr")) {
      Reader inside(c.contents());
      if (inside.done() || !inside.peek()->is(TokenType::Ident)) return false;
      data->content.push_back({Kind::Attribute, toAsciiLower(inside.peek()->text)});
    } else if (isIdent(t, "open-quote")) {
      data->content.push_back({Kind::OpenQuote, {}});
    } else if (isIdent(t, "close-quote")) {
      data->content.push_back({Kind::CloseQuote, {}});
    } else if (!t.is(TokenType::Url) && !isFunction(t, "url") && !isFunction(t, "counter") &&
               !isFunction(t, "counters") && !isIdent(t, "no-open-quote") &&
               !isIdent(t, "no-close-quote")) {
      // Counters and images are accepted but generate nothing yet.
      return false;
    }
    if (size > kMaxContent) return false;
  }
  if (!any) return false;
  if (c.consumeDelim('/')) {  // alternative text
    while (!c.done()) c.next();
  }
  out = Value();
  out.kind = Value::Kind::Data;
  out.data = std::move(data);
  return true;
}

// Passes over an image that cannot be drawn, such as a gradient.
bool skipUnsupportedImage(Reader& c) {
  if (c.done() || !c.peek()->is(TokenType::Function)) return false;
  const std::string name = toAsciiLower(c.peek()->text);
  if (!name.ends_with("-gradient") && !name.ends_with("image-set") && name != "cross-fade" &&
      name != "image" && name != "paint" && name != "element") {
    return false;
  }
  c.next();
  return true;
}

Value urlValue(std::string url) {
  if (url.empty()) return Value::ofKeyword(uint8_t{0});
  auto data = std::make_shared<ValueData>();
  data->strings.push_back(std::move(url));
  Value v;
  v.kind = Value::Kind::Data;
  v.data = std::move(data);
  return v;
}

// Only one image is supported: the first that has a URL.
bool parseBackgroundImages(Reader& c, const ParseContext& context, Value& out) {
  std::string chosen;
  bool usable = false;
  do {
    std::string url;
    if (c.consumeIdent("none")) {
      usable = true;
    } else if (parseUrl(c, context, url)) {
      usable = true;
      if (chosen.empty()) chosen = std::move(url);
    } else if (!skipUnsupportedImage(c)) {
      return false;
    }
  } while (c.consume(TokenType::Comma));
  // Rejecting the rest lets an earlier declaration serve as the fallback.
  if (!usable) return false;
  out = urlValue(std::move(chosen));
  return true;
}

bool parseRepeat(Reader& c, Value& out) {
  if (c.consumeIdent("repeat-x")) {
    out = Value::ofKeyword(BackgroundRepeat::RepeatX);
    return true;
  }
  if (c.consumeIdent("repeat-y")) {
    out = Value::ofKeyword(BackgroundRepeat::RepeatY);
    return true;
  }
  const auto one = [&](bool& repeat) {
    repeat = true;
    if (c.consumeIdent("repeat") || c.consumeIdent("space") || c.consumeIdent("round")) return true;
    repeat = false;
    return c.consumeIdent("no-repeat");
  };
  bool x, y;
  if (!one(x)) return false;
  if (!one(y)) y = x;
  out = Value::ofKeyword(x   ? y ? BackgroundRepeat::Repeat : BackgroundRepeat::RepeatX
                         : y ? BackgroundRepeat::RepeatY
                             : BackgroundRepeat::NoRepeat);
  return true;
}

bool parseDecorationLine(Reader& c, Value& out) {
  if (c.consumeIdent("none")) {
    out = Value::ofKeyword(uint8_t{0});
    return true;
  }
  constexpr std::string_view kLines[] = {"underline", "overline", "line-through", "blink"};
  uint8_t lines = 0;
  for (bool found = true; found;) {
    found = false;
    for (unsigned i = 0; i < 4; ++i) {
      if (!(lines >> i & 1) && c.consumeIdent(kLines[i])) {
        lines = static_cast<uint8_t>(lines | 1u << i);
        found = true;
      }
    }
  }
  out = Value::ofKeyword(lines);
  return lines != 0;
}

bool parseDisplay(Reader& c, Value& out) {
  bool found = false;
  for (const Keyword& k : kDisplay) {
    if (!c.consumeIdent(k.name)) continue;
    out = Value::ofKeyword(k.value);
    if (c.done()) return true;
    found = true;
    break;
  }
  // The syntax with several keywords, of which one may have been consumed above.
  enum { kUnset, kBlock, kInline, kFlow, kRoot, kFlex, kGrid, kTable, kItem };
  int outer = kUnset, inner = kUnset;
  bool item = false;
  if (found) {
    switch (static_cast<Display>(out.keyword)) {
      case Display::Block: outer = kBlock; break;
      case Display::Inline: outer = kInline; break;
      case Display::FlowRoot: inner = kRoot; break;
      case Display::Flex: inner = kFlex; break;
      case Display::Grid: inner = kGrid; break;
      case Display::Table: inner = kTable; break;
      case Display::ListItem: item = true; break;
      default: return false;
    }
  }
  while (!c.done()) {
    if (outer == kUnset && c.consumeIdent("block")) {
      outer = kBlock;
    } else if (outer == kUnset && c.consumeIdent("inline")) {
      outer = kInline;
    } else if (inner == kUnset && c.consumeIdent("flow")) {
      inner = kFlow;
    } else if (inner == kUnset && c.consumeIdent("flow-root")) {
      inner = kRoot;
    } else if (inner == kUnset && c.consumeIdent("flex")) {
      inner = kFlex;
    } else if (inner == kUnset && c.consumeIdent("grid")) {
      inner = kGrid;
    } else if (inner == kUnset && c.consumeIdent("table")) {
      inner = kTable;
    } else if (!item && c.consumeIdent("list-item")) {
      item = true;
    } else {
      return false;
    }
  }
  const bool isInline = outer == kInline;
  if (item) {
    if (inner != kUnset && inner != kFlow && inner != kRoot) return false;
    out = Value::ofKeyword(isInline ? Display::Inline : Display::ListItem);
    return true;
  }
  switch (inner) {
    case kRoot: out = Value::ofKeyword(isInline ? Display::InlineBlock : Display::FlowRoot); break;
    case kFlex: out = Value::ofKeyword(isInline ? Display::InlineFlex : Display::Flex); break;
    case kGrid: out = Value::ofKeyword(isInline ? Display::InlineGrid : Display::Grid); break;
    case kTable: out = Value::ofKeyword(isInline ? Display::InlineTable : Display::Table); break;
    default: out = Value::ofKeyword(isInline ? Display::Inline : Display::Block); break;
  }
  return outer != kUnset || inner != kUnset;
}

bool parseBorderWidth(Reader& c, ParseContext& context, Value& out) {
  if (c.consumeIdent("thin")) {
    out = Value::numeric(1, Unit::Px);
  } else if (c.consumeIdent("medium")) {
    out = Value::numeric(3, Unit::Px);
  } else if (c.consumeIdent("thick")) {
    out = Value::numeric(5, Unit::Px);
  } else {
    return parseNumeric(c, kLength | kNonNegative | kQuirkyLength, context, out);
  }
  return true;
}

// ---- Alignment ----

constexpr unsigned bit(Alignment::Kind k) { return 1u << static_cast<unsigned>(k); }

// What a property can have, apart from the names of positions that all of them share.
unsigned alignmentsOf(Prop prop) {
  using Kind = Alignment::Kind;
  constexpr unsigned kDistribution = bit(Kind::SpaceBetween) | bit(Kind::SpaceAround) | bit(Kind::SpaceEvenly);
  constexpr unsigned kBaseline = bit(Kind::Baseline) | bit(Kind::LastBaseline);
  constexpr unsigned kSides = bit(Kind::Left) | bit(Kind::Right), kSelf = bit(Kind::SelfStart) | bit(Kind::SelfEnd);
  constexpr unsigned kAll = bit(Kind::Normal) | bit(Kind::Stretch) | bit(Kind::Start) | bit(Kind::End) |
                            bit(Kind::Center) | bit(Kind::FlexStart) | bit(Kind::FlexEnd);
  switch (prop) {
    case Prop::AlignContent: return kAll | kDistribution | kBaseline;
    case Prop::JustifyContent: return kAll | kDistribution | kSides;
    case Prop::AlignItems: return kAll | kBaseline | kSelf;
    case Prop::JustifyItems: return kAll | kBaseline | kSelf | kSides;
    case Prop::AlignSelf: return kAll | kBaseline | kSelf | bit(Kind::Auto);
    case Prop::JustifySelf: return kAll | kBaseline | kSelf | kSides | bit(Kind::Auto);
    default: return 0;
  }
}

constexpr std::string_view kAlignments[] = {
    "auto",       "normal",   "stretch", "baseline", "last baseline", "start",         "end",          "self-start",
    "self-end",   "flex-start", "flex-end", "left",  "right",         "center",        "space-between", "space-around",
    "space-evenly"};

bool parseAlignment(Prop prop, Reader& c, Value& out) {
  using Kind = Alignment::Kind;
  using Safety = Alignment::Safety;
  const unsigned allowed = alignmentsOf(prop);
  const auto use = [&](Kind k, Safety s = Safety::Default) {
    out = Value::ofKeyword(static_cast<uint8_t>(static_cast<unsigned>(k) | static_cast<unsigned>(s) << 6));
    return true;
  };
  if (prop == Prop::JustifyItems && c.consumeIdent("legacy")) {
    // Differs only in how it is inherited.
    return use(c.consumeIdent("left") ? Kind::Left : c.consumeIdent("right") ? Kind::Right
                                                 : c.consumeIdent("center")  ? Kind::Center
                                                                             : Kind::Normal);
  }
  if (allowed & bit(Kind::Baseline)) {
    if (c.consumeIdent("first")) return c.consumeIdent("baseline") && use(Kind::Baseline);
    if (c.consumeIdent("last")) return c.consumeIdent("baseline") && use(Kind::LastBaseline);
  }
  const Safety safety = c.consumeIdent("safe")     ? Safety::Safe
                        : c.consumeIdent("unsafe") ? Safety::Unsafe
                                                   : Safety::Default;
  for (size_t i = 0; i < std::size(kAlignments); ++i) {
    const auto kind = static_cast<Kind>(i);
    if (!(allowed & bit(kind)) || !c.consumeIdent(kAlignments[i])) continue;
    // Only positions can be safe.
    if (safety != Safety::Default && (kind < Kind::Start || kind > Kind::Center)) return false;
    return use(kind, safety);
  }
  return false;
}

// "16 / 9", perhaps with "auto". A keyword of 0 stands for auto alone.
bool parseAspectRatio(Reader& c, ParseContext& context, Value& out) {
  bool isAuto = c.consumeIdent("auto");
  Value width, height = Value::numeric(1, Unit::Number);
  out = Value::ofKeyword(uint8_t{0});
  if (!parseNumeric(c, kNumber | kNonNegative, context, width)) return isAuto;
  if (c.consumeDelim('/') && !parseNumeric(c, kNumber | kNonNegative, context, height)) return false;
  if (!isAuto) isAuto = c.consumeIdent("auto");
  const double w = toNumber(width), h = toNumber(height);
  auto data = std::make_shared<ValueData>();
  data->numbers = {w, h};
  out.kind = Value::Kind::Data;
  out.keyword = isAuto;
  out.data = std::move(data);
  return true;
}

// Consumes one value of a physical longhand. May leave the cursor anywhere on
// failure unless the property is a keyword, a number or a color.
bool parseLonghand(Prop prop, Reader& c, ParseContext& context, Value& out) {
  if (c.done()) return false;
  if (prop == Prop::Display) return parseDisplay(c, out);
  if (c.peek()->is(TokenType::Ident)) {
    for (const Keyword& k : keywordsOf(prop)) {
      if (c.consumeIdent(k.name)) {
        out = Value::ofKeyword(k.value);
        return true;
      }
    }
  }
  switch (prop) {
    case Prop::Color:
    case Prop::TextDecorationColor:
    case Prop::BackgroundColor:
    case Prop::BorderTopColor:
    case Prop::BorderRightColor:
    case Prop::BorderBottomColor:
    case Prop::BorderLeftColor: return parseColor(c, context, out);
    case Prop::FontFamily: return parseFamilies(c, out);
    case Prop::FontSize:
      return parseNumeric(c, kLength | kPercent | kNonNegative | kQuirkyLength, context, out);
    case Prop::FontWeight:
      if (c.consumeIdent("normal")) {
        out = Value::numeric(400, Unit::Number);
        return true;
      }
      if (c.consumeIdent("bold")) {
        out = Value::numeric(700, Unit::Number);
        return true;
      }
      return parseNumeric(c, kNumber, context, out) && out.number >= 1 && out.number <= 1000;
    case Prop::FontStyle:
      if (c.consumeIdent("normal")) {
        out = Value::ofKeyword(uint8_t{0});
        return true;
      }
      out = Value::ofKeyword(uint8_t{1});
      if (c.consumeIdent("italic")) return true;
      if (!c.consumeIdent("oblique")) return false;
      if (!c.done() && c.peek()->is(TokenType::Dimension) &&
          equalsIgnoreAsciiCase(c.peek()->text, "deg")) {
        c.next();
      }
      return true;
    case Prop::LineHeight:
      return parseNumeric(c, kNumber | kNonNegative, context, out) ||
             parseNumeric(c, kLength | kPercent | kNonNegative, context, out);
    case Prop::LetterSpacing:
    case Prop::WordSpacing: return parseNumeric(c, kLength | kQuirkyLength, context, out);
    case Prop::TextIndent:
    case Prop::VerticalAlign:
      return parseNumeric(c, kLength | kPercent | kQuirkyLength, context, out);
    case Prop::TabSize:
      return parseNumeric(c, kNumber | kNonNegative, context, out) ||
             parseNumeric(c, kLength | kNonNegative, context, out);
    case Prop::TextAlign:
      if (!context.ua || !c.consumeIdent("-twb-center-unless-set")) return false;
      out = Value::ofKeyword(kCenterUnlessSet);
      return true;
    case Prop::ListStyleType:
      if (c.peek()->is(TokenType::String)) {
        // The only marker texts are those of the enumeration.
        const bool blank = c.peek()->text.empty();
        out = Value::ofKeyword(blank ? ListStyleType::None : ListStyleType::Disc);
      } else if (c.peek()->is(TokenType::Ident) && !isWide(c.peek()->text)) {
        // Other counter styles fall back to decimal, as undefined ones do.
        out = Value::ofKeyword(ListStyleType::Decimal);
      } else {
        return false;
      }
      c.next();
      return true;
    case Prop::Cursor: {
      // Images come first; there must be a keyword at the end.
      std::string url;
      if (!parseUrl(c, context, url)) return false;
      Value hotspot;
      while (parseNumeric(c, kNumber, context, hotspot)) {
      }
      while (c.consume(TokenType::Comma)) {
        if (c.done()) return false;
        if (parseUrl(c, context, url)) {
          while (parseNumeric(c, kNumber, context, hotspot)) {
          }
          continue;
        }
        for (const Keyword& k : kCursor) {
          if (c.consumeIdent(k.name)) {
            out = Value::ofKeyword(k.value);
            return true;
          }
        }
        return false;
      }
      return false;
    }
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns: return parseGridTracks(c, context, out);
    case Prop::GridTemplateAreas: return parseGridAreas(c, out);
    case Prop::GridAutoRows:
    case Prop::GridAutoColumns: return parseGridAutoTracks(c, context, out);
    case Prop::GridAutoFlow: return parseGridAutoFlow(c, out);
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd: return parseGridLine(c, context, out);
    case Prop::BorderSpacingX:
    case Prop::BorderSpacingY: return parseNumeric(c, kLength | kNonNegative | kQuirkyLength, context, out);
    case Prop::AspectRatio: return parseAspectRatio(c, context, out);
    case Prop::AlignContent:
    case Prop::JustifyContent:
    case Prop::AlignItems:
    case Prop::JustifyItems:
    case Prop::AlignSelf:
    case Prop::JustifySelf: return parseAlignment(prop, c, out);
    case Prop::FlexGrow:
    case Prop::FlexShrink: return parseNumeric(c, kNumber | kNonNegative, context, out);
    case Prop::FlexBasis:
    case Prop::RowGap:
    case Prop::ColumnGap: return parseNumeric(c, kLength | kPercent | kNonNegative, context, out);
    case Prop::Width:
    case Prop::Height:
    case Prop::MinWidth:
    case Prop::MinHeight:
    case Prop::MaxWidth:
    case Prop::MaxHeight:
    case Prop::PaddingTop:
    case Prop::PaddingRight:
    case Prop::PaddingBottom:
    case Prop::PaddingLeft:
      return parseNumeric(c, kLength | kPercent | kNonNegative | kQuirkyLength, context, out);
    case Prop::MarginTop:
    case Prop::MarginRight:
    case Prop::MarginBottom:
    case Prop::MarginLeft:
    case Prop::Top:
    case Prop::Right:
    case Prop::Bottom:
    case Prop::Left: return parseNumeric(c, kLength | kPercent | kQuirkyLength, context, out);
    case Prop::BorderTopWidth:
    case Prop::BorderRightWidth:
    case Prop::BorderBottomWidth:
    case Prop::BorderLeftWidth: return parseBorderWidth(c, context, out);
    case Prop::RadiusTopLeft:
    case Prop::RadiusTopRight:
    case Prop::RadiusBottomRight:
    case Prop::RadiusBottomLeft: {
      Value vertical;  // corners are round, not elliptic
      if (!parseNumeric(c, kLength | kPercent | kNonNegative, context, out)) return false;
      parseNumeric(c, kLength | kPercent | kNonNegative, context, vertical);
      return true;
    }
    case Prop::BackgroundImage: return parseBackgroundImages(c, context, out);
    case Prop::BackgroundRepeat: {
      if (!parseRepeat(c, out)) return false;
      Value other;  // of further layers
      while (c.consume(TokenType::Comma)) {
        if (!parseRepeat(c, other)) return false;
      }
      return true;
    }
    case Prop::TextDecorationLine: return parseDecorationLine(c, out);
    case Prop::Opacity:
      if (!parseNumeric(c, kNumber, context, out)) {
        if (!parseNumeric(c, kPercent, context, out)) return false;
        out = Value::numeric(out.number / 100, Unit::Number);
      }
      return true;
    case Prop::Order:
    case Prop::ZIndex: {
      const bool literal = c.peek()->is(TokenType::Number);
      if (literal && !c.peek()->isInteger) return false;
      return parseNumeric(c, kNumber, context, out);
    }
    case Prop::Content: return parseContent(c, out);
    default: return false;
  }
}

using List = std::vector<Declaration>;

void emit(List& out, Prop prop, Value v) {
  Declaration d;
  d.prop = prop;
  d.value = std::move(v);
  out.push_back(std::move(d));
}

constexpr Prop at(Prop first, size_t i) {
  return static_cast<Prop>(static_cast<size_t>(first) + i);
}

// One to four values for the sides, or one or two for a pair.
bool parseSides(std::span<const Prop> props, Reader& c, ParseContext& context, List& out) {
  Value v[4];
  size_t n = 0;
  while (n < props.size() && !c.done() &&
         parseLonghand(representative(props[n]), c, context, v[n])) {
    ++n;
  }
  if (n == 0 || !c.done()) return false;
  for (size_t i = 0; i < props.size(); ++i) {
    emit(out, props[i], i < n ? v[i] : i == 3 && n > 1 ? v[1] : v[0]);
  }
  return true;
}

// Width, style and color in any order, for each of the sides given by the
// property that sets its width.
bool parseBorder(std::span<const Prop> longhands, Reader& c, ParseContext& context, List& out) {
  context.allowQuirks = false;
  Value width = Value::numeric(3, Unit::Px), style = Value::ofKeyword(BorderStyle::None), color;
  color.kind = Value::Kind::CurrentColor;
  bool hasWidth = false, hasStyle = false, hasColor = false;
  if (c.done()) return false;
  while (!c.done()) {
    if (!hasWidth && parseBorderWidth(c, context, width)) {
      hasWidth = true;
    } else if (!hasStyle && parseLonghand(Prop::BorderTopStyle, c, context, style)) {
      hasStyle = true;
    } else if (!hasColor && parseColor(c, context, color)) {
      hasColor = true;
    } else {
      return false;
    }
  }
  // longhandsOf() lists all widths, then all styles, then all colors.
  const size_t sides = longhands.size() / 3;
  for (size_t i = 0; i < longhands.size(); ++i) {
    emit(out, longhands[i], i < sides ? width : i < 2 * sides ? style : color);
  }
  return true;
}

bool parseRadius(Reader& c, ParseContext& context, List& out) {
  constexpr unsigned kFlags = kLength | kPercent | kNonNegative;
  Value v[4], vertical;
  size_t n = 0;
  while (n < 4 && parseNumeric(c, kFlags, context, v[n])) ++n;
  if (n == 0) return false;
  if (c.consumeDelim('/')) {
    size_t m = 0;
    while (m < 4 && parseNumeric(c, kFlags, context, vertical)) ++m;
    if (m == 0) return false;
  }
  if (!c.done()) return false;
  for (size_t i = 0; i < 4; ++i) {
    emit(out, at(Prop::RadiusTopLeft, i), i < n ? v[i] : i == 3 && n > 1 ? v[1] : v[0]);
  }
  return true;
}

bool parseBackground(Tokens tokens, ParseContext& context, List& out) {
  context.allowQuirks = false;
  Value color = Value::ofColor({0, 0, 0, 0}), repeat = Value::ofKeyword(BackgroundRepeat::Repeat);
  std::string chosen;
  bool usable = false, unsupported = false;
  const std::vector<Tokens> layers = splitCommas(tokens);
  for (size_t i = 0; i < layers.size(); ++i) {
    Reader c(layers[i]);
    if (c.done()) return false;
    bool hasImage = false, hasRepeat = false, hasColor = false, hasPosition = false;
    int positions = 0;
    Value layerRepeat = Value::ofKeyword(BackgroundRepeat::Repeat);
    std::string layerUrl;
    while (!c.done()) {
      Value v;
      if (!hasImage && c.consumeIdent("none")) {
        hasImage = usable = true;
      } else if (!hasImage && parseUrl(c, context, layerUrl)) {
        hasImage = usable = true;
      } else if (!hasImage && skipUnsupportedImage(c)) {
        hasImage = unsupported = true;
      } else if (!hasRepeat && parseRepeat(c, layerRepeat)) {
        hasRepeat = true;
      } else if (c.consumeIdent("scroll") || c.consumeIdent("fixed") || c.consumeIdent("local") ||
                 c.consumeIdent("border-box") || c.consumeIdent("padding-box") ||
                 c.consumeIdent("content-box") || c.consumeIdent("text")) {
      } else if (positions < 4 &&
                 (c.consumeIdent("left") || c.consumeIdent("right") || c.consumeIdent("top") ||
                  c.consumeIdent("bottom") || c.consumeIdent("center") ||
                  parseNumeric(c, kLength | kPercent, context, v))) {
        ++positions;
        hasPosition = true;
        if (c.consumeDelim('/')) {
          int sizes = 0;
          while (sizes < 2 && (c.consumeIdent("auto") || c.consumeIdent("cover") ||
                               c.consumeIdent("contain") ||
                               parseNumeric(c, kLength | kPercent | kNonNegative, context, v))) {
            ++sizes;
          }
          if (sizes == 0) return false;
          positions = 4;
        }
      } else if (i + 1 == layers.size() && !hasColor && parseColor(c, context, color)) {
        hasColor = usable = true;
      } else {
        return false;
      }
    }
    if (chosen.empty() && !layerUrl.empty()) {
      chosen = std::move(layerUrl);
      repeat = layerRepeat;
    }
    usable = usable || (hasPosition && !unsupported) || (hasRepeat && !unsupported);
  }
  // As for background-image: a gradient alone is as good as invalid.
  if (unsupported && !usable) return false;
  emit(out, Prop::BackgroundColor, std::move(color));
  emit(out, Prop::BackgroundImage, urlValue(std::move(chosen)));
  emit(out, Prop::BackgroundRepeat, std::move(repeat));
  return true;
}

bool parseFont(Reader& c, ParseContext& context, List& out) {
  context.allowQuirks = false;
  Value style = Value::ofKeyword(uint8_t{0}), weight = Value::numeric(400, Unit::Number), size,
        lineHeight = Value::ofKeyword(uint8_t{0}), family;
  constexpr std::string_view kSystem[] = {"caption",     "icon",          "menu",
                                          "message-box", "small-caption", "status-bar"};
  for (const std::string_view s : kSystem) {
    if (!c.consumeIdent(s)) continue;
    auto data = std::make_shared<ValueData>();
    data->strings.emplace_back("system-ui");
    family.kind = Value::Kind::Data;
    family.data = std::move(data);
    size = Value::numeric(40.0 / 3, Unit::Px);
  }
  if (!family.data) {
    constexpr std::string_view kIgnored[] = {
        "small-caps",     "ultra-condensed", "extra-condensed", "condensed",     "semi-condensed",
        "semi-expanded",  "expanded",        "extra-expanded",  "ultra-expanded"};
    bool hasStyle = false, hasWeight = false;
    // Up to four values, of which any may be "normal".
    for (int i = 0; i < 4 && !c.done(); ++i) {
      if (c.consumeIdent("normal")) continue;
      if (!hasStyle && c.peek()->is(TokenType::Ident) &&
          parseLonghand(Prop::FontStyle, c, context, style)) {
        hasStyle = true;
        continue;
      }
      if (!hasWeight && (c.peek()->is(TokenType::Ident) || c.peek()->is(TokenType::Number)) &&
          parseLonghand(Prop::FontWeight, c, context, weight)) {
        hasWeight = true;
        continue;
      }
      if (std::none_of(std::begin(kIgnored), std::end(kIgnored),
                       [&](std::string_view s) { return c.consumeIdent(s); })) {
        break;
      }
    }
    if (!parseLonghand(Prop::FontSize, c, context, size)) return false;
    if (c.consumeDelim('/') && !parseLonghand(Prop::LineHeight, c, context, lineHeight)) {
      return false;
    }
    if (!parseFamilies(c, family)) return false;
  }
  if (!c.done()) return false;
  emit(out, Prop::FontFamily, std::move(family));
  emit(out, Prop::FontSize, std::move(size));
  emit(out, Prop::FontWeight, std::move(weight));
  emit(out, Prop::FontStyle, std::move(style));
  emit(out, Prop::LineHeight, std::move(lineHeight));
  return true;
}

bool parseListStyle(Reader& c, ParseContext& context, List& out) {
  Value type = Value::ofKeyword(ListStyleType::Disc);
  Value position = Value::ofKeyword(ListStylePosition::Outside);
  bool hasType = false, hasPosition = false, hasImage = false;
  int nones = 0;
  if (c.done()) return false;
  while (!c.done()) {
    std::string url;
    if (c.consumeIdent("none")) {
      ++nones;
    } else if (!hasPosition && parseLonghand(Prop::ListStylePosition, c, context, position)) {
      hasPosition = true;
    } else if (!hasImage && (parseUrl(c, context, url) || skipUnsupportedImage(c))) {
      hasImage = true;
    } else if (!hasType && parseLonghand(Prop::ListStyleType, c, context, type)) {
      hasType = true;
    } else {
      return false;
    }
  }
  // "none" may stand for the type, the image or both.
  if (nones > 2 - hasType - hasImage) return false;
  if (nones && !hasType) type = Value::ofKeyword(ListStyleType::None);
  emit(out, Prop::ListStyleType, std::move(type));
  emit(out, Prop::ListStylePosition, std::move(position));
  return true;
}

bool parseTextDecoration(Reader& c, ParseContext& context, List& out) {
  context.allowQuirks = false;
  Value line = Value::ofKeyword(uint8_t{0}), color, thickness;
  color.kind = Value::Kind::CurrentColor;
  bool hasLine = false, hasColor = false, hasStyle = false, hasThickness = false;
  if (c.done()) return false;
  while (!c.done()) {
    if (!hasLine && parseDecorationLine(c, line)) {
      hasLine = true;
    } else if (!hasColor && parseColor(c, context, color)) {
      hasColor = true;
    } else if (!hasStyle &&
               (c.consumeIdent("solid") || c.consumeIdent("double") || c.consumeIdent("dotted") ||
                c.consumeIdent("dashed") || c.consumeIdent("wavy"))) {
      hasStyle = true;
    } else if (!hasThickness && (c.consumeIdent("auto") || c.consumeIdent("from-font") ||
                                 parseNumeric(c, kLength | kPercent, context, thickness))) {
      hasThickness = true;
    } else {
      return false;
    }
  }
  emit(out, Prop::TextDecorationLine, std::move(line));
  emit(out, Prop::TextDecorationColor, std::move(color));
  return true;
}

bool parseFlex(Reader& c, ParseContext& context, List& out) {
  context.allowQuirks = false;
  Value grow = Value::numeric(1, Unit::Number), shrink = grow, basis = Value::numeric(0, Unit::Percent);
  bool hasGrow = false, hasBasis = false;
  if (c.consumeIdent("none")) {
    grow = shrink = Value::numeric(0, Unit::Number);
    basis = Value::ofKeyword(uint8_t{0});
  } else {
    if (c.done()) return false;
    while (!c.done()) {
      if (!hasGrow && parseNumeric(c, kNumber | kNonNegative, context, grow)) {
        hasGrow = true;
        parseNumeric(c, kNumber | kNonNegative, context, shrink);
      } else if (!hasBasis && parseLonghand(Prop::FlexBasis, c, context, basis)) {
        hasBasis = true;
      } else {
        return false;
      }
    }
  }
  if (!c.done()) return false;
  emit(out, Prop::FlexGrow, std::move(grow));
  emit(out, Prop::FlexShrink, std::move(shrink));
  emit(out, Prop::FlexBasis, std::move(basis));
  return true;
}

bool parseFlexFlow(Reader& c, ParseContext& context, List& out) {
  Value direction = Value::ofKeyword(FlexDirection::Row), wrap = Value::ofKeyword(FlexWrap::Nowrap);
  bool hasDirection = false, hasWrap = false;
  if (c.done()) return false;
  while (!c.done()) {
    if (!hasDirection && parseLonghand(Prop::FlexDirection, c, context, direction)) {
      hasDirection = true;
    } else if (!hasWrap && parseLonghand(Prop::FlexWrap, c, context, wrap)) {
      hasWrap = true;
    } else {
      return false;
    }
  }
  emit(out, Prop::FlexDirection, std::move(direction));
  emit(out, Prop::FlexWrap, std::move(wrap));
  return true;
}

// One value for both axes, or one each. `props` has the block axis first.
bool parsePlace(std::span<const Prop> props, Reader& c, ParseContext& context, List& out) {
  Value block, inlineAxis;
  Reader again = c;
  if (!parseLonghand(props[0], c, context, block)) return false;
  if (!c.done()) {
    if (!parseLonghand(props[1], c, context, inlineAxis) || !c.done()) return false;
  } else if (!parseLonghand(props[1], again, context, inlineAxis)) {
    // Contents are not aligned to baselines sideways.
    inlineAxis = Value::ofKeyword(Alignment::Kind::Start);
  }
  emit(out, props[0], std::move(block));
  emit(out, props[1], std::move(inlineAxis));
  return true;
}

// Shorthands of the grid, with one value for each longhand.
bool parseGridShorthand(Prop prop, std::span<const Prop> props, Reader& c, ParseContext& context, List& out) {
  context.allowQuirks = false;
  Value v[6];
  const bool ok = prop == Prop::Grid           ? parseGrid(c, context, v)
                  : prop == Prop::GridTemplate ? parseGridTemplate(c, context, std::span(v).first<3>())
                                               : parseGridPlacement(c, context, std::span(v).first(props.size()));
  if (!ok) return false;
  for (size_t i = 0; i < props.size(); ++i) emit(out, props[i], std::move(v[i]));
  return true;
}

bool parseUnchecked(Prop prop, Tokens value, ParseContext& context, List& out) {
  Reader c(value);
  const std::span<const Prop> longhands = longhandsOf(prop);
  switch (prop) {
    case Prop::All:
    case Prop::Custom: return false;
    case Prop::Margin:
    case Prop::MarginInline:
    case Prop::MarginBlock:
    case Prop::Padding:
    case Prop::PaddingInline:
    case Prop::PaddingBlock:
    case Prop::Inset:
    case Prop::InsetInline:
    case Prop::InsetBlock:
    case Prop::BorderWidth:
    case Prop::BorderStyle:
    case Prop::BorderColor:
    case Prop::BorderInlineWidth:
    case Prop::BorderInlineStyle:
    case Prop::BorderInlineColor:
    case Prop::BorderBlockWidth:
    case Prop::BorderBlockStyle:
    case Prop::BorderBlockColor:
    case Prop::Gap:
    case Prop::BorderSpacing:
    case Prop::Overflow: return parseSides(longhands, c, context, out);
    case Prop::Flex: return parseFlex(c, context, out);
    case Prop::FlexFlow: return parseFlexFlow(c, context, out);
    case Prop::PlaceContent:
    case Prop::PlaceItems:
    case Prop::PlaceSelf: return parsePlace(longhands, c, context, out);
    case Prop::Grid:
    case Prop::GridTemplate:
    case Prop::GridArea:
    case Prop::GridRow:
    case Prop::GridColumn: return parseGridShorthand(prop, longhands, c, context, out);
    case Prop::Border:
    case Prop::BorderTop:
    case Prop::BorderRight:
    case Prop::BorderBottom:
    case Prop::BorderLeft:
    case Prop::BorderInline:
    case Prop::BorderBlock:
    case Prop::BorderInlineStart:
    case Prop::BorderInlineEnd: return parseBorder(longhands, c, context, out);
    case Prop::BorderRadius: return parseRadius(c, context, out);
    case Prop::Background: return parseBackground(value, context, out);
    case Prop::Font: return parseFont(c, context, out);
    case Prop::ListStyle: return parseListStyle(c, context, out);
    case Prop::TextDecoration: return parseTextDecoration(c, context, out);
    default: break;
  }
  Value v;
  if (prop == Prop::WordBreak && c.consumeIdent("break-word")) {
    // Defined to have the effect of both.
    emit(out, Prop::WordBreak, Value::ofKeyword(WordBreak::Normal));
    emit(out, Prop::OverflowWrap, Value::ofKeyword(OverflowWrap::Anywhere));
    return c.done();
  }
  if (!parseLonghand(representative(prop), c, context, v) || !c.done()) return false;
  emit(out, prop, std::move(v));
  return true;
}

// ---- Computing ----

std::string evaluateContent(const std::vector<ContentPart>& parts, const dom::Element* element) {
  std::string out;
  const auto quote = [&](bool open) {
    int depth = 0;
    for (const dom::Element* e = element; e; e = e->parentElement()) depth += e->isHtml("q");
    const bool inner = depth > 0 && depth % 2 == 0;
    out += open ? inner ? "\u2018" : "\u201c" : inner ? "\u2019" : "\u201d";
  };
  for (const ContentPart& p : parts) {
    switch (p.kind) {
      case ContentPart::Kind::String: out += p.text; break;
      case ContentPart::Kind::Attribute:
        if (const std::string* v = element ? element->attribute(p.text) : nullptr) out += *v;
        break;
      case ContentPart::Kind::OpenQuote: quote(true); break;
      case ContentPart::Kind::CloseQuote: quote(false); break;
    }
    if (out.size() > kMaxContent) break;
  }
  return out;
}

float fontSizeFor(const Value& v, const ComputeContext& c, const ComputedStyle& style) {
  const auto monospace = [](const ComputedStyle& s) {
    return s.fontFamilies.size() == 1 && s.fontFamilies[0] == "monospace";
  };
  // The default size of the generic monospace font is 13 pixels, not 16.
  const bool mono = monospace(style);
  if (v.kind == Value::Kind::Keyword && v.keyword < kLarger) {
    constexpr float kSizes[] = {9, 10, 13, 16, 18, 24, 32, 48};
    return kSizes[v.keyword] * (mono ? 13.f / 16 : 1);
  }
  const float base = c.lengths.em;  // the parent's size, adjusted to the font
  if (v.kind == Value::Kind::Keyword) return v.keyword == kLarger ? base * 1.2f : base / 1.2f;
  LengthContext lengths = c.lengths;
  lengths.percentBase = base;
  return std::max(0.f, toLength(v, lengths).px);
}

uint16_t fontWeightFor(const Value& v, uint16_t parent) {
  if (v.kind != Value::Kind::Keyword) {
    return static_cast<uint16_t>(std::lround(std::clamp(v.number, 1.0, 1000.0)));
  }
  if (v.keyword == kBolder)
    return parent < 350 ? 400 : parent < 550 ? 700 : std::max<uint16_t>(parent, 900);
  return parent < 100 ? parent : parent < 550 ? 100 : parent < 750 ? 400 : 700;
}

void applyTextAlign(uint8_t keyword, ComputeContext& c, ComputedStyle& style) {
  const TextAlign inherited = c.parent ? c.parent->textAlign : TextAlign::Start;
  if (keyword == kCenterUnlessSet) {
    if (inherited == TextAlign::Start) style.textAlign = TextAlign::Center;
    return;
  }
  if (keyword == kMatchParent) {
    const bool rtl = c.parent && c.parent->direction == Direction::Rtl;
    style.textAlign = inherited == TextAlign::Start ? rtl ? TextAlign::Right : TextAlign::Left
                      : inherited == TextAlign::End ? rtl ? TextAlign::Left : TextAlign::Right
                                                    : inherited;
    return;
  }
  c.blockAlign = BlockAlign::None;
  if (keyword >= kAlignBlocks) {
    keyword = static_cast<uint8_t>(keyword - kAlignBlocks);
    const auto align = static_cast<TextAlign>(keyword);
    c.blockAlign = align == TextAlign::Left    ? BlockAlign::Left
                   : align == TextAlign::Right ? BlockAlign::Right
                                               : BlockAlign::Center;
  }
  style.textAlign = static_cast<TextAlign>(keyword);
}

float borderWidth(const Value& v, const LengthContext& lengths) {
  const float width = std::max(0.f, toLength(v, lengths).px);
  // Whole device pixels, but never rounded down to nothing.
  const float scale = lengths.viewport.scale > 0 ? lengths.viewport.scale : 1;
  const float device = width * scale;
  return device <= 0 ? 0 : std::max(1.f, std::floor(device)) / scale;
}

Alignment alignment(const Value& v) {
  return {static_cast<Alignment::Kind>(v.keyword & 63), static_cast<Alignment::Safety>(v.keyword >> 6)};
}

template <typename E>
void set(E& field, const Value& v) {
  field = static_cast<E>(v.keyword);
}

}  // namespace

void DeclarationBlock::add(Declaration d) {
  (d.important ? hasImportant : hasNormal) = true;
  if (d.prop == Prop::Direction) hasDirection = true;
  list.push_back(std::move(d));
}

std::optional<Prop> propertyFromName(std::string_view name) {
  if (name.starts_with("--") && name.size() > 2) return Prop::Custom;
  static const auto* map = [] {
    auto* m = new std::unordered_map<std::string_view, Prop>();
    for (const Named& n : kNames) m->emplace(n.name, n.prop);
    return m;
  }();
  constexpr size_t kLongest = 40;
  if (name.size() > kLongest) return std::nullopt;
  char lower[kLongest];
  std::transform(name.begin(), name.end(), lower, asciiLower);
  const auto it = map->find(std::string_view(lower, name.size()));
  return it == map->end() ? std::nullopt : std::optional(it->second);
}

std::string_view nameOf(Prop prop) {
  for (const Named& n : kNames) {
    if (n.prop == prop) return n.name;
  }
  return {};
}

std::string alignmentText(Alignment a) {
  const auto kind = static_cast<size_t>(a.kind);
  std::string out = a.safety == Alignment::Safety::Safe ? "safe " : a.safety == Alignment::Safety::Unsafe ? "unsafe " : "";
  if (kind < std::size(kAlignments)) out += kAlignments[kind];
  return out;
}

std::string_view keywordName(Prop longhand, uint8_t keyword) {
  for (const Keyword& k : keywordsOf(representative(longhand))) {
    if (k.value == keyword) return k.name;
  }
  return {};
}

std::span<const Prop> longhandsOf(Prop prop) {
  // Every property, so that a longhand can be returned as a list of itself.
  static constexpr auto kSelf = [] {
    std::array<Prop, static_cast<size_t>(Prop::Custom) + 1> a{};
    for (size_t i = 0; i < a.size(); ++i) a[i] = static_cast<Prop>(i);
    return a;
  }();
  const auto range = [&](Prop first, size_t n) {
    return std::span<const Prop>(kSelf).subspan(static_cast<size_t>(first), n);
  };
  static constexpr Prop kMarginBlock[] = {Prop::MarginTop, Prop::MarginBottom};
  static constexpr Prop kPaddingBlock[] = {Prop::PaddingTop, Prop::PaddingBottom};
  static constexpr Prop kInsetBlock[] = {Prop::Top, Prop::Bottom};
  static constexpr Prop kTop[] = {Prop::BorderTopWidth, Prop::BorderTopStyle, Prop::BorderTopColor};
  static constexpr Prop kRight[] = {Prop::BorderRightWidth, Prop::BorderRightStyle,
                                    Prop::BorderRightColor};
  static constexpr Prop kBottom[] = {Prop::BorderBottomWidth, Prop::BorderBottomStyle,
                                     Prop::BorderBottomColor};
  static constexpr Prop kLeft[] = {Prop::BorderLeftWidth, Prop::BorderLeftStyle,
                                   Prop::BorderLeftColor};
  static constexpr Prop kStart[] = {Prop::BorderInlineStartWidth, Prop::BorderInlineStartStyle,
                                    Prop::BorderInlineStartColor};
  static constexpr Prop kEnd[] = {Prop::BorderInlineEndWidth, Prop::BorderInlineEndStyle,
                                  Prop::BorderInlineEndColor};
  static constexpr Prop kBlock[] = {Prop::BorderTopWidth,    Prop::BorderBottomWidth,
                                    Prop::BorderTopStyle,    Prop::BorderBottomStyle,
                                    Prop::BorderTopColor,    Prop::BorderBottomColor};
  static constexpr Prop kGridRow[] = {Prop::GridRowStart, Prop::GridRowEnd};
  static constexpr Prop kGridColumn[] = {Prop::GridColumnStart, Prop::GridColumnEnd};
  static constexpr Prop kFont[] = {Prop::FontFamily, Prop::FontSize, Prop::FontWeight,
                                   Prop::FontStyle, Prop::LineHeight};
  switch (prop) {
    // Everything but the direction, which comes first.
    case Prop::All: return range(Prop::FontFamily, kPhysicalCount - 1);
    case Prop::Margin: return range(Prop::MarginTop, 4);
    case Prop::MarginInline: return range(Prop::MarginInlineStart, 2);
    case Prop::MarginBlock: return kMarginBlock;
    case Prop::Padding: return range(Prop::PaddingTop, 4);
    case Prop::PaddingInline: return range(Prop::PaddingInlineStart, 2);
    case Prop::PaddingBlock: return kPaddingBlock;
    case Prop::Inset: return range(Prop::Top, 4);
    case Prop::InsetInline: return range(Prop::InsetInlineStart, 2);
    case Prop::InsetBlock: return kInsetBlock;
    case Prop::Border: return range(Prop::BorderTopWidth, 12);
    case Prop::BorderTop: return kTop;
    case Prop::BorderRight: return kRight;
    case Prop::BorderBottom: return kBottom;
    case Prop::BorderLeft: return kLeft;
    case Prop::BorderInline: return range(Prop::BorderInlineStartWidth, 6);
    case Prop::BorderBlock: return kBlock;
    case Prop::BorderInlineStart: return kStart;
    case Prop::BorderInlineEnd: return kEnd;
    case Prop::BorderWidth: return range(Prop::BorderTopWidth, 4);
    case Prop::BorderStyle: return range(Prop::BorderTopStyle, 4);
    case Prop::BorderColor: return range(Prop::BorderTopColor, 4);
    case Prop::BorderInlineWidth: return range(Prop::BorderInlineStartWidth, 2);
    case Prop::BorderInlineStyle: return range(Prop::BorderInlineStartStyle, 2);
    case Prop::BorderInlineColor: return range(Prop::BorderInlineStartColor, 2);
    case Prop::BorderBlockWidth: return std::span(kBlock).subspan(0, 2);
    case Prop::BorderBlockStyle: return std::span(kBlock).subspan(2, 2);
    case Prop::BorderBlockColor: return std::span(kBlock).subspan(4, 2);
    case Prop::BorderRadius: return range(Prop::RadiusTopLeft, 4);
    case Prop::BorderSpacing: return range(Prop::BorderSpacingX, 2);
    case Prop::Flex: return range(Prop::FlexGrow, 3);
    case Prop::FlexFlow: return range(Prop::FlexDirection, 2);
    case Prop::Gap: return range(Prop::RowGap, 2);
    case Prop::PlaceContent: return range(Prop::AlignContent, 2);
    case Prop::PlaceItems: return range(Prop::AlignItems, 2);
    case Prop::PlaceSelf: return range(Prop::AlignSelf, 2);
    case Prop::Grid: return range(Prop::GridTemplateRows, 6);
    case Prop::GridTemplate: return range(Prop::GridTemplateRows, 3);
    case Prop::GridArea: return range(Prop::GridRowStart, 4);
    case Prop::GridRow: return kGridRow;
    case Prop::GridColumn: return kGridColumn;
    case Prop::Background: return range(Prop::BackgroundColor, 3);
    case Prop::Font: return kFont;
    case Prop::ListStyle: return range(Prop::ListStyleType, 2);
    case Prop::TextDecoration: return range(Prop::TextDecorationLine, 2);
    case Prop::Overflow: return range(Prop::OverflowX, 2);
    default: return range(prop, 1);
  }
}

bool isInherited(Prop longhand) {
  static constexpr bool kInherited[] = {
#define X(name, css, inherited) inherited,
      TWB_CSS_LONGHANDS(X)
#undef X
  };
  return static_cast<size_t>(longhand) < kPhysicalCount &&
         kInherited[static_cast<size_t>(longhand)];
}

Prop toPhysical(Prop longhand, Direction direction) {
  if (static_cast<size_t>(longhand) < kPhysicalCount) return longhand;
  const bool rtl = direction == Direction::Rtl;
  switch (longhand) {
    case Prop::MarginInlineStart: return rtl ? Prop::MarginRight : Prop::MarginLeft;
    case Prop::MarginInlineEnd: return rtl ? Prop::MarginLeft : Prop::MarginRight;
    case Prop::PaddingInlineStart: return rtl ? Prop::PaddingRight : Prop::PaddingLeft;
    case Prop::PaddingInlineEnd: return rtl ? Prop::PaddingLeft : Prop::PaddingRight;
    case Prop::InsetInlineStart: return rtl ? Prop::Right : Prop::Left;
    case Prop::InsetInlineEnd: return rtl ? Prop::Left : Prop::Right;
    case Prop::BorderInlineStartWidth: return rtl ? Prop::BorderRightWidth : Prop::BorderLeftWidth;
    case Prop::BorderInlineEndWidth: return rtl ? Prop::BorderLeftWidth : Prop::BorderRightWidth;
    case Prop::BorderInlineStartStyle: return rtl ? Prop::BorderRightStyle : Prop::BorderLeftStyle;
    case Prop::BorderInlineEndStyle: return rtl ? Prop::BorderLeftStyle : Prop::BorderRightStyle;
    case Prop::BorderInlineStartColor: return rtl ? Prop::BorderRightColor : Prop::BorderLeftColor;
    case Prop::BorderInlineEndColor: return rtl ? Prop::BorderLeftColor : Prop::BorderRightColor;
    case Prop::RadiusStartStart: return rtl ? Prop::RadiusTopRight : Prop::RadiusTopLeft;
    case Prop::RadiusStartEnd: return rtl ? Prop::RadiusTopLeft : Prop::RadiusTopRight;
    case Prop::RadiusEndEnd: return rtl ? Prop::RadiusBottomLeft : Prop::RadiusBottomRight;
    case Prop::RadiusEndStart: return rtl ? Prop::RadiusBottomRight : Prop::RadiusBottomLeft;
    default: return longhand;
  }
}

bool parseValue(Prop prop, Tokens value, ParseContext& context, std::vector<Declaration>& out) {
  const size_t before = out.size();
  const bool quirks = context.allowQuirks;
  context.quirkUsed = false;
  const bool ok = parseUnchecked(prop, value, context, out);
  context.allowQuirks = quirks;  // some shorthands turn it off
  if (!ok) {
    out.resize(before);
  } else if (context.quirkUsed) {
    for (size_t i = before; i < out.size(); ++i) out[i].quirk = true;
  }
  return ok;
}

Wide wideKeyword(Tokens value) {
  value = trimSpace(value);
  if (value.size() != 1) return Wide::None;
  if (isIdent(value[0], "inherit")) return Wide::Inherit;
  if (isIdent(value[0], "initial")) return Wide::Initial;
  if (isIdent(value[0], "unset")) return Wide::Unset;
  if (isIdent(value[0], "revert")) return Wide::Revert;
  if (isIdent(value[0], "revert-layer")) return Wide::RevertLayer;
  return Wide::None;
}

bool parseDeclaration(std::string_view name, Tokens value, ParseContext& context,
                      DeclarationBlock& out) {
  const std::optional<Prop> prop = propertyFromName(name);
  if (!prop) return false;
  value = trimSpace(value);
  bool important = false;
  if (!value.empty() && isIdent(value.back(), "important")) {
    const Tokens before = trimSpace(value.first(value.size() - 1));
    if (!before.empty() && before.back().isDelim('!')) {
      important = true;
      value = trimSpace(before.first(before.size() - 1));
    }
  }
  Declaration d;
  const auto addAll = [&] {
    for (const Prop p : longhandsOf(*prop)) {
      d.prop = p;
      out.add(d);
    }
  };
  d.important = important;
  d.wide = wideKeyword(value);
  if (*prop == Prop::Custom) {
    d.raw = makeRaw(*prop, name, value, context);
    if (!d.raw) return false;
    addAll();
    return true;
  }
  if (d.wide != Wide::None) {
    addAll();
    return true;
  }
  if (containsReferences(value)) {
    d.raw = makeRaw(*prop, {}, value, context);
    if (!d.raw) return false;
    addAll();
    return true;
  }
  std::vector<Declaration> parsed;
  if (!parseValue(*prop, value, context, parsed)) return false;
  for (Declaration& p : parsed) {
    p.important = important;
    out.add(std::move(p));
  }
  return true;
}

const ComputedStyle& initialStyle() {
  static const auto* style = new ComputedStyle();
  return *style;
}

void applyValue(Prop prop, const Value& v, ComputeContext& c, ComputedStyle& s) {
  const bool keyword = v.kind == Value::Kind::Keyword;
  const auto length = [&] { return keyword ? Length::automatic() : toLength(v, c.lengths); };
  const auto size = [&] {
    return keyword && v.keyword ? Length::ofContent(static_cast<Intrinsic>(v.keyword)) : length();
  };
  const auto pixels = [&] { return keyword ? 0 : toLength(v, c.lengths).px; };
  const auto color = [&] { return v.kind == Value::Kind::CurrentColor ? s.color : v.color; };
  switch (prop) {
    case Prop::Direction: return set(s.direction, v);
    case Prop::FontFamily: s.fontFamilies = v.data->strings; return;
    case Prop::FontSize: s.fontSize = fontSizeFor(v, c, s); return;
    case Prop::Color:
      if (v.kind != Value::Kind::CurrentColor) s.color = v.color;
      return;
    case Prop::FontWeight:
      s.fontWeight = fontWeightFor(v, c.parent ? c.parent->fontWeight : uint16_t{400});
      return;
    case Prop::FontStyle: s.italic = v.keyword != 0; return;
    case Prop::LineHeight:
      if (keyword) {
        s.lineHeight = {};
      } else if (v.isNumber()) {
        s.lineHeight = {LineHeight::Kind::Number, finite(v.number)};
      } else {
        LengthContext lengths = c.lengths;
        lengths.percentBase = s.fontSize;
        s.lineHeight = {LineHeight::Kind::Pixels, std::max(0.f, toLength(v, lengths).px)};
      }
      return;
    case Prop::LetterSpacing: s.letterSpacing = pixels(); return;
    case Prop::WordSpacing: s.wordSpacing = pixels(); return;
    case Prop::TextIndent: s.textIndent = length(); return;
    case Prop::TextAlign: return applyTextAlign(v.keyword, c, s);
    case Prop::TextTransform: return set(s.textTransform, v);
    case Prop::WhiteSpace: return set(s.whiteSpace, v);
    case Prop::OverflowWrap: return set(s.overflowWrap, v);
    case Prop::WordBreak: return set(s.wordBreak, v);
    case Prop::TabSize: {
      // A length becomes a number of spaces of a quarter em.
      const double n = v.isNumber() ? v.number
                       : s.fontSize > 0 ? pixels() / (s.fontSize / 4)
                                        : 0;
      s.tabSize = static_cast<uint8_t>(std::clamp(n, 0.0, 255.0));
      return;
    }
    case Prop::Visibility: return set(s.visibility, v);
    case Prop::ListStyleType: return set(s.listStyleType, v);
    case Prop::ListStylePosition: return set(s.listStylePosition, v);
    case Prop::Cursor: return set(s.cursor, v);
    case Prop::BorderCollapse: return set(s.borderCollapse, v);
    case Prop::BorderSpacingX: s.borderSpacingX = pixels(); return;
    case Prop::BorderSpacingY: s.borderSpacingY = pixels(); return;
    case Prop::CaptionSide: return set(s.captionSide, v);
    case Prop::EmptyCells: return set(s.emptyCells, v);
    case Prop::TableLayout: return set(s.tableLayout, v);
    case Prop::Display: return set(s.display, v);
    case Prop::Position: return set(s.position, v);
    case Prop::Float: return set(s.floating, v);
    case Prop::Clear: return set(s.clear, v);
    case Prop::BoxSizing: return set(s.boxSizing, v);
    case Prop::Appearance: return set(s.appearance, v);
    case Prop::OverflowX: return set(s.overflowX, v);
    case Prop::OverflowY: return set(s.overflowY, v);
    case Prop::Width: s.width = size(); return;
    case Prop::Height: s.height = size(); return;
    case Prop::MinWidth: s.minWidth = size(); return;
    case Prop::MinHeight: s.minHeight = size(); return;
    case Prop::MaxWidth: s.maxWidth = size(); return;
    case Prop::MaxHeight: s.maxHeight = size(); return;
    case Prop::AspectRatio: {
      const bool usable = !keyword && v.data->numbers[0] > 0 && v.data->numbers[1] > 0;
      s.aspectRatio = usable ? finite(v.data->numbers[0] / v.data->numbers[1]) : 0;
      s.aspectRatioAuto = keyword || v.keyword;
      for (size_t i = 0; i < 2; ++i) s.aspectTerms[i] = keyword ? 0 : finite(v.data->numbers[i]);
      return;
    }
    case Prop::FlexDirection: return set(s.flexDirection, v);
    case Prop::FlexWrap: return set(s.flexWrap, v);
    case Prop::FlexGrow: s.flexGrow = finite(std::max(0.0, toNumber(v))); return;
    case Prop::FlexShrink: s.flexShrink = finite(std::max(0.0, toNumber(v))); return;
    case Prop::FlexBasis: s.flexBasis = size(); return;
    case Prop::Order: s.order = static_cast<int>(std::lround(std::clamp(toNumber(v), -2147483647.0, 2147483647.0))); return;
    case Prop::AlignContent: s.alignContent = alignment(v); return;
    case Prop::JustifyContent: s.justifyContent = alignment(v); return;
    case Prop::AlignItems: s.alignItems = alignment(v); return;
    case Prop::JustifyItems: s.justifyItems = alignment(v); return;
    case Prop::AlignSelf: s.alignSelf = alignment(v); return;
    case Prop::JustifySelf: s.justifySelf = alignment(v); return;
    case Prop::RowGap: s.rowGap = length(); return;
    case Prop::ColumnGap: s.columnGap = length(); return;
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::GridTemplateAreas:
    case Prop::GridAutoRows:
    case Prop::GridAutoColumns:
    case Prop::GridAutoFlow:
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd: return applyGridValue(prop, v, c.lengths, s);
    case Prop::MarginTop: s.margin.top = length(); return;
    case Prop::MarginRight: s.margin.right = length(); return;
    case Prop::MarginBottom: s.margin.bottom = length(); return;
    case Prop::MarginLeft: s.margin.left = length(); return;
    case Prop::PaddingTop: s.padding.top = length(); return;
    case Prop::PaddingRight: s.padding.right = length(); return;
    case Prop::PaddingBottom: s.padding.bottom = length(); return;
    case Prop::PaddingLeft: s.padding.left = length(); return;
    case Prop::Top: s.inset.top = length(); return;
    case Prop::Right: s.inset.right = length(); return;
    case Prop::Bottom: s.inset.bottom = length(); return;
    case Prop::Left: s.inset.left = length(); return;
    case Prop::BorderTopWidth: s.border.top.width = borderWidth(v, c.lengths); return;
    case Prop::BorderRightWidth: s.border.right.width = borderWidth(v, c.lengths); return;
    case Prop::BorderBottomWidth: s.border.bottom.width = borderWidth(v, c.lengths); return;
    case Prop::BorderLeftWidth: s.border.left.width = borderWidth(v, c.lengths); return;
    case Prop::BorderTopStyle: return set(s.border.top.style, v);
    case Prop::BorderRightStyle: return set(s.border.right.style, v);
    case Prop::BorderBottomStyle: return set(s.border.bottom.style, v);
    case Prop::BorderLeftStyle: return set(s.border.left.style, v);
    case Prop::BorderTopColor: s.border.top.color = color(); return;
    case Prop::BorderRightColor: s.border.right.color = color(); return;
    case Prop::BorderBottomColor: s.border.bottom.color = color(); return;
    case Prop::BorderLeftColor: s.border.left.color = color(); return;
    case Prop::RadiusTopLeft: s.borderRadius[0] = length(); return;
    case Prop::RadiusTopRight: s.borderRadius[1] = length(); return;
    case Prop::RadiusBottomRight: s.borderRadius[2] = length(); return;
    case Prop::RadiusBottomLeft: s.borderRadius[3] = length(); return;
    case Prop::BackgroundColor: s.backgroundColor = color(); return;
    case Prop::BackgroundImage:
      s.backgroundImage = keyword ? std::string() : v.data->strings[0];
      return;
    case Prop::BackgroundRepeat: return set(s.backgroundRepeat, v);
    case Prop::TextDecorationLine:
      s.textDecoration.underline = v.keyword & 1;
      s.textDecoration.overline = v.keyword & 2;
      s.textDecoration.lineThrough = v.keyword & 4;
      return;
    case Prop::TextDecorationColor: s.textDecoration.color = color(); return;
    case Prop::VerticalAlign:
      if (keyword) {
        set(s.verticalAlign, v);
      } else {
        s.verticalAlign = VerticalAlign::Length;
        s.verticalAlignLength = length();
      }
      return;
    case Prop::Opacity:
      s.opacity = static_cast<float>(std::clamp(toNumber(v), 0.0, 1.0));
      return;
    case Prop::ZIndex:
      s.zIndexAuto = keyword;
      s.zIndex =
          keyword
              ? 0
              : static_cast<int>(std::lround(std::clamp(v.number, -2147483647.0, 2147483647.0)));
      return;
    case Prop::Content:
      c.hasContent = !keyword;
      s.content = keyword ? std::string() : evaluateContent(v.data->content, c.element);
      return;
    default: return;
  }
}

void copyProperty(Prop prop, const ComputedStyle& from, ComputedStyle& to) {
  switch (prop) {
#define X(name, field) \
  case Prop::name: to.field = from.field; return;
    X(Direction, direction)
    X(FontFamily, fontFamilies)
    X(FontSize, fontSize)
    X(Color, color)
    X(FontWeight, fontWeight)
    X(FontStyle, italic)
    X(LineHeight, lineHeight)
    X(LetterSpacing, letterSpacing)
    X(WordSpacing, wordSpacing)
    X(TextIndent, textIndent)
    X(TextAlign, textAlign)
    X(TextTransform, textTransform)
    X(WhiteSpace, whiteSpace)
    X(OverflowWrap, overflowWrap)
    X(WordBreak, wordBreak)
    X(TabSize, tabSize)
    X(Visibility, visibility)
    X(ListStyleType, listStyleType)
    X(ListStylePosition, listStylePosition)
    X(Cursor, cursor)
    X(BorderCollapse, borderCollapse)
    X(BorderSpacingX, borderSpacingX)
    X(BorderSpacingY, borderSpacingY)
    X(CaptionSide, captionSide)
    X(EmptyCells, emptyCells)
    X(TableLayout, tableLayout)
    X(Display, display)
    X(Position, position)
    X(Float, floating)
    X(Clear, clear)
    X(BoxSizing, boxSizing)
    X(Appearance, appearance)
    X(OverflowX, overflowX)
    X(OverflowY, overflowY)
    X(Width, width)
    X(Height, height)
    X(MinWidth, minWidth)
    X(MinHeight, minHeight)
    X(MaxWidth, maxWidth)
    X(MaxHeight, maxHeight)
    X(FlexDirection, flexDirection)
    X(FlexWrap, flexWrap)
    X(FlexGrow, flexGrow)
    X(FlexShrink, flexShrink)
    X(FlexBasis, flexBasis)
    X(Order, order)
    X(AlignContent, alignContent)
    X(JustifyContent, justifyContent)
    X(AlignItems, alignItems)
    X(JustifyItems, justifyItems)
    X(AlignSelf, alignSelf)
    X(JustifySelf, justifySelf)
    X(RowGap, rowGap)
    X(ColumnGap, columnGap)
    X(MarginTop, margin.top)
    X(MarginRight, margin.right)
    X(MarginBottom, margin.bottom)
    X(MarginLeft, margin.left)
    X(PaddingTop, padding.top)
    X(PaddingRight, padding.right)
    X(PaddingBottom, padding.bottom)
    X(PaddingLeft, padding.left)
    X(Top, inset.top)
    X(Right, inset.right)
    X(Bottom, inset.bottom)
    X(Left, inset.left)
    X(BorderTopWidth, border.top.width)
    X(BorderRightWidth, border.right.width)
    X(BorderBottomWidth, border.bottom.width)
    X(BorderLeftWidth, border.left.width)
    X(BorderTopStyle, border.top.style)
    X(BorderRightStyle, border.right.style)
    X(BorderBottomStyle, border.bottom.style)
    X(BorderLeftStyle, border.left.style)
    X(BorderTopColor, border.top.color)
    X(BorderRightColor, border.right.color)
    X(BorderBottomColor, border.bottom.color)
    X(BorderLeftColor, border.left.color)
    X(RadiusTopLeft, borderRadius[0])
    X(RadiusTopRight, borderRadius[1])
    X(RadiusBottomRight, borderRadius[2])
    X(RadiusBottomLeft, borderRadius[3])
    X(BackgroundColor, backgroundColor)
    X(BackgroundImage, backgroundImage)
    X(BackgroundRepeat, backgroundRepeat)
    X(TextDecorationColor, textDecoration.color)
    X(Opacity, opacity)
#undef X
    case Prop::TextDecorationLine: {
      const gfx::Color color = to.textDecoration.color;
      to.textDecoration = from.textDecoration;
      to.textDecoration.color = color;
      return;
    }
    case Prop::AspectRatio:
      to.aspectRatio = from.aspectRatio;
      to.aspectRatioAuto = from.aspectRatioAuto;
      std::copy(std::begin(from.aspectTerms), std::end(from.aspectTerms), to.aspectTerms);
      return;
    case Prop::VerticalAlign:
      to.verticalAlign = from.verticalAlign;
      to.verticalAlignLength = from.verticalAlignLength;
      return;
    case Prop::ZIndex:
      to.zIndex = from.zIndex;
      to.zIndexAuto = from.zIndexAuto;
      return;
    case Prop::Content: to.content = from.content; return;
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::GridTemplateAreas:
    case Prop::GridAutoRows:
    case Prop::GridAutoColumns:
    case Prop::GridAutoFlow:
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd: return copyGridValue(prop, from, to);
    default: return;
  }
}

}  // namespace twb::css
