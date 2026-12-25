#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "css/values.h"

namespace twb::css {

// X(name, CSS name, inherited). In the order in which they are computed: what
// others depend on comes first.
#define TWB_CSS_LONGHANDS(X)                            \
  X(Direction, "direction", true)                       \
  X(FontFamily, "font-family", true)                    \
  X(FontSize, "font-size", true)                        \
  X(Color, "color", true)                               \
  X(FontWeight, "font-weight", true)                    \
  X(FontStyle, "font-style", true)                      \
  X(LineHeight, "line-height", true)                    \
  X(LetterSpacing, "letter-spacing", true)              \
  X(WordSpacing, "word-spacing", true)                  \
  X(TextIndent, "text-indent", true)                    \
  X(TextAlign, "text-align", true)                      \
  X(TextTransform, "text-transform", true)              \
  X(WhiteSpace, "white-space", true)                    \
  X(OverflowWrap, "overflow-wrap", true)                \
  X(WordBreak, "word-break", true)                      \
  X(TabSize, "tab-size", true)                          \
  X(Visibility, "visibility", true)                     \
  X(ListStyleType, "list-style-type", true)             \
  X(ListStylePosition, "list-style-position", true)     \
  X(ListStyleImage, "list-style-image", true)           \
  X(Cursor, "cursor", true)                             \
  X(BorderCollapse, "border-collapse", true)            \
  X(BorderSpacingX, "-webkit-border-horizontal-spacing", true) \
  X(BorderSpacingY, "-webkit-border-vertical-spacing", true)   \
  X(CaptionSide, "caption-side", true)                  \
  X(EmptyCells, "empty-cells", true)                    \
  X(TextShadow, "text-shadow", true)                    \
  X(TextUnderlineOffset, "text-underline-offset", true) \
  X(ImageRendering, "image-rendering", true)            \
  X(PointerEvents, "pointer-events", true)              \
  X(CaretColor, "caret-color", true)                    \
  X(TextFillColor, "-webkit-text-fill-color", true)     \
  X(AccentColor, "accent-color", true)                  \
  X(Fill, "fill", true) \
  X(FillOpacity, "fill-opacity", true) \
  X(FillRule, "fill-rule", true) \
  X(ClipRule, "clip-rule", true) \
  X(Stroke, "stroke", true) \
  X(StrokeWidth, "stroke-width", true) \
  X(StrokeLinecap, "stroke-linecap", true) \
  X(StrokeLinejoin, "stroke-linejoin", true) \
  X(StrokeMiterlimit, "stroke-miterlimit", true) \
  X(StrokeDasharray, "stroke-dasharray", true) \
  X(StrokeDashoffset, "stroke-dashoffset", true) \
  X(StrokeOpacity, "stroke-opacity", true) \
  X(PaintOrder, "paint-order", true) \
  X(MarkerStart, "marker-start", true) \
  X(MarkerMid, "marker-mid", true) \
  X(MarkerEnd, "marker-end", true) \
  X(TextAnchor, "text-anchor", true) \
  X(DominantBaseline, "dominant-baseline", true) \
  X(ShapeRendering, "shape-rendering", true) \
  X(TextRendering, "text-rendering", true) \
  X(ColorInterpolation, "color-interpolation", true) \
  X(ColorInterpolationFilters, "color-interpolation-filters", true) \
  X(TableLayout, "table-layout", false)                 \
  X(Display, "display", false)                          \
  X(Position, "position", false)                        \
  X(Float, "float", false)                              \
  X(Clear, "clear", false)                              \
  X(BoxSizing, "box-sizing", false)                     \
  X(Appearance, "appearance", false)                    \
  X(OverflowX, "overflow-x", false)                     \
  X(OverflowY, "overflow-y", false)                     \
  X(Width, "width", false)                              \
  X(Height, "height", false)                            \
  X(MinWidth, "min-width", false)                       \
  X(MinHeight, "min-height", false)                     \
  X(MaxWidth, "max-width", false)                       \
  X(MaxHeight, "max-height", false)                     \
  X(AspectRatio, "aspect-ratio", false)                 \
  X(FlexDirection, "flex-direction", false)             \
  X(FlexWrap, "flex-wrap", false)                       \
  X(FlexGrow, "flex-grow", false)                       \
  X(FlexShrink, "flex-shrink", false)                   \
  X(FlexBasis, "flex-basis", false)                     \
  X(Order, "order", false)                              \
  X(AlignContent, "align-content", false)               \
  X(JustifyContent, "justify-content", false)           \
  X(AlignItems, "align-items", false)                   \
  X(JustifyItems, "justify-items", false)               \
  X(AlignSelf, "align-self", false)                     \
  X(JustifySelf, "justify-self", false)                 \
  X(RowGap, "row-gap", false)                           \
  X(ColumnGap, "column-gap", false)                     \
  X(GridTemplateRows, "grid-template-rows", false)      \
  X(GridTemplateColumns, "grid-template-columns", false)\
  X(GridTemplateAreas, "grid-template-areas", false)    \
  X(GridAutoRows, "grid-auto-rows", false)              \
  X(GridAutoColumns, "grid-auto-columns", false)        \
  X(GridAutoFlow, "grid-auto-flow", false)              \
  X(GridRowStart, "grid-row-start", false)              \
  X(GridColumnStart, "grid-column-start", false)        \
  X(GridRowEnd, "grid-row-end", false)                  \
  X(GridColumnEnd, "grid-column-end", false)            \
  X(MarginTop, "margin-top", false)                     \
  X(MarginRight, "margin-right", false)                 \
  X(MarginBottom, "margin-bottom", false)               \
  X(MarginLeft, "margin-left", false)                   \
  X(PaddingTop, "padding-top", false)                   \
  X(PaddingRight, "padding-right", false)               \
  X(PaddingBottom, "padding-bottom", false)             \
  X(PaddingLeft, "padding-left", false)                 \
  X(Top, "top", false)                                  \
  X(Right, "right", false)                              \
  X(Bottom, "bottom", false)                            \
  X(Left, "left", false)                                \
  X(BorderTopWidth, "border-top-width", false)          \
  X(BorderRightWidth, "border-right-width", false)      \
  X(BorderBottomWidth, "border-bottom-width", false)    \
  X(BorderLeftWidth, "border-left-width", false)        \
  X(BorderTopStyle, "border-top-style", false)          \
  X(BorderRightStyle, "border-right-style", false)      \
  X(BorderBottomStyle, "border-bottom-style", false)    \
  X(BorderLeftStyle, "border-left-style", false)        \
  X(BorderTopColor, "border-top-color", false)          \
  X(BorderRightColor, "border-right-color", false)      \
  X(BorderBottomColor, "border-bottom-color", false)    \
  X(BorderLeftColor, "border-left-color", false)        \
  X(RadiusTopLeft, "border-top-left-radius", false)     \
  X(RadiusTopRight, "border-top-right-radius", false)   \
  X(RadiusBottomRight, "border-bottom-right-radius", false) \
  X(RadiusBottomLeft, "border-bottom-left-radius", false)   \
  X(BackgroundColor, "background-color", false)         \
  X(BackgroundImage, "background-image", false)         \
  X(BackgroundPositionX, "background-position-x", false)\
  X(BackgroundPositionY, "background-position-y", false)\
  X(BackgroundSize, "background-size", false)           \
  X(BackgroundRepeat, "background-repeat", false)       \
  X(BackgroundAttachment, "background-attachment", false)\
  X(BackgroundOrigin, "background-origin", false)       \
  X(BackgroundClip, "background-clip", false)           \
  X(BackgroundBlendMode, "background-blend-mode", false)\
  X(MaskImage, "mask-image", false)                     \
  X(MaskPosition, "mask-position", false)               \
  X(MaskSize, "mask-size", false)                       \
  X(MaskRepeat, "mask-repeat", false)                   \
  X(MaskOrigin, "mask-origin", false)                   \
  X(MaskClip, "mask-clip", false)                       \
  X(MaskComposite, "mask-composite", false)             \
  X(MaskMode, "mask-mode", false)                       \
  X(BoxShadow, "box-shadow", false)                     \
  X(Filter, "filter", false)                            \
  X(BackdropFilter, "backdrop-filter", false)           \
  X(MixBlendMode, "mix-blend-mode", false)              \
  X(Isolation, "isolation", false)                      \
  X(Transform, "transform", false)                      \
  X(TransformOrigin, "transform-origin", false)         \
  X(TransformBox, "transform-box", false)               \
  X(TransformStyle, "transform-style", false)           \
  X(BackfaceVisibility, "backface-visibility", false)   \
  X(Perspective, "perspective", false)                  \
  X(PerspectiveOrigin, "perspective-origin", false)     \
  X(Translate, "translate", false)                      \
  X(Rotate, "rotate", false)                            \
  X(Scale, "scale", false)                              \
  X(ClipPath, "clip-path", false)                       \
  X(ObjectFit, "object-fit", false)                     \
  X(ObjectPosition, "object-position", false)           \
  X(BorderImageSource, "border-image-source", false)    \
  X(BorderImageSlice, "border-image-slice", false)      \
  X(BorderImageWidth, "border-image-width", false)      \
  X(BorderImageOutset, "border-image-outset", false)    \
  X(BorderImageRepeat, "border-image-repeat", false)    \
  X(OutlineWidth, "outline-width", false)               \
  X(OutlineStyle, "outline-style", false)               \
  X(OutlineColor, "outline-color", false)               \
  X(OutlineOffset, "outline-offset", false)             \
  X(TextOverflow, "text-overflow", false)               \
  X(LineClamp, "-webkit-line-clamp", false)             \
  X(UserSelect, "user-select", false)                   \
  X(ScrollBehavior, "scroll-behavior", false)           \
  X(ScrollbarWidth, "scrollbar-width", false)           \
  X(OverscrollBehaviorX, "overscroll-behavior-x", false) \
  X(OverscrollBehaviorY, "overscroll-behavior-y", false) \
  X(WillChange, "will-change", false)                   \
  X(CounterReset, "counter-reset", false)               \
  X(CounterIncrement, "counter-increment", false)       \
  X(CounterSet, "counter-set", false)                   \
  X(TransitionProperty, "transition-property", false)   \
  X(TransitionDuration, "transition-duration", false)   \
  X(TransitionTimingFunction, "transition-timing-function", false)\
  X(TransitionDelay, "transition-delay", false)         \
  X(TransitionBehavior, "transition-behavior", false)   \
  X(AnimationName, "animation-name", false)             \
  X(AnimationDuration, "animation-duration", false)     \
  X(AnimationTimingFunction, "animation-timing-function", false)\
  X(AnimationDelay, "animation-delay", false)           \
  X(AnimationIterationCount, "animation-iteration-count", false)\
  X(AnimationDirection, "animation-direction", false)   \
  X(AnimationFillMode, "animation-fill-mode", false)    \
  X(AnimationPlayState, "animation-play-state", false)  \
  X(AnimationComposition, "animation-composition", false)\
  X(TextDecorationLine, "text-decoration-line", false)  \
  X(TextDecorationColor, "text-decoration-color", false) \
  X(TextDecorationStyle, "text-decoration-style", false) \
  X(TextDecorationThickness, "text-decoration-thickness", false) \
  X(VectorEffect, "vector-effect", false) \
  X(StopColor, "stop-color", false) \
  X(StopOpacity, "stop-opacity", false) \
  X(FloodColor, "flood-color", false) \
  X(FloodOpacity, "flood-opacity", false) \
  X(LightingColor, "lighting-color", false) \
  X(AlignmentBaseline, "alignment-baseline", false) \
  X(BaselineShift, "baseline-shift", false) \
  X(MaskType, "mask-type", false) \
  X(Cx, "cx", false) \
  X(Cy, "cy", false) \
  X(R, "r", false) \
  X(X, "x", false) \
  X(Y, "y", false) \
  X(Rx, "rx", false) \
  X(Ry, "ry", false) \
  X(D, "d", false) \
  X(VerticalAlign, "vertical-align", false)             \
  X(Opacity, "opacity", false)                          \
  X(ZIndex, "z-index", false)                           \
  X(Content, "content", false)

enum class Prop : uint16_t {
#define X(name, css, inherited) name,
  TWB_CSS_LONGHANDS(X)
#undef X
  // Longhands that stand for one of the above, depending on the direction.
  MarginInlineStart, MarginInlineEnd, PaddingInlineStart, PaddingInlineEnd, InsetInlineStart,
  InsetInlineEnd, BorderInlineStartWidth, BorderInlineEndWidth, BorderInlineStartStyle,
  BorderInlineEndStyle, BorderInlineStartColor, BorderInlineEndColor, RadiusStartStart,
  RadiusStartEnd, RadiusEndEnd, RadiusEndStart,
  // Shorthands.
  All, Margin, MarginInline, MarginBlock, Padding, PaddingInline, PaddingBlock, Inset, InsetInline,
  InsetBlock, Border, BorderTop, BorderRight, BorderBottom, BorderLeft, BorderInline,
  BorderBlock, BorderInlineStart, BorderInlineEnd, BorderWidth, BorderStyle, BorderColor,
  BorderInlineWidth, BorderInlineStyle, BorderInlineColor, BorderBlockWidth, BorderBlockStyle,
  BorderBlockColor, BorderRadius, BorderSpacing, Flex, FlexFlow, Gap, PlaceContent, PlaceItems, PlaceSelf, OverscrollBehavior, Marker,
  Grid, GridTemplate, GridArea, GridRow, GridColumn, Background,
  BackgroundPosition, Mask, BorderImage, Outline, Transition, Animation, Font, ListStyle, TextDecoration, Overflow,
  // --anything
  Custom,
};
constexpr size_t kPhysicalCount = static_cast<size_t>(Prop::MarginInlineStart);

enum class Wide : uint8_t { None, Inherit, Initial, Unset, Revert, RevertLayer };

struct Declaration {
  Prop prop = Prop::All;  // never a shorthand
  Wide wide = Wide::None;
  bool important = false;
  bool quirk = false;  // valid only in quirks mode
  Value value;
  // Set for custom properties, and where `value` depends on references.
  std::shared_ptr<const RawValue> raw;
};

struct DeclarationBlock {
  std::vector<Declaration> list;
  bool hasImportant = false, hasNormal = false, hasDirection = false;

  void add(Declaration d);
};

// Case-insensitive; Custom for names that start with two dashes.
std::optional<Prop> propertyFromName(std::string_view name);
// "" for Custom.
std::string_view nameOf(Prop prop);
// How a keyword of the property is written, or "".
std::string_view keywordName(Prop longhand, uint8_t keyword);
std::string alignmentText(Alignment a);
// The longhands that a property sets: itself if it is one.
std::span<const Prop> longhandsOf(Prop prop);
bool isInherited(Prop longhand);
Prop toPhysical(Prop longhand, Direction direction);

// Parses a value without CSS-wide keywords and references, and appends the
// longhands it sets. Appends nothing if the value is invalid.
bool parseValue(Prop prop, Tokens value, ParseContext& context, std::vector<Declaration>& out);
// Parses everything after the colon. False if the declaration is to be ignored.
bool parseDeclaration(std::string_view name, Tokens value, ParseContext& context,
                      DeclarationBlock& out);
Wide wideKeyword(Tokens value);

// How the block-level children of an element are aligned, as by <center>.
enum class BlockAlign : uint8_t { None, Left, Right, Center };

struct ComputeContext {
  const ComputedStyle* parent = nullptr;  // null for the root element
  const dom::Element* element = nullptr;
  LengthContext lengths;       // em: the element's own font size once it is known
  BlockAlign blockAlign{};     // changed by text-align
  bool hasContent = false;     // set by content
};

const ComputedStyle& initialStyle();
void applyValue(Prop physical, const Value& value, ComputeContext& context, ComputedStyle& style);
Value valueOf(std::vector<Term> terms);
void copyProperty(Prop physical, const ComputedStyle& from, ComputedStyle& to);

}  // namespace twb::css
