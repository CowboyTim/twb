#include <algorithm>
#include <charconv>
#include <climits>
#include <map>
#include <unordered_map>

#include "css/properties.h"
#include "css/terms.h"
#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/layout.h"

namespace twb::layout {

using namespace css;

bool Box::isInlineLevel() const {
  if (kind != Kind::Block && kind != Kind::Replaced) return true;
  if (isItem || isOutOfFlow()) return false;
  if (anonymous) return style->display == Display::InlineTable;
  switch (style->display) {
    case Display::Inline:
    case Display::InlineBlock:
    case Display::InlineFlex:
    case Display::InlineGrid:
    case Display::InlineTable:
      return !isFloating();
    default:
      return false;
  }
}

bool isImage(const dom::Element& e) { return e.isHtml("img") || dom::isInput(e, dom::InputType::Image); }

bool Box::isFormattingRoot() const {
  if (!parent || isItem || inside != Inside::Flow) return true;
  if (anonymous) return false;
  if (isFloating() || isOutOfFlow() || isInlineLevel()) return true;
  if (style->overflowX != Overflow::Visible && style->overflowX != Overflow::Clip) return true;
  if (style->alignContent.kind != Alignment::Kind::Normal) return true;
  switch (style->display) {
    case Display::FlowRoot:
    case Display::Flex:
    case Display::Grid:
    case Display::Table:
    case Display::TableCell:
    case Display::TableCaption:
      return true;
    default:
      return false;
  }
}

namespace {

// Deeper elements get no boxes. Layout recurses, and nobody nests this deep
// except to exhaust the stack.
constexpr int kMaxDepth = 400;

std::string alphabetic(int n, char first) {
  std::string out;
  for (; n > 0; n = (n - 1) / 26) out.insert(out.begin(), static_cast<char>(first + (n - 1) % 26));
  return out;
}

std::string roman(int n, bool upper) {
  static constexpr std::pair<int, const char*> kDigits[] = {
      {1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"}, {50, "l"},
      {40, "xl"},  {10, "x"},   {9, "ix"},  {5, "v"},    {4, "iv"},  {1, "i"}};
  std::string out;
  for (const auto& [value, digits] : kDigits) {
    for (; n >= value; n -= value) out += digits;
  }
  if (upper) std::transform(out.begin(), out.end(), out.begin(), [](char c) { return static_cast<char>(c - 32); });
  return out;
}

std::string counterText(ListStyleType type, int n) {
  switch (type) {
    case ListStyleType::None: return {};
    case ListStyleType::Disc: return "\u2022";
    case ListStyleType::Circle: return "\u25E6";
    case ListStyleType::Square: return "\u25AA";
    case ListStyleType::DecimalLeadingZero:
      return (n < 0 ? "-" : "") + std::string(n > -10 && n < 10 ? "0" : "") + std::to_string(std::abs(static_cast<int64_t>(n)));
    case ListStyleType::LowerAlpha:
    case ListStyleType::UpperAlpha:
      if (n > 0) return alphabetic(n, type == ListStyleType::LowerAlpha ? 'a' : 'A');
      break;
    case ListStyleType::LowerRoman:
    case ListStyleType::UpperRoman:
      if (n > 0 && n < 4000) return roman(n, type == ListStyleType::UpperRoman);
      break;
    case ListStyleType::Decimal:
      break;
  }
  return std::to_string(n);
}

// Empty for what is drawn as a shape.
std::string markerText(ListStyleType type, int n) {
  if (type == ListStyleType::None || type == ListStyleType::Disc || type == ListStyleType::Circle || type == ListStyleType::Square) return {};
  return counterText(type, n) + ".";
}

std::optional<int> integerAttribute(const dom::Element& e, std::string_view name) {
  const std::string* s = e.attribute(name);
  if (!s) return std::nullopt;
  std::string_view v = *s;
  while (!v.empty() && dom::isHtmlSpace(v.front())) v.remove_prefix(1);
  if (v.starts_with('+')) v.remove_prefix(1);
  int n = 0;
  if (std::from_chars(v.data(), v.data() + v.size(), n).ec != std::errc()) return std::nullopt;
  return n;
}

class Builder {
 public:
  Builder(const StyleEngine& styles, ImageProvider& images) : styles_(styles), images_(images) {}

  std::unique_ptr<Box> buildRoot(const dom::Element& element) {
    auto style = std::make_shared<ComputedStyle>(styles_.styleFor(element, nullptr));
    if (style->display == Display::None) return nullptr;
    if (element.ns() == dom::Namespace::Svg && element.name() == "svg") return buildPicture(element, std::move(style));
    auto box = std::make_unique<Box>();
    box->node = &element;
    box->style = style;
    box->inside = insideOf(*style);
    fill(*box, element, 0);
    arrange(*box);
    return box;
  }

 private:
  using Style = std::shared_ptr<const ComputedStyle>;

  // A document that is a picture. It fills the window, unless it has a size.
  static std::unique_ptr<Box> buildPicture(const dom::Element& svg, std::shared_ptr<ComputedStyle> style) {
    css::Length all;
    all.isAuto = false;
    all.percent = 100;
    ComputedStyle around = ComputedStyle::inheritedFrom(*style);
    around.display = Display::Block;
    around.height = all;
    auto box = make(Box::Kind::Block, &svg, std::make_shared<ComputedStyle>(std::move(around)));
    box->anonymous = true;
    style->display = Display::Block;
    if (style->width.isAuto) style->width = all;
    if (style->height.isAuto) style->height = all;
    add(*box, make(Box::Kind::Replaced, &svg, std::move(style)));
    return box;
  }

  static std::unique_ptr<Box> make(Box::Kind kind, const dom::Node* node,
                                   std::shared_ptr<const ComputedStyle> style) {
    auto b = std::make_unique<Box>();
    b->kind = kind;
    b->node = node;
    b->style = std::move(style);
    return b;
  }

  static Box& add(Box& parent, std::unique_ptr<Box> child) {
    child->parent = &parent;
    child->isItem = parent.inside != Box::Inside::Flow && !child->isOutOfFlow();
    // Decorations reach everything inside except boxes that stand on their own.
    if (!child->isFloating() && !child->isOutOfFlow() &&
        !(child->kind == Box::Kind::Block && child->isInlineLevel())) {
      child->decorations.insert(child->decorations.begin(), parent.decorations.begin(),
                                parent.decorations.end());
    }
    parent.children.push_back(std::move(child));
    return *parent.children.back();
  }

  static void addOwnDecoration(Box& box) {
    const ComputedStyle& s = *box.style;
    if (!s.textDecoration.underline && !s.textDecoration.overline && !s.textDecoration.lineThrough) return;
    Decoration d{s.textDecoration, {}, {}, {}};
    const auto length = [&](Prop prop) {
      const Term& t = termsOf(s, prop)[0];
      return t.is(Term::Kind::Length) ? std::optional(t.toLength().resolve(s.fontSize)) : std::nullopt;
    };
    const Term& look = termsOf(s, Prop::TextDecorationStyle)[0];
    using Look = Decoration::Look;
    d.look = look.isWord("double") ? Look::Double : look.isWord("dotted") ? Look::Dotted : look.isWord("dashed") ? Look::Dashed : look.isWord("wavy") ? Look::Wavy : Look::Solid;
    d.thickness = length(Prop::TextDecorationThickness);
    d.offset = length(Prop::TextUnderlineOffset);
    box.decorations.push_back(d);
  }

  static void addText(Box& parent, const dom::Node& node, std::string text, const Style& style) {
    if (text.empty()) return;
    auto box = make(Box::Kind::Text, &node, style);
    box->text = std::move(text);
    add(parent, std::move(box));
  }

  static void addText(Box& parent, const dom::Node& node, std::string text) {
    addText(parent, node, std::move(text), parent.style);
  }

  // Whether an element with this style becomes part of a line rather than a box
  // of its own. Items of containers never do.
  static bool isInlineBox(const Box& parent, const ComputedStyle& style) {
    const bool outOfFlow = style.position == Position::Absolute || style.position == Position::Fixed;
    return style.display == Display::Inline && !outOfFlow &&
           (style.floating == Float::None && parent.inside == Box::Inside::Flow);
  }

  static Box::Inside insideOf(const ComputedStyle& style) {
    switch (style.display) {
      case Display::Flex:
      case Display::InlineFlex: return Box::Inside::Flex;
      case Display::Grid:
      case Display::InlineGrid: return Box::Inside::Grid;
      case Display::Table:
      case Display::InlineTable: return Box::Inside::Table;
      case Display::TableRowGroup:
      case Display::TableHeaderGroup:
      case Display::TableFooterGroup: return Box::Inside::TableGroup;
      case Display::TableRow: return Box::Inside::TableRow;
      case Display::TableColumnGroup:
      case Display::TableColumn: return Box::Inside::TableColumns;
      default: return Box::Inside::Flow;
    }
  }

  // `around` is the style that is inherited.
  void addPseudo(Box& parent, const dom::Element& e, PseudoElement which, const Style& around, int depth) {
    auto style = styles_.styleForPseudo(e, which, *around);
    if (!style || style->display == Display::None) return;
    count(*style, depth + 1);
    if (style->display == Display::Contents) {
      addGenerated(parent, e, std::make_shared<ComputedStyle>(std::move(*style)));
      return;
    }
    const bool isInline = isInlineBox(parent, *style);
    auto box = make(isInline ? Box::Kind::Inline : Box::Kind::Block, &e,
                    std::make_shared<ComputedStyle>(std::move(*style)));
    box->pseudo = which;
    addOwnDecoration(*box);
    box->inside = insideOf(*box->style);
    Box& added = add(parent, std::move(box));
    if (which == PseudoElement::FileButton) {
      addText(added, e, "Browse\u2026");
    } else {
      addGenerated(added, e, added.style);
    }
    if (!isInline) arrange(added);
  }

  void addGenerated(Box& box, const dom::Element& e, const Style& style) {
    const std::string& all = style->content;
    std::string text;
    size_t at = 0;
    if (style->contentInserts) {
      for (const ContentInsert& i : *style->contentInserts) {
        text += all.substr(at, i.at - at);
        at = i.at;
        if (i.kind != ContentInsert::Kind::Image) {
          text += valueOf(i);
          continue;
        }
        addText(box, e, std::exchange(text, {}), style);
        addImage(box, e, *style, i.name);
      }
    }
    addText(box, e, text + all.substr(at), style);
  }

  void addImage(Box& box, const dom::Element& e, const ComputedStyle& around, const std::string& url) {
    if (images_.backgroundFor(url).id == 0) return;
    auto image = make(Box::Kind::Replaced, &e, std::make_shared<ComputedStyle>(ComputedStyle::inheritedFrom(around)));
    image->anonymous = true;
    image->image = url;
    add(box, std::move(image));
  }

  // ---- Counters ----

  // An element counts in the scope that is nearest: its own, or one that was made by an
  // element before it, or before something around it.
  void count(const ComputedStyle& s, int depth) {
    const auto each = [&](Prop prop, int otherwise, const auto& then) {
      if (isInitial(s, prop)) return;
      const Terms& t = termsOf(s, prop);
      for (size_t i = 0; i < t.size(); ++i) {
        if (!t[i].is(Term::Kind::Word) || t[i].text == "none") continue;
        const bool hasNumber = i + 1 < t.size() && t[i + 1].is(Term::Kind::Number);
        then(scopes_[t[i].text], hasNumber ? static_cast<int>(std::clamp(t[i + 1].number, -2147483647.0, 2147483647.0)) : otherwise);
      }
    };
    each(Prop::CounterReset, 0, [&](std::vector<Scope>& all, int n) { open(all, depth, n); });
    each(Prop::CounterIncrement, 1, [&](std::vector<Scope>& all, int n) {
      if (all.empty()) open(all, depth, 0);
      if (int& value = all.back().value; __builtin_add_overflow(value, n, &value)) value = n > 0 ? INT_MAX : INT_MIN;
    });
    each(Prop::CounterSet, 0, [&](std::vector<Scope>& all, int n) {
      if (all.empty()) open(all, depth, 0);
      all.back().value = n;
    });
  }

  struct Scope {
    int value = 0, depth = 0;
  };
  void open(std::vector<Scope>& all, int depth, int value) {
    if (all.empty() || all.back().depth != depth) {
      all.push_back({value, depth});
      deepest_ = std::max(deepest_, depth);
    } else {
      all.back().value = value;
    }
  }
  // What was made inside an element ends with it.
  void closeScopes(int depth) {
    if (deepest_ <= depth) return;
    for (auto& [name, all] : scopes_) {
      while (!all.empty() && all.back().depth > depth) all.pop_back();
    }
    deepest_ = depth;
  }

  std::string valueOf(const ContentInsert& i) {
    const auto it = scopes_.find(i.name);
    if (it == scopes_.end() || it->second.empty()) return counterText(i.style, 0);
    if (i.kind == ContentInsert::Kind::Counter) return counterText(i.style, it->second.back().value);
    std::string out;
    for (const Scope& s : it->second) out += (&s == &it->second.front() ? "" : i.separator) + counterText(i.style, s.value);
    return out;
  }

  void fill(Box& box, const dom::Element& e, int depth) {
    addOwnDecoration(box);
    addContents(box, e, box.style, depth);
  }

  void addContents(Box& box, const dom::Element& e, const Style& style, int depth) {
    addPseudo(box, e, PseudoElement::Before, style, depth);
    addChildren(box, e, style, depth);
    addPseudo(box, e, PseudoElement::After, style, depth);
    closeScopes(depth);
  }

  void addChildren(Box& box, const dom::Node& node, const Style& style, int depth) {
    if (depth >= kMaxDepth) return;
    for (const dom::Node* n = node.flatFirstChild(); n; n = n->flatNextSibling()) {
      if (const dom::Text* t = dom::asText(n)) {
        addText(box, *t, t->data, style);
      } else if (const dom::Element* e = dom::asElement(n)) {
        addElement(box, *e, style, depth + 1);
      }
    }
  }

  void addElement(Box& parent, const dom::Element& e, const Style& around, int depth) {
    auto style = std::make_shared<ComputedStyle>(styles_.styleFor(e, around.get()));
    if (style->display == Display::None) return;
    if (e.isHtml("ol") || e.isHtml("ul") || e.isHtml("menu")) open(scopes_["list-item"], depth, 0);
    count(*style, depth);
    if (e.isHtml("br")) {
      add(parent, make(Box::Kind::Break, &e, style));
      return;
    }
    if (e.isHtml("wbr")) {
      add(parent, make(Box::Kind::WordBreak, &e, style));
      return;
    }
    if (style->display == Display::Contents) {
      // Its contents take its place, with what they inherit from it.
      addContents(parent, e, style, depth);
      return;
    }
    // What has no table parts inside cannot be one either.
    if (isControl(e) || isReplaced(e)) {
      switch (style->display) {
        case Display::TableRowGroup:
        case Display::TableHeaderGroup:
        case Display::TableFooterGroup:
        case Display::TableRow:
        case Display::TableCell:
        case Display::TableColumnGroup:
        case Display::TableColumn:
        case Display::TableCaption: style->display = Display::Inline; break;
        default: break;
      }
    }
    // Controls are never split over lines.
    if ((isControl(e) || e.isHtml("button")) && style->display == Display::Inline) style->display = Display::InlineBlock;
    if (addReplaced(parent, e, style)) return;

    const bool isInline = isInlineBox(parent, *style);
    const bool isListItem = style->display == Display::ListItem;
    Box& box = add(parent, make(isInline ? Box::Kind::Inline : Box::Kind::Block, &e, style));
    if (!isControl(e) || (e.isHtml("select") && !dom::isDropDown(e))) box.inside = insideOf(*style);
    if (isListItem) {
      const int number = nextNumber(e);
      std::vector<Scope>& all = scopes_["list-item"];
      if (all.empty()) open(all, depth, 0);
      all.back().value = number;
      box.hasMarker = style->listStyleType != ListStyleType::None;
      box.marker = markerText(style->listStyleType, number);
      const Term& image = termsOf(*style, Prop::ListStyleImage)[0];
      if (const ImageInfo info = image.is(Term::Kind::Url) ? images_.backgroundFor(image.text) : ImageInfo{}; info.id != 0) {
        const bool isAnySize = !info.hasWidth && !info.hasHeight;
        box.hasMarker = true;
        box.markerImage = image.text;
        box.markerWidth = isAnySize ? style->fontSize : info.width;
        box.markerHeight = isAnySize ? style->fontSize : info.height;
      }
    }
    if (box.hasMarker && !box.markerImage.empty() && style->listStylePosition == ListStylePosition::Inside) {
      box.hasMarker = false;
      addImage(box, e, *style, box.markerImage);
      addText(box, e, "\u00a0");
    }
    if (box.hasMarker && style->listStylePosition == ListStylePosition::Inside) {
      box.hasMarker = false;
      addText(box, e, (box.marker.empty() ? counterText(style->listStyleType, 0) : box.marker) + "\u00a0");
    }
    if (!addControl(box, e, depth)) fill(box, e, depth);
    if (isInline) {
      wrapTableParts(box);
    } else {
      arrange(box);
    }
  }

  static void arrange(Box& box) {
    switch (box.inside) {
      case Box::Inside::Flow:
        wrapTableParts(box);
        return wrapInlines(box);
      case Box::Inside::Flex:
      case Box::Inside::Grid: return wrapText(box);
      case Box::Inside::Table: return completeTable(box);
      case Box::Inside::TableGroup:
        return wrapOthers(box, Display::TableRow, [](const Box& b) { return b.inside == Box::Inside::TableRow; });
      case Box::Inside::TableRow: return wrapOthers(box, Display::TableCell, isCell);
      case Box::Inside::TableColumns:
        std::erase_if(box.children, [](const auto& b) { return b->inside != Box::Inside::TableColumns; });
        return;
    }
  }

  // ---- Tables ----

  static bool isCell(const Box& b) {
    return b.kind == Box::Kind::Block && !b.isOutOfFlow() && b.style->display == Display::TableCell;
  }
  static bool isCaption(const Box& b) {
    return b.kind == Box::Kind::Block && !b.isOutOfFlow() && b.style->display == Display::TableCaption;
  }
  static bool isTablePart(const Box& b) {
    return b.inside == Box::Inside::TableGroup || b.inside == Box::Inside::TableRow ||
           b.inside == Box::Inside::TableColumns || isCell(b) || isCaption(b);
  }

  // Puts what does not belong into the parent as it is into anonymous boxes that do.
  template <typename Fits>
  static void wrapOthers(Box& box, Display display, Fits fits) {
    std::vector<std::unique_ptr<Box>> parts = std::move(box.children);
    box.children.clear();
    std::vector<std::unique_ptr<Box>> run;
    const auto flush = [&] {
      const bool blank = std::all_of(run.begin(), run.end(), [](const auto& b) { return isBlank(*b); });
      if (!blank) {
        box.children.push_back(wrap(box, run, display));
        arrange(*box.children.back());
      }
      run.clear();
    };
    for (auto& part : parts) {
      if (fits(*part) || (part->isOutOfFlow() && run.empty())) {
        flush();
        box.children.push_back(std::move(part));
      } else {
        run.push_back(std::move(part));
      }
    }
    flush();
  }

  static void completeTable(Box& box) {
    wrapOthers(box, Display::TableRow, [](const Box& b) { return isTablePart(b) && !isCell(b); });
  }

  // Makes a table around rows and cells that are in something else.
  static void wrapTableParts(Box& box) {
    if (std::none_of(box.children.begin(), box.children.end(), [](const auto& b) { return isTablePart(*b); })) return;
    std::vector<std::unique_ptr<Box>> parts = std::move(box.children);
    box.children.clear();
    std::vector<std::unique_ptr<Box>> run;
    size_t used = 0;  // without the white space at the end
    const auto flush = [&] {
      std::vector<std::unique_ptr<Box>> rest(std::make_move_iterator(run.begin() + static_cast<std::ptrdiff_t>(used)),
                                             std::make_move_iterator(run.end()));
      run.resize(used);
      if (used > 0) {
        const bool isInline = box.kind == Box::Kind::Inline;
        box.children.push_back(wrap(box, run, isInline ? Display::InlineTable : Display::Table));
        arrange(*box.children.back());
      }
      for (auto& b : rest) box.children.push_back(std::move(b));
      run.clear();
      used = 0;
    };
    for (auto& part : parts) {
      const bool isPart = isTablePart(*part);
      if (!isPart && (used == 0 || !isBlank(*part))) {
        flush();
        box.children.push_back(std::move(part));
        continue;
      }
      run.push_back(std::move(part));
      if (isPart) used = run.size();
    }
    flush();
  }

  // Makes items of the text between the children of a flex container or grid.
  static void wrapText(Box& box) {
    std::vector<std::unique_ptr<Box>> parts = std::move(box.children);
    box.children.clear();
    std::vector<std::unique_ptr<Box>> run;
    const auto flush = [&] {
      const bool isBlank = std::all_of(run.begin(), run.end(), [](const auto& b) {
        return b->kind == Box::Kind::Text && std::all_of(b->text.begin(), b->text.end(), dom::isHtmlSpace);
      });
      if (!isBlank) box.children.push_back(wrap(box, run));
      run.clear();
    };
    for (auto& part : parts) {
      if (part->kind == Box::Kind::Block || part->kind == Box::Kind::Replaced) {
        flush();
        box.children.push_back(std::move(part));
      } else {
        run.push_back(std::move(part));
      }
    }
    flush();
  }

  // An anonymous block with the boxes of `run`, which is left empty.
  static std::unique_ptr<Box> wrap(Box& parent, std::vector<std::unique_ptr<Box>>& run,
                                   Display display = Display::Block) {
    auto wrapper = std::make_unique<Box>();
    wrapper->anonymous = true;
    wrapper->node = parent.node;
    ComputedStyle style = ComputedStyle::inheritedFrom(*parent.style);
    style.display = display;
    style.minWidth = style.minHeight = Length::automatic();
    wrapper->inside = insideOf(style);
    wrapper->style = std::make_shared<ComputedStyle>(std::move(style));
    wrapper->parent = &parent;
    wrapper->isItem = parent.inside != Box::Inside::Flow;
    for (auto& child : run) {
      child->parent = wrapper.get();
      child->isItem = wrapper->inside != Box::Inside::Flow && !child->isOutOfFlow();
      wrapper->children.push_back(std::move(child));
    }
    run.clear();
    return wrapper;
  }

  static bool isReplaced(const dom::Element& e) {
    return isImage(e) || e.isHtml("iframe") || e.isHtml("video") || e.isHtml("canvas") || e.isHtml("embed") ||
           e.isHtml("object") || (e.ns() == dom::Namespace::Svg && e.name() == "svg");
  }

  // Elements whose content is not made of boxes. Returns false for others.
  bool addReplaced(Box& parent, const dom::Element& e, const std::shared_ptr<ComputedStyle>& style) {
    if (isImage(e)) {
      const std::string* alt = e.attribute("alt");
      if (images_.imageFor(e).failed && alt) {
        // The text takes the place of the image.
        Box& box = add(parent, make(isInlineBox(parent, *style) ? Box::Kind::Inline : Box::Kind::Block, &e, style));
        addText(box, e, *alt);
        if (box.kind == Box::Kind::Block) arrange(box);
        return true;
      }
    } else if (!isReplaced(e)) {
      return false;
    } else if (e.isHtml("object") && e.firstChild()) {
      return false;  // show the fallback
    }
    add(parent, make(Box::Kind::Replaced, &e, style));
    return true;
  }

  // Numbers list items as they are met, separately for each parent.
  int nextNumber(const dom::Element& item) {
    const dom::Element* list = item.parentElement();
    const auto [it, isNew] = counters_.try_emplace(list);
    Counter& c = it->second;
    if (isNew && list && list->isHtml("ol")) {
      if (list->hasAttribute("reversed")) {
        c.step = -1;
        c.next = 0;
        for (const dom::Element* e = list->firstElementChild(); e; e = e->nextElement()) {
          c.next += e->isHtml("li");
        }
      }
      if (const auto start = integerAttribute(*list, "start")) c.next = *start;
    }
    if (const auto value = integerAttribute(item, "value")) c.next = *value;
    const int number = c.next;
    // Hostile numbers may be at the limits of int.
    if (!__builtin_add_overflow(c.next, c.step, &c.next)) return number;
    c.next = number;
    return number;
  }

  // ---- Form controls ----

  static bool isControl(const dom::Element& e) {
    return e.isHtml("input") || e.isHtml("textarea") || e.isHtml("select") || e.isHtml("meter") || e.isHtml("progress");
  }

  static void addDimText(Box& box, const dom::Element& e, const std::string& text) {
    if (text.empty()) return;
    auto child = make(Box::Kind::Text, &e, [&] {
      ComputedStyle s = ComputedStyle::inheritedFrom(*box.style);
      s.color.a = static_cast<uint8_t>(s.color.a * 0.55f);
      return std::make_shared<ComputedStyle>(std::move(s));
    }());
    child->text = text;
    add(box, std::move(child));
  }

  // Fills a control that has no content of its own to show. The painter adds what
  // is not text. Returns false for others.
  bool addControl(Box& box, const dom::Element& e, int depth) {
    if (!isControl(e)) return false;
    if (dom::isTextControl(e)) {
      auto child = make(Box::Kind::Text, &e, box.style);
      child->isControlText = true;
      // What cannot be seen at the end gives every line a height, also empty ones.
      child->text = shownText(e);
      const bool isEmpty = child->text.empty();
      child->text += "\u200B";
      add(box, std::move(child));
      if (isEmpty) addDimText(box, e, e.attributeOrEmpty("placeholder"));
      return true;
    }
    if (e.isHtml("select")) {
      if (!dom::isDropDown(e)) return false;
      const auto options = dom::optionsOf(e);
      const int index = dom::selectedIndex(e);
      const std::string label = index < 0 ? "" : dom::labelOf(*options[static_cast<size_t>(index)]);
      for (const dom::Element* o : options) {
        if (std::string l = dom::labelOf(*o); l.size() > box.widest.size()) box.widest = std::move(l);
      }
      addText(box, e, label.empty() ? "\u200B" : label);
      return true;
    }
    if (!e.isHtml("input")) return true;
    const std::string* value = e.attribute("value");
    switch (dom::inputType(e)) {
      case dom::InputType::Submit: addText(box, e, value ? *value : "Submit"); break;
      case dom::InputType::Reset: addText(box, e, value ? *value : "Reset"); break;
      case dom::InputType::Button: addText(box, e, value && !value->empty() ? *value : "\u200B"); break;
      case dom::InputType::File: {
        const auto& files = dom::filesOf(e);
        addPseudo(box, e, PseudoElement::FileButton, box.style, depth);
        addText(box, e, files.empty() ? "No file chosen" : files.size() == 1 ? files[0]->name : std::to_string(files.size()) + " files");
        break;
      }
      default: break;
    }
    return true;
  }

  static bool isBlank(const Box& b) {
    if (b.kind == Box::Kind::Inline) {
      return b.children.empty() ? false : std::all_of(b.children.begin(), b.children.end(), [](auto& c) { return isBlank(*c); });
    }
    if (b.kind != Box::Kind::Text) return false;
    const WhiteSpace ws = b.style->whiteSpace;
    if (ws != WhiteSpace::Normal && ws != WhiteSpace::Nowrap) return false;
    return std::all_of(b.text.begin(), b.text.end(), dom::isHtmlSpace);
  }

  static bool isBlockLevel(const Box& b) {
    return b.kind == Box::Kind::Block && !b.isInlineLevel() && !b.isFloating() && !b.isOutOfFlow();
  }
  static bool isBlockReplaced(const Box& b) {
    return b.kind == Box::Kind::Replaced && !b.isInlineLevel() && !b.isFloating() && !b.isOutOfFlow();
  }
  static bool containsBlock(const Box& inlineBox) {
    return std::any_of(inlineBox.children.begin(), inlineBox.children.end(), [](const auto& c) {
      return isBlockLevel(*c) || isBlockReplaced(*c) ||
             (c->kind == Box::Kind::Inline && containsBlock(*c));
    });
  }

  // Splits an inline that contains blocks, such as a link around a heading,
  // into inline pieces and blocks: <a>x<h1/>y</a> gives <a>x</a> <h1/> <a>y</a>.
  static void splitInline(std::unique_ptr<Box> box, std::vector<std::unique_ptr<Box>>& out) {
    if (box->kind != Box::Kind::Inline || !containsBlock(*box)) {
      out.push_back(std::move(box));
      return;
    }
    std::vector<std::unique_ptr<Box>> parts;
    for (auto& child : box->children) splitInline(std::move(child), parts);
    box->children.clear();
    const auto newPiece = [&] {
      auto piece = make(Box::Kind::Inline, box->node, box->style);
      piece->decorations = box->decorations;
      return piece;
    };
    std::unique_ptr<Box> piece;
    for (auto& part : parts) {
      if (isBlockLevel(*part) || isBlockReplaced(*part)) {
        if (piece) out.push_back(std::move(piece));
        out.push_back(std::move(part));
        continue;
      }
      if (!piece) piece = newPiece();
      part->parent = piece.get();
      piece->children.push_back(std::move(part));
    }
    if (piece) out.push_back(std::move(piece));
  }

  // Makes the children of a block either all blocks or all inline.
  static void wrapInlines(Box& box) {
    std::vector<std::unique_ptr<Box>> parts;
    for (auto& child : box.children) splitInline(std::move(child), parts);
    box.children.clear();
    const bool hasBlocks = std::any_of(parts.begin(), parts.end(), [](const auto& c) {
      return isBlockLevel(*c) || isBlockReplaced(*c);
    });
    if (!hasBlocks) {
      for (auto& part : parts) {
        part->parent = &box;
        box.children.push_back(std::move(part));
      }
      return;
    }
    std::vector<std::unique_ptr<Box>> run;
    const auto flush = [&] {
      // White space between blocks makes no line, but floats and positioned
      // boxes among it still count.
      const bool blank = std::all_of(run.begin(), run.end(), [](const auto& c) { return isBlank(*c); });
      if (!run.empty() && !blank) box.children.push_back(wrap(box, run));
      run.clear();
    };
    for (auto& part : parts) {
      if (isBlockLevel(*part) || isBlockReplaced(*part)) {
        flush();
        part->parent = &box;
        box.children.push_back(std::move(part));
      } else {
        run.push_back(std::move(part));
      }
    }
    flush();
  }

  struct Counter {
    int next = 1, step = 1;
  };

  const StyleEngine& styles_;
  ImageProvider& images_;
  std::unordered_map<const dom::Element*, Counter> counters_;  // of lists
  std::map<std::string, std::vector<Scope>> scopes_;           // of what the author counts, the innermost last
  int deepest_ = 0;                                            // at least as deep as any of them
};

// A panel on top of the page, in the style of the element that it belongs to.
std::unique_ptr<Box> makePanel(const dom::Element& e, const ComputedStyle& around, gfx::Color background) {
  auto style = std::make_shared<ComputedStyle>(ComputedStyle::inheritedFrom(around));
  style->display = Display::Block;
  style->boxSizing = BoxSizing::BorderBox;
  style->backgroundColor = background;
  style->color = gfx::Color::rgb(0x000000);
  style->visibility = Visibility::Visible;
  style->textAlign = TextAlign::Start;
  style->textIndent = {};
  style->whiteSpace = WhiteSpace::Normal;
  style->cursor = Cursor::Default;
  const BorderSide side{1, BorderStyle::Solid, gfx::Color::rgb(0x8A9099)};
  style->border = {side, side, side, side};
  auto box = std::make_unique<Box>();
  box->node = &e;
  box->style = std::move(style);
  return box;
}

Box& addRow(Box& panel, const dom::Element& e, const std::string& text) {
  auto style = std::make_shared<ComputedStyle>(ComputedStyle::inheritedFrom(*panel.style));
  style->display = Display::Block;
  style->padding = {Length::pixels(3), Length::pixels(8), Length::pixels(3), Length::pixels(8)};
  auto row = std::make_unique<Box>();
  row->node = &e;
  row->parent = &panel;
  row->style = style;
  auto child = std::make_unique<Box>();
  child->kind = Box::Kind::Text;
  child->node = &e;
  child->parent = row.get();
  child->style = std::move(style);
  child->text = text.empty() ? "\u200B" : text;
  row->children.push_back(std::move(child));
  panel.children.push_back(std::move(row));
  return *panel.children.back();
}

}  // namespace

std::unique_ptr<Box> buildList(const dom::Element& select, const ComputedStyle& around, int highlighted) {
  auto panel = makePanel(select, around, gfx::Color::rgb(0xFFFFFF));
  // Rows have a style of their own that nobody else uses yet.
  const auto styleOf = [](Box& row) -> ComputedStyle& { return const_cast<ComputedStyle&>(*row.style); };
  const dom::Element* group = nullptr;
  int index = 0;
  for (const dom::Element* o : dom::optionsOf(select)) {
    const dom::Element* parent = o->parentElement();
    if (parent != &select && parent != group && parent->isHtml("optgroup")) {
      Box& row = addRow(*panel, *parent, parent->attributeOrEmpty("label"));
      styleOf(row).fontWeight = 700;
      styleOf(row).whiteSpace = WhiteSpace::Pre;
    }
    group = parent;
    Box& row = addRow(*panel, *o, dom::labelOf(*o));
    ComputedStyle& s = styleOf(row);
    s.whiteSpace = WhiteSpace::Pre;
    if (parent != &select) s.padding.left = Length::pixels(20);
    if (dom::isDisabled(*o)) {
      s.color = gfx::Color::rgb(0x808080);
    } else if (index == highlighted) {
      s.backgroundColor = gfx::Color::rgb(0x0075FF);
      s.color = gfx::Color::rgb(0xFFFFFF);
    }
    ++index;
  }
  return panel;
}

std::unique_ptr<Box> buildMessage(const dom::Element& about, const ComputedStyle& around, const std::string& text) {
  auto panel = makePanel(about, around, gfx::Color::rgb(0xFFF8DC));
  auto style = std::make_shared<ComputedStyle>(*panel->style);
  style->fontFamilies = {"sans-serif"};
  style->fontSize = 13;
  style->fontWeight = 400;
  style->italic = false;
  style->letterSpacing = 0;
  style->lineHeight = {};
  style->maxWidth = Length::pixels(320);
  panel->style = std::move(style);
  addRow(*panel, about, text);
  return panel;
}

std::unique_ptr<Box> buildBoxes(const dom::Document& document, const StyleEngine& styles,
                                ImageProvider& images) {
  const dom::Element* root = document.documentElement();
  return root ? Builder(styles, images).buildRoot(*root) : nullptr;
}

}  // namespace twb::layout
