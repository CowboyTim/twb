#include "html/serialize.h"

#include <algorithm>
#include <string_view>

namespace twb::html {
namespace {

using dom::Node;
using dom::NodeType;

void addEscaped(std::string& out, std::string_view text, bool inAttribute) {
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '&') {
      out += "&amp;";
    } else if (c == '<') {
      out += "&lt;";
    } else if (c == '>') {
      out += "&gt;";
    } else if (inAttribute && c == '"') {
      out += "&quot;";
    } else if (text.substr(i, 2) == "\u00A0") {
      out += "&nbsp;";
      ++i;
    } else {
      out += c;
    }
  }
}

bool isAnyOf(const dom::Element& e, std::initializer_list<std::string_view> names) {
  return e.ns() == dom::Namespace::Html &&
         std::any_of(names.begin(), names.end(), [&](std::string_view n) { return e.name() == n; });
}

std::string tagName(const dom::Element& e) {
  return e.ns() == dom::Namespace::Other && !e.prefix().empty() ? e.prefix().str() + ":" + e.name().str() : e.name().str();
}

void addStart(std::string& out, const Node& n) {
  switch (n.type()) {
    case NodeType::Element: {
      const auto& e = static_cast<const dom::Element&>(n);
      out += '<' + tagName(e);
      for (const dom::Attribute& a : e.attributes()) {
        out += ' ' + a.name.str() + "=\"";
        addEscaped(out, a.value, true);
        out += '"';
      }
      out += '>';
      return;
    }
    case NodeType::Text: {
      const dom::Element* p = n.parentElement();
      const bool isRaw = p && isAnyOf(*p, {"style", "script", "xmp", "iframe", "noembed", "noframes", "plaintext"});
      if (isRaw) {
        out += *n.characterData();
      } else {
        addEscaped(out, *n.characterData(), false);
      }
      return;
    }
    case NodeType::Comment: out += "<!--" + *n.characterData() + "-->"; return;
    case NodeType::ProcessingInstruction:
      out += "<?" + static_cast<const dom::ProcessingInstruction&>(n).target + " " + *n.characterData() + ">";
      return;
    case NodeType::DocumentType: out += "<!DOCTYPE " + static_cast<const dom::DocumentType&>(n).name + ">"; return;
    default: return;
  }
}

const Node* contentsOf(const Node& n) {
  const dom::Element* e = dom::asElement(&n);
  return e && e->templateContents() ? e->templateContents() : &n;
}

// Templates nest at most as deep as the parser or a script made them; each level
// costs little stack.
void addContents(std::string& out, const Node& node, int depth);

void addNode(std::string& out, const Node& n, int depth) {
  addStart(out, n);
  const dom::Element* e = dom::asElement(&n);
  if (!e || isVoidElement(*e)) return;
  addContents(out, n, depth + 1);
  out += "</" + tagName(*e) + ">";
}

void addContents(std::string& out, const Node& node, int depth) {
  constexpr int kMaxDepth = 2000;
  if (depth > kMaxDepth) return;
  for (const Node* n = contentsOf(node)->firstChild(); n; n = n->nextSibling()) addNode(out, *n, depth);
}

}  // namespace

bool isVoidElement(const dom::Element& e) {
  return isAnyOf(e, {"area", "base", "basefont", "bgsound", "br", "col", "embed", "frame", "hr", "img", "input",
                     "keygen", "link", "meta", "param", "source", "track", "wbr"});
}

std::string serialize(const Node& node, bool includeSelf) {
  std::string out;
  if (includeSelf) {
    addNode(out, node, 0);
  } else if (const dom::Element* e = dom::asElement(&node); !e || !isVoidElement(*e)) {
    addContents(out, node, 0);
  }
  return out;
}

}  // namespace twb::html
