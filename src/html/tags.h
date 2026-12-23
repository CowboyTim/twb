#pragma once

#include <cstdint>
#include <initializer_list>

#include "base/atom.h"

namespace twb::html {

// The HTML elements that tree construction treats specially.
#define TWB_HTML_TAGS(X)                                                                        \
  X(A, "a") X(Address, "address") X(Applet, "applet") X(Area, "area") X(Article, "article")     \
  X(Aside, "aside") X(B, "b") X(Base, "base") X(Basefont, "basefont") X(Bgsound, "bgsound")     \
  X(Big, "big") X(Blockquote, "blockquote") X(Body, "body") X(Br, "br") X(Button, "button")     \
  X(Caption, "caption") X(Center, "center") X(Code, "code") X(Col, "col")                       \
  X(Colgroup, "colgroup") X(Dd, "dd") X(Details, "details") X(Dialog, "dialog") X(Dir, "dir")   \
  X(Div, "div") X(Dl, "dl") X(Dt, "dt") X(Em, "em") X(Embed, "embed") X(Fieldset, "fieldset")   \
  X(Figcaption, "figcaption") X(Figure, "figure") X(Font, "font") X(Footer, "footer")           \
  X(Form, "form") X(Frame, "frame") X(Frameset, "frameset") X(H1, "h1") X(H2, "h2")             \
  X(H3, "h3") X(H4, "h4") X(H5, "h5") X(H6, "h6") X(Head, "head") X(Header, "header")           \
  X(Hgroup, "hgroup") X(Hr, "hr") X(Html, "html") X(I, "i") X(Iframe, "iframe")                 \
  X(Image, "image") X(Img, "img") X(Input, "input") X(Keygen, "keygen") X(Li, "li")             \
  X(Link, "link") X(Listing, "listing") X(Main, "main") X(Marquee, "marquee") X(Math, "math")   \
  X(Menu, "menu") X(Meta, "meta") X(Nav, "nav") X(Nobr, "nobr") X(Noembed, "noembed")           \
  X(Noframes, "noframes") X(Noscript, "noscript") X(Object, "object") X(Ol, "ol")               \
  X(Optgroup, "optgroup") X(Option, "option") X(P, "p") X(Param, "param")                       \
  X(Plaintext, "plaintext") X(Pre, "pre") X(Rb, "rb") X(Rp, "rp") X(Rt, "rt") X(Rtc, "rtc")     \
  X(Ruby, "ruby") X(S, "s") X(Script, "script") X(Search, "search") X(Section, "section")       \
  X(Select, "select") X(Small, "small") X(Source, "source") X(Span, "span")                     \
  X(Strike, "strike") X(Strong, "strong") X(Style, "style") X(Sub, "sub")                       \
  X(Summary, "summary") X(Sup, "sup") X(Svg, "svg") X(Table, "table") X(Tbody, "tbody")         \
  X(Td, "td") X(Template, "template") X(Textarea, "textarea") X(Tfoot, "tfoot") X(Th, "th")     \
  X(Thead, "thead") X(Title, "title") X(Tr, "tr") X(Track, "track") X(Tt, "tt") X(U, "u")       \
  X(Ul, "ul") X(Var, "var") X(Wbr, "wbr") X(Xmp, "xmp")

enum class Tag : uint8_t {
  Other,  // any other name, or not an HTML element
#define X(id, name) id,
  TWB_HTML_TAGS(X)
#undef X
  Count
};

Tag tagFromName(const Atom& name);
const Atom& tagName(Tag tag);  // not for Other

class TagSet {
 public:
  constexpr TagSet(std::initializer_list<Tag> tags) {
    for (const Tag t : tags) bits_[index(t) / 64] |= uint64_t{1} << index(t) % 64;
  }
  constexpr bool has(Tag t) const { return bits_[index(t) / 64] >> index(t) % 64 & 1; }
  constexpr TagSet operator|(const TagSet& o) const {
    TagSet out = *this;
    for (size_t i = 0; i < kWords; ++i) out.bits_[i] |= o.bits_[i];
    return out;
  }

 private:
  static constexpr size_t kWords = (static_cast<size_t>(Tag::Count) + 63) / 64;
  static constexpr size_t index(Tag t) { return static_cast<size_t>(t); }
  uint64_t bits_[kWords] = {};
};

}  // namespace twb::html
