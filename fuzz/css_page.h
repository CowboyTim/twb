#pragma once

#include <cmath>
#include <cstdlib>

#include "css/properties.h"
#include "css/style_engine.h"
#include "css/terms.h"

namespace twb::css::fuzz {

// A small document with something for most selectors, attributes and built-in
// rules.
struct Page {
  Page() : engine(document, resolve) {
    engine.setViewport({800, 600, 1.5});
    dom::Element& html = add(document, "html", {{"lang", "en"}});
    add(add(html, "head", {}), "style", {});
    dom::Element& body = add(html, "body", {{"link", "red"}, {"text", "#123"}});
    dom::Element& div = add(body, "div", {{"id", "a"}, {"class", "a b"}, {"align", "center"}});
    dom::Element& list = add(div, "ul", {{"class", "b"}, {"dir", "rtl"}});
    add(list, "li", {}).append(document.createText("one"));
    target = &add(list, "li", {{"id", "x"}, {"class", "a"}, {"title", "t u"}});
    add(add(*target, "a", {{"href", "x"}}), "q", {});
    add(list, "li", {});
    dom::Element& row = add(add(body, "table", {{"border", "1"}, {"cellpadding", "2"}}), "tr", {});
    add(row, "td", {{"width", "50%"}});
    add(row, "th", {});
    add(body, "input", {{"type", "checkbox"}, {"checked", ""}});
    engine.setInteraction({target, target, target});
  }

  static std::string resolve(std::string_view url) {
    return url == "bad" ? "" : "http://t/" + std::string(url);
  }

  struct Attribute {
    std::string_view name, value;
  };
  dom::Element& add(dom::Node& parent, std::string_view name,
                    std::initializer_list<Attribute> list) {
    dom::Element& e = document.createElement(name);
    for (const Attribute& a : list) e.setAttribute(Atom(a.name), std::string(a.value));
    parent.append(e);
    return e;
  }

  void styleAll() const { style(*document.documentElement(), nullptr); }

  dom::Document document;
  StyleEngine engine;
  dom::Element* target = nullptr;

 private:
  static void check(bool ok) {
    if (!ok) std::abort();
  }
  static void check(const Term& t) {
    check(std::isfinite(t.number) && std::isfinite(t.percent));
    for (const Term& p : t.parts) check(p);
  }
  static void check(const Length& l) { check(std::isfinite(l.px) && std::isfinite(l.percent)); }
  // What layout may rely on.
  static void check(const ComputedStyle& s) {
    check(std::isfinite(s.fontSize) && s.fontSize >= 0 && !s.fontFamilies.empty());
    check(s.fontWeight >= 1 && s.fontWeight <= 1000);
    check(std::isfinite(s.lineHeight.value) && s.lineHeight.value >= 0);
    check(std::isfinite(s.letterSpacing) && std::isfinite(s.wordSpacing));
    check(s.opacity >= 0 && s.opacity <= 1);
    for (const Length& l : {s.width, s.height, s.minWidth, s.minHeight, s.maxWidth, s.maxHeight,
                            s.padding.top, s.padding.right, s.padding.bottom, s.padding.left}) {
      check(l);
      check(l.isAuto || l.percent != 0 || l.px >= 0);
    }
    for (const Length& l : {s.margin.top, s.margin.right, s.margin.bottom, s.margin.left,
                            s.inset.top, s.inset.right, s.inset.bottom, s.inset.left, s.textIndent,
                            s.verticalAlignLength}) {
      check(l);
    }
    for (size_t i = 0; i < kPhysicalCount; ++i) {
      const auto p = static_cast<Prop>(i);
      if (!hasTerms(p)) continue;
      const Terms& terms = termsOf(s, p);
      check(!terms.empty());
      for (const Term& t : terms) check(t);
      for (const auto layer : layersOf(terms)) check(!layer.empty());
    }
    for (const BorderSide& b : {s.border.top, s.border.right, s.border.bottom, s.border.left}) {
      check(std::isfinite(b.width) && b.width >= 0);
      check(b.width == 0 || (b.style != BorderStyle::None && b.style != BorderStyle::Hidden));
    }
  }

  void style(const dom::Element& e, const ComputedStyle* parent) const {
    const ComputedStyle s = engine.styleFor(e, parent);
    check(s);
    for (const auto p : {PseudoElement::Before, PseudoElement::After}) {
      if (const auto generated = engine.styleForPseudo(e, p, s)) check(*generated);
    }
    for (const dom::Element* c = e.firstElementChild(); c; c = c->nextElement()) style(*c, &s);
  }
};

}  // namespace twb::css::fuzz
