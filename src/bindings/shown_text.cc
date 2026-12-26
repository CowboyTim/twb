#include "bindings/shown_text.h"

#include <algorithm>

#include "css/terms.h"
#include "dom/forms.h"

namespace twb::bindings {

using dom::Element;
using dom::Node;

namespace {

// Text as it looks. Line breaks that are wanted before the next text are only
// counted, as neighbours share them.
class TextReader {
 public:
  // With `only`, those nodes and in the tree that is shown.
  explicit TextReader(Client& client, const dom::Between* only = nullptr, bool isKept = true) : client_(client), only_(only), isKept_(isKept) {}
  void read(const Node& parent, css::WhiteSpace space) {
    for (const Node* n = only_ ? parent.flatFirstChild() : parent.firstChild(); n; n = only_ ? n->flatNextSibling() : n->nextSibling()) {
      const auto part = only_ ? only_->find(n) : dom::Between::const_iterator();
      const bool isWanted = !only_ || part != only_->end();
      if (const dom::Text* t = dom::asText(n)) {
        if (isWanted) add(only_ ? std::string_view(t->data).substr(part->second.first, part->second.second - part->second.first) : std::string_view(t->data), space);
        continue;
      }
      const Element* e = dom::asElement(n);
      if (!e) continue;
      if (e->isHtml("br")) {
        if (!isWanted || !isKept_) continue;
        flush();
        out_ += '\n';
        isAtStart_ = true;
        continue;
      }
      const auto style = client_.style(*e, std::nullopt);
      if (!style || style->display == css::Display::None || dom::isTextControl(*e)) continue;
      const bool wasKept = isKept_;
      if (only_ && !css::isInitial(*style, css::Prop::UserSelect)) isKept_ = !css::isWord(*style, css::Prop::UserSelect, "none");
      const bool isBlock = style->display != css::Display::Inline && style->display != css::Display::InlineBlock &&
                           style->display != css::Display::Contents && style->display != css::Display::TableCell;
      const int lines = e->isHtml("p") ? 2 : isBlock ? 1 : 0;
      want(lines);
      if (style->visibility == css::Visibility::Visible || e->firstChild()) read(*e, style->whiteSpace);
      if (style->display == css::Display::TableCell && e->nextElement() && isWanted) add("\t", css::WhiteSpace::Pre);
      want(lines);
      isKept_ = wasKept;
    }
  }
  std::string finish() {
    while (out_.ends_with(' ') && !isPre_) out_.pop_back();
    return std::move(out_);
  }

 private:
  void want(int lines) {
    if (lines == 0) return;
    lines_ = std::max(lines_, lines);
    isAtStart_ = true;
    if (!isPre_) {
      while (out_.ends_with(' ')) out_.pop_back();
    }
  }
  void flush() {
    if (!out_.empty()) out_.append(static_cast<size_t>(lines_), '\n');
    lines_ = 0;
  }
  void add(std::string_view s, css::WhiteSpace space) {
    isPre_ = space == css::WhiteSpace::Pre || space == css::WhiteSpace::PreWrap || space == css::WhiteSpace::BreakSpaces;
    for (const char ch : s) {
      const bool isSpace = dom::isHtmlSpace(ch) && !isPre_ && !(ch == '\n' && space == css::WhiteSpace::PreLine);
      if (isSpace && (isAtStart_ || isAfterSpace_)) continue;
      isAfterSpace_ = isSpace || ch == ' ';
      if (isKept_) {
        flush();
        out_ += isSpace ? ' ' : ch;
      }
      isAtStart_ = ch == '\n' && !isSpace;
    }
  }
  Client& client_;
  const dom::Between* const only_;
  std::string out_;
  int lines_ = 0;
  bool isAtStart_ = true, isPre_ = false, isAfterSpace_ = false;
  bool isKept_;  // else it is there, but not selected
};

}  // namespace

std::string Client::textBetween(const dom::Position& from, const dom::Position& to) { return shownText(*this, from, to); }

std::string shownText(Client& client, const Element& of) {
  const auto style = client.style(of, std::nullopt);
  if (!style || style->display == css::Display::None) return of.textContent();
  TextReader reader(client);
  reader.read(of, style->whiteSpace);
  return reader.finish();
}

std::string shownText(Client& client, const dom::Position& from, const dom::Position& to) {
  const dom::Between nodes = dom::nodesBetween(from, to);
  if (nodes.empty()) return {};
  // Down to the innermost element around all of it.
  const Node* around = from.node;
  while (around && (!dom::asElement(around) || !dom::containsWithShadows(*around, *to.node))) around = around->flatParent();
  if (!around) around = from.node->document().documentElement();
  if (!around) return {};
  const auto style = client.style(*dom::asElement(around), std::nullopt);
  bool isSelectable = true;
  for (const Node* n = around; n; n = n->flatParent()) {
    const auto s = dom::asElement(n) ? client.style(*dom::asElement(n), std::nullopt) : std::nullopt;
    if (!s || css::isInitial(*s, css::Prop::UserSelect)) continue;
    isSelectable = !css::isWord(*s, css::Prop::UserSelect, "none");
    break;
  }
  TextReader reader(client, &nodes, isSelectable);
  reader.read(*around, style ? style->whiteSpace : css::WhiteSpace::Normal);
  return reader.finish();
}

}  // namespace twb::bindings
