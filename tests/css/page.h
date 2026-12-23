#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "css/style_engine.h"
#include "dom/dom.h"

namespace twb::css::test {

// Builds a tree from well-formed markup: every element is closed, "<br/>" is
// allowed, and attribute values are quoted with '. For tests only.
inline void build(dom::Document& d, std::string_view s) {
  dom::Node* parent = &d;
  size_t i = 0;
  const auto until = [&](std::string_view stops) {
    const size_t start = i;
    while (i < s.size() && stops.find(s[i]) == std::string_view::npos) ++i;
    return s.substr(start, i - start);
  };
  while (i < s.size()) {
    if (s[i] != '<') {
      parent->append(d.createText(std::string(until("<"))));
      continue;
    }
    if (s[++i] == '/') {
      until(">");
      ++i;
      parent = parent->parent();
      continue;
    }
    dom::Element& e = d.createElement(until(" />"));
    while (s[i] == ' ') {
      ++i;
      const Atom name(until("= />"));
      std::string value;
      if (s[i] == '=') {
        i += 2;
        value = until("'");
        ++i;
      }
      e.setAttribute(name, value);
    }
    parent->append(e);
    if (s[i] == '/') {
      ++i;
    } else {
      parent = &e;
    }
    ++i;
  }
}

struct Page {
  explicit Page(std::string_view body, std::string_view css = "",
                dom::QuirksMode mode = dom::QuirksMode::None)
      : engine(document, resolver()) {
    document.quirksMode = mode;
    build(document, body.starts_with("<html")
                        ? std::string(body)
                        : "<html><head></head><body>" + std::string(body) + "</body></html>");
    engine.setViewport({800, 600, 1});
    setCss(css);
  }

  static UrlResolver resolver() {
    return [](std::string_view s) { return "http://t/" + std::string(s); };
  }
  void setCss(std::string_view css) {
    engine.setAuthorSheets({{Stylesheet::parse(css, resolver()), ""}});
  }

  dom::Element& operator[](std::string_view id) const { return *document.elementById(id); }

  // Goes through all ancestors, as layout does.
  ComputedStyle style(const dom::Element& e) const {
    std::vector<const dom::Element*> path;
    for (const dom::Element* p = &e; p; p = p->parentElement()) path.push_back(p);
    ComputedStyle s = engine.styleFor(*path.back(), nullptr);
    for (size_t i = path.size() - 1; i-- > 0;) s = engine.styleFor(*path[i], &s);
    return s;
  }
  ComputedStyle style(std::string_view id = "x") const { return style((*this)[id]); }
  std::optional<ComputedStyle> pseudo(PseudoElement p, std::string_view id = "x") const {
    return engine.styleForPseudo((*this)[id], p, style(id));
  }

  dom::Document document;
  StyleEngine engine;
};

}  // namespace twb::css::test
