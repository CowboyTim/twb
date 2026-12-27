#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "css/grid_style.h"
#include "gfx/geometry.h"

namespace twb::css {

enum class Display : uint8_t {
  None, Contents, Inline, Block, InlineBlock, ListItem, FlowRoot,
  Flex, InlineFlex, Grid, InlineGrid,
  Table, InlineTable, TableRowGroup, TableHeaderGroup, TableFooterGroup, TableRow, TableCell,
  TableColumnGroup, TableColumn, TableCaption,
};
enum class Position : uint8_t { Static, Relative, Absolute, Fixed, Sticky };
enum class Float : uint8_t { None, Left, Right };
enum class Clear : uint8_t { None, Left, Right, Both };
enum class BoxSizing : uint8_t { ContentBox, BorderBox };
enum class Appearance : uint8_t { Auto, None };
enum class Overflow : uint8_t { Visible, Hidden, Clip, Scroll, Auto };
enum class Visibility : uint8_t { Visible, Hidden, Collapse };
enum class BorderStyle : uint8_t {
  None, Hidden, Solid, Dashed, Dotted, Double, Groove, Ridge, Inset, Outset
};
enum class TextAlign : uint8_t { Start, End, Left, Right, Center, Justify };
enum class TextTransform : uint8_t { None, Uppercase, Lowercase, Capitalize };
enum class WhiteSpace : uint8_t { Normal, Nowrap, Pre, PreWrap, PreLine, BreakSpaces };
enum class OverflowWrap : uint8_t { Normal, BreakWord, Anywhere };
enum class WordBreak : uint8_t { Normal, BreakAll, KeepAll };
enum class VerticalAlign : uint8_t {
  Baseline, Sub, Super, Top, TextTop, Middle, Bottom, TextBottom, Length
};
enum class ListStyleType : uint8_t {
  None, Disc, Circle, Square, Decimal, DecimalLeadingZero, LowerAlpha, UpperAlpha, LowerRoman,
  UpperRoman
};
enum class ListStylePosition : uint8_t { Outside, Inside };

// What layout has to put into the text of a pseudo element.
struct ContentInsert {
  enum class Kind : uint8_t { Image, Counter, Counters } kind;
  size_t at = 0;                 // after this many bytes of the text
  std::string name;              // the image's URL, or the counter
  std::string separator = {};    // Counters: between those that are within each other
  ListStyleType style = ListStyleType::Decimal;
  bool operator==(const ContentInsert&) const = default;
};
enum class Direction : uint8_t { Ltr, Rtl };
enum class Cursor : uint8_t { Auto, Default, Pointer, Text, Other };
enum class FlexDirection : uint8_t { Row, RowReverse, Column, ColumnReverse };
enum class FlexWrap : uint8_t { Nowrap, Wrap, WrapReverse };

enum class BorderCollapse : uint8_t { Separate, Collapse };
enum class CaptionSide : uint8_t { Top, Bottom };
enum class EmptyCells : uint8_t { Show, Hide };
enum class TableLayoutMode : uint8_t { Auto, Fixed };

// A value of align-content, justify-items and the like.
struct Alignment {
  enum class Kind : uint8_t {
    Auto, Normal, Stretch, Baseline, LastBaseline, Start, End, SelfStart, SelfEnd, FlexStart, FlexEnd, Left, Right,
    Center, SpaceBetween, SpaceAround, SpaceEvenly
  };
  enum class Safety : uint8_t { Default, Safe, Unsafe };
  Kind kind = Kind::Normal;
  Safety safety = Safety::Default;
  bool operator==(const Alignment&) const = default;
};

struct BorderSide {
  float width = 0;  // already 0 if the style is None or Hidden
  BorderStyle style = BorderStyle::None;
  gfx::Color color;
};

template <typename T>
struct Edges {
  T top{}, right{}, bottom{}, left{};
  bool operator==(const Edges&) const = default;
};

struct TextDecoration {
  bool underline = false, overline = false, lineThrough = false;
  gfx::Color color;
};

struct LineHeight {
  enum class Kind : uint8_t { Normal, Number, Pixels } kind = Kind::Normal;
  float value = 0;  // a multiple of the font size, or pixels
  bool operator==(const LineHeight&) const = default;
};

constexpr bool isFlex(Display d) { return d == Display::Flex || d == Display::InlineFlex; }
constexpr bool isGrid(Display d) { return d == Display::Grid || d == Display::InlineGrid; }

struct TermSet;

struct ColorData;  // see values.h

struct ComputedStyle {
  // ---- Inherited ----
  gfx::Color color;
  std::shared_ptr<const ColorData> colorData;  // if `color` is not plain sRGB
  // In order of preference, unquoted. Generic names such as "serif" and
  // "monospace" are in lower case.
  std::vector<std::string> fontFamilies{"serif"};
  float fontSize = 16;
  uint16_t fontWeight = 400;  // 1 to 1000
  bool italic = false;        // also for oblique
  LineHeight lineHeight;
  float letterSpacing = 0;
  float wordSpacing = 0;
  Length textIndent;
  TextAlign textAlign = TextAlign::Start;
  TextTransform textTransform = TextTransform::None;
  WhiteSpace whiteSpace = WhiteSpace::Normal;
  OverflowWrap overflowWrap = OverflowWrap::Normal;
  WordBreak wordBreak = WordBreak::Normal;
  uint8_t tabSize = 8;
  Direction direction = Direction::Ltr;
  Visibility visibility = Visibility::Visible;
  ListStyleType listStyleType = ListStyleType::Disc;
  ListStylePosition listStylePosition = ListStylePosition::Outside;
  Cursor cursor = Cursor::Auto;
  BorderCollapse borderCollapse = BorderCollapse::Separate;
  float borderSpacingX = 0, borderSpacingY = 0;
  CaptionSide captionSide = CaptionSide::Top;
  EmptyCells emptyCells = EmptyCells::Show;
  std::shared_ptr<const TermSet> inheritedTerms;  // see terms.h

  // ---- Not inherited ----
  Display display = Display::Inline;
  bool hasItems = false;  // Contents: the children belong to a flex or grid container
  Position position = Position::Static;
  Float floating = Float::None;
  Clear clear = Clear::None;
  TableLayoutMode tableLayout = TableLayoutMode::Auto;
  BoxSizing boxSizing = BoxSizing::ContentBox;
  Appearance appearance = Appearance::Auto;  // None: form controls draw no marks
  Overflow overflowX = Overflow::Visible;
  Overflow overflowY = Overflow::Visible;
  Length width = Length::automatic(), height = Length::automatic();
  // Auto only where it means something else than 0.
  Length minWidth = Length::automatic(), minHeight = Length::automatic();
  Length maxWidth = Length::automatic(), maxHeight = Length::automatic();  // auto: none
  float aspectRatio = 0;          // width / height; 0: none
  float aspectTerms[2] = {0, 0};  // as they were written
  bool aspectRatioAuto = true;    // that of an image itself comes first
  FlexDirection flexDirection = FlexDirection::Row;
  FlexWrap flexWrap = FlexWrap::Nowrap;
  float flexGrow = 0, flexShrink = 1;
  Length flexBasis = Length::automatic();
  int order = 0;
  Alignment alignContent, justifyContent, alignItems, justifyItems;
  Alignment alignSelf{Alignment::Kind::Auto}, justifySelf{Alignment::Kind::Auto};
  Length rowGap = Length::automatic(), columnGap = Length::automatic();  // auto: normal
  // Null where all of it has its initial value, as for most elements.
  std::shared_ptr<const GridContainer> grid;
  std::shared_ptr<const GridPlacement> gridPlacement;
  Edges<Length> margin, padding;
  Edges<Length> inset{Length::automatic(), Length::automatic(), Length::automatic(),
                      Length::automatic()};
  Edges<BorderSide> border;
  std::shared_ptr<const TermSet> terms;
  gfx::Color backgroundColor{0, 0, 0, 0};
  std::shared_ptr<const ColorData> backgroundColorData;  // if `backgroundColor` is not plain sRGB
  TextDecoration textDecoration;  // the element's own; propagation is up to layout
  VerticalAlign verticalAlign = VerticalAlign::Baseline;
  Length verticalAlignLength;  // percentages refer to the line height
  float opacity = 1;
  int zIndex = 0;
  bool zIndexAuto = true;
  std::string content;  // for ::before and ::after
  std::shared_ptr<const std::vector<ContentInsert>> contentInserts;  // between its characters

  // A child's style before any rule applies: inherited properties are copied,
  // the rest have their initial value.
  static ComputedStyle inheritedFrom(const ComputedStyle& parent);

  // Custom properties and other data private to the style engine.
  std::shared_ptr<const void> internal;
};

}  // namespace twb::css
