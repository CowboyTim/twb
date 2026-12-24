#include <algorithm>
#include <charconv>
#include <unordered_map>

#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/layout.h"

namespace twb::layout {

using namespace css;

bool Box::isInlineLevel() const {
  if (kind != Kind::Block && kind != Kind::Replaced) return true;
  if (anonymous || isOutOfFlow()) return false;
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
  if (!parent) return true;
  if (anonymous) return false;
  if (isFloating() || isOutOfFlow() || isInlineLevel()) return true;
  if (style->overflowX != Overflow::Visible && style->overflowX != Overflow::Clip) return true;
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

std::string markerText(ListStyleType type, int n) {
  switch (type) {
    case ListStyleType::None:
    case ListStyleType::Disc:
    case ListStyleType::Circle:
    case ListStyleType::Square:
      return {};
    case ListStyleType::DecimalLeadingZero:
      return (n >= 0 && n < 10 ? "0" : "") + std::to_string(n) + ".";
    case ListStyleType::LowerAlpha:
    case ListStyleType::UpperAlpha:
      if (n > 0) return alphabetic(n, type == ListStyleType::LowerAlpha ? 'a' : 'A') + ".";
      break;
    case ListStyleType::LowerRoman:
    case ListStyleType::UpperRoman:
      if (n > 0 && n < 4000) return roman(n, type == ListStyleType::UpperRoman) + ".";
      break;
    case ListStyleType::Decimal:
      break;
  }
  return std::to_string(n) + ".";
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
    auto box = std::make_unique<Box>();
    box->node = &element;
    box->style = style;
    fill(*box, element, 0);
    wrapInlines(*box);
    return box;
  }

 private:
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
    const TextDecoration& d = box.style->textDecoration;
    if (d.underline || d.overline || d.lineThrough) box.decorations.push_back(d);
  }

  static void addText(Box& parent, const dom::Node& node, std::string text) {
    if (text.empty()) return;
    auto box = make(Box::Kind::Text, &node, parent.style);
    box->text = std::move(text);
    add(parent, std::move(box));
  }

  void addPseudo(Box& parent, const dom::Element& e, PseudoElement which) {
    auto style = styles_.styleForPseudo(e, which, *parent.style);
    if (!style || style->display == Display::None) return;
    std::string content = style->content;
    const bool isInline = style->display == Display::Inline &&
                          style->floating == Float::None &&
                          style->position != Position::Absolute && style->position != Position::Fixed;
    auto box = make(isInline ? Box::Kind::Inline : Box::Kind::Block, &e,
                    std::make_shared<ComputedStyle>(std::move(*style)));
    addOwnDecoration(*box);
    addText(add(parent, std::move(box)), e, std::move(content));
  }

  void fill(Box& box, const dom::Element& e, int depth) {
    addOwnDecoration(box);
    addPseudo(box, e, PseudoElement::Before);
    addChildren(box, e, depth);
    addPseudo(box, e, PseudoElement::After);
  }

  void addChildren(Box& box, const dom::Node& node, int depth) {
    if (depth >= kMaxDepth) return;
    for (const dom::Node* n = node.firstChild(); n; n = n->nextSibling()) {
      if (const dom::Text* t = dom::asText(n)) {
        addText(box, *t, t->data);
      } else if (const dom::Element* e = dom::asElement(n)) {
        addElement(box, *e, depth + 1);
      }
    }
  }

  void addElement(Box& parent, const dom::Element& e, int depth) {
    auto style = std::make_shared<ComputedStyle>(styles_.styleFor(e, parent.style.get()));
    if (style->display == Display::None) return;
    if (e.isHtml("br")) {
      add(parent, make(Box::Kind::Break, &e, style));
      return;
    }
    if (e.isHtml("wbr")) {
      add(parent, make(Box::Kind::WordBreak, &e, style));
      return;
    }
    if (style->display == Display::Contents) {
      // No box, but its style is inherited, so text needs an inline one.
      style->display = Display::Inline;
    }
    // Controls are never split over lines.
    if ((isControl(e) || e.isHtml("button")) && style->display == Display::Inline) style->display = Display::InlineBlock;
    if (addReplaced(parent, e, style)) return;

    const bool isInline = style->display == Display::Inline && style->floating == Float::None &&
                          style->position != Position::Absolute &&
                          style->position != Position::Fixed;
    const bool isListItem = style->display == Display::ListItem;
    Box& box = add(parent, make(isInline ? Box::Kind::Inline : Box::Kind::Block, &e, style));
    if (isListItem && style->listStyleType != ListStyleType::None) {
      box.hasMarker = true;
      box.marker = markerText(style->listStyleType, nextNumber(e));
    }
    if (box.hasMarker && style->listStylePosition == ListStylePosition::Inside) {
      box.hasMarker = false;
      const char* bullet = style->listStyleType == ListStyleType::Circle   ? "\u25E6"
                           : style->listStyleType == ListStyleType::Square ? "\u25AA"
                                                                           : "\u2022";
      addText(box, e, (box.marker.empty() ? bullet : box.marker) + "\u00a0");
    }
    if (!addControl(box, e)) fill(box, e, depth);
    if (!isInline) wrapInlines(box);
  }

  // Elements whose content is not made of boxes. Returns false for others.
  bool addReplaced(Box& parent, const dom::Element& e, const std::shared_ptr<ComputedStyle>& style) {
    if (isImage(e)) {
      const std::string* alt = e.attribute("alt");
      if (images_.imageFor(e).failed && alt) {
        // The text takes the place of the image.
        Box& box = add(parent, make(style->display == Display::Inline ? Box::Kind::Inline
                                                                      : Box::Kind::Block, &e, style));
        addText(box, e, *alt);
        if (box.kind == Box::Kind::Block) wrapInlines(box);
        return true;
      }
    } else if (!(e.isHtml("iframe") || e.isHtml("video") || e.isHtml("canvas") ||
                 e.isHtml("embed") || e.isHtml("object") ||
                 (e.ns() == dom::Namespace::Svg && e.name() == "svg"))) {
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
  bool addControl(Box& box, const dom::Element& e) {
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
      case dom::InputType::File: addDimText(box, e, "No file chosen"); break;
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
      if (!run.empty() && !blank) {
        auto wrapper = std::make_unique<Box>();
        wrapper->anonymous = true;
        wrapper->node = box.node;
        wrapper->style = std::make_shared<ComputedStyle>([&] {
          ComputedStyle s = ComputedStyle::inheritedFrom(*box.style);
          s.display = Display::Block;
          return s;
        }());
        wrapper->parent = &box;
        for (auto& child : run) {
          child->parent = wrapper.get();
          wrapper->children.push_back(std::move(child));
        }
        box.children.push_back(std::move(wrapper));
      }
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
  std::unordered_map<const dom::Element*, Counter> counters_;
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
