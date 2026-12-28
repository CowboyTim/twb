#include "page.h"

#include <ctime>
#include <ostream>

#include "css/animation.h"
#include "css/matrix.h"
#include "css/mix.h"
#include "css/properties.h"
#include "css/registry.h"
#include "css/rule_tree.h"
#include "css/serialize.h"
#include "css/terms.h"
#include "test.h"

using namespace twb;
using namespace twb::css;
using twb::css::test::Page;

namespace twb::css {
template <typename E>
  requires std::is_enum_v<E>
std::ostream& operator<<(std::ostream& out, E e) {
  return out << static_cast<int>(e);
}
}  // namespace twb::css

namespace {

uint32_t hex(gfx::Color c) {
  return static_cast<uint32_t>(c.r) << 24 | static_cast<uint32_t>(c.g) << 16 |
         static_cast<uint32_t>(c.b) << 8 | c.a;
}
constexpr uint32_t kRed = 0xff0000ff, kGreen = 0x008000ff, kBlue = 0x0000ffff, kBlack = 0xff;

std::string valueOf(const ComputedStyle& s, Prop p) { return serialize(termsOf(s, p)); }
Length radius(const ComputedStyle& s, int corner) {
  constexpr Prop kCorners[] = {Prop::RadiusTopLeft, Prop::RadiusTopRight, Prop::RadiusBottomRight, Prop::RadiusBottomLeft};
  return termsOf(s, kCorners[corner])[0].toLength();
}

// The color of #x in a document with this body and stylesheet.
uint32_t color(std::string_view body, std::string_view css) {
  return hex(Page(body, css).style().color);
}

// The color of a lone element with these declarations.
uint32_t value(std::string_view v) {
  return color("<i id='x'></i>", "#x{color:green;color:" + std::string(v) + "}");
}

ComputedStyle styled(std::string_view declarations) {
  return Page("<div id='x'></div>", "#x{" + std::string(declarations) + "}").style();
}

float width(std::string_view v) { return styled("width:" + std::string(v)).width.px; }

// Whether #x matches the selector.
bool selects(std::string_view body, std::string_view selector) {
  return color(body, std::string(selector) + "{color:red}") == kRed;
}

bool near(float a, float b) { return std::abs(a - b) < 0.01f; }

}  // namespace

// ---- Syntax ----

TEST(parser_recovers) {
  constexpr std::string_view kBody = "<p id='x'></p>";
  constexpr std::string_view kGood[] = {
      "#x{color:red}",
      "#x{color:red",
      "#x { color : red ; }",
      "#x{;;color:red;;}",
      "<!-- #x{color:red} -->",
      "/* } */#x{/**/color/**/:/**/red/**/}/*",
      "@charset 'x'; #x{color:red}",
      "@unknown foo { #x{color:blue} } #x{color:red}",
      "@unknown foo; #x{color:red}",
      "@font-face{font-family:a;src:url(a)} #x{color:red}",
      "@keyframes a{from{color:blue}to{color:blue}} #x{color:red}",
      "#y{color:blue}} #z{} #x{color:red}#x{color:red}",
      "#x{color:red;color:;color:bogus;color:blue blue;color}",
      "#x{color:red;bogus:blue;color blue;:blue;123:4}",
      "#x{color:red;foo:{color:blue};}",
      "#x{color:red;foo:[;color:blue;]}",
      "#x{color:red;color:rgb(0,0,255;color:blue)}",
      "#x{color:red;background:url(a b;c)}",
      "#x{background:'a\n;color:red}",
      "#x,{color:blue}#x{color:red}",
      "#x,#x:bogus{color:blue}#x{color:red}",
      "\\#x{color:blue}#\\78 {color:red}",
      "#x{c\\6fl\\6f r:r\\65 d}",
      "#X{color:blue}#x{COLOR:RED}",
      "#x{color:red!important;color:blue}",
      "#x{color:red ! /**/ IMPORTANT;color:blue}",
      "#x{color:red;color:blue !importan;color:blue important}",
      "@media all{#x{color:red}}",
      "@media all{#x{color:red",
      "@supports (color:red){#x{color:red}}",
      "\xef\xbb\xbf#x{color:red}",
      "--x:hover{color:blue} #x{color:red}",
  };
  for (const std::string_view css : kGood) {
    if (color(kBody, css) != kRed) twb::test::fail(__FILE__, __LINE__) << css << '\n';
  }
  // An unclosed parenthesis swallows the rest.
  EXPECT_EQ(color(kBody, "#x{foo:(} #x{color:red}"), kBlack);
}

TEST(imports) {
  const auto sheet = Stylesheet::parse(
      "@charset \"utf-8\"; @layer a; @import 'a.css'; @import url(b.css) screen and (width>1px) ;"
      "@import url(\"c.css\") layer(x) supports(color:red) print; p{} @import 'd.css';",
      Page::resolver());
  EXPECT_EQ(sheet->imports().size(), 3u);
  EXPECT_EQ(sheet->imports()[0].url, "http://t/a.css");
  EXPECT_EQ(sheet->imports()[0].media, "");
  EXPECT_EQ(sheet->imports()[1].url, "http://t/b.css");
  EXPECT_EQ(sheet->imports()[1].media, "screen and (width>1px)");
  EXPECT_EQ(sheet->imports()[2].media, "layer(x) supports(color:red) print");
  EXPECT(Stylesheet::parse("@import url(x)", nullptr)->imports().size() == 1);
  EXPECT(Stylesheet::parse("@import 'x'", [](auto) { return ""; })->imports().empty());
}

TEST(nesting) {
  constexpr std::string_view kBody =
      "<div class='a' id='o'><p class='b' id='x'></p></div>";
  EXPECT_EQ(color(kBody, ".a{.b{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".a{& > .b{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".a{> .b{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".b{.a &{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".b{&.a{color:red}}"), kBlack);
  EXPECT_EQ(color(kBody, ".b{&#x{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".b{p&{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".b{@media screen{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, ".a{@media screen{.b{color:red}}}"), kRed);
  EXPECT_EQ(color(kBody, ".a{p:not(.z){color:red}}"), kRed);
  // Declarations after a nested rule win over it, and the list's highest
  // specificity counts.
  EXPECT_EQ(color(kBody, ".b{&{color:blue} color:red}"), kRed);
  EXPECT_EQ(color(kBody, "#q,.a{.b{color:red}} .a .b{color:blue}"), kRed);
  EXPECT_EQ(color(kBody, ".a{:bogus{color:blue} .b{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, "&{color:red}"), kRed);  // inherited from the root
}

TEST(hostile_nesting) {
  const auto repeat = [](std::string_view s, int n) {
    std::string out;
    while (n--) out += s;
    return out;
  };
  constexpr int kMany = 30000;
  for (const std::string& css :
       {repeat("(", kMany), repeat("{", kMany), repeat("a{", kMany), repeat("@media all{", kMany),
        repeat("@layer{", kMany), "#x{width:" + repeat("calc(", kMany), repeat(":is(", kMany) + "a",
        repeat(":not(", kMany) + "a", "#x{width:" + repeat("calc(1px + (", kMany),
        "@media " + repeat("(", kMany), "@media " + repeat("not (", kMany),
        "@supports " + repeat("(", kMany), "#x{--a:" + repeat("var(--b,", kMany),
        "#x{color:" + repeat("light-dark(", kMany), "#x" + repeat(" > a", kMany) + "{color:red}",
        repeat("a ", kMany) + "{color:red}", "#x{width:calc(1px" + repeat(" + 1px", kMany) + ")}",
        "#x{width:min(1px" + repeat(",1px", kMany) + ")}", repeat("&&", 50) + "{color:red}",
        repeat("& &{", 40) + "color:red",
        "@layer " + repeat("a.", kMany) + "a{#x{color:red}}"}) {
    const Page page("<p id='x'></p>", css);
    page.style();
    page.engine.matchesMedia(css);
  }
}

// ---- Selectors ----

TEST(simple_selectors) {
  constexpr std::string_view kBody = "<p id='x' class='a B' title='Foo Bar-baz' lang='en-GB'></p>";
  for (const std::string_view s :
       {"p", "P", "*", "*|p", "*|*", "#x", ".a", ".B", ".a.B", "p.a#x", "[title]", "[TITLE]",
        "[title='Foo Bar-baz']", "[title='foo bar-baz' i]", "[title~=Foo]", "[title^=Foo]",
        "[title$=baz]", "[title*='o B']", "[lang|=en]", "[lang=EN-gb]", ":lang(en)",
        ":lang(fr, 'en-gb')", ":not(div)", ":not(div,.c)", ":is(div,p)", ":is(:bogus,p)",
        ":where(p)", ":empty", ":first-child", ":last-child", ":only-child", ":only-of-type",
        "p:nth-child(1)", ":defined", ":read-only", ":dir(ltr)", "[ title ]", "[*|title]"}) {
    if (!selects(kBody, s)) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
  for (const std::string_view s :
       {"div", "#X", ".A", ".b", "[title=foo]", "[title='foo bar-baz']", "[title~=Bar]",
        "[title~='']", "[title^='']", "[title*='']", "[lang='en-gb' s]", ":lang(de)", ":lang(e)",
        "p:not(p)", ":is()", ":is(:bogus)", "p:root", "p:nth-child(2)", ":hover", ":visited",
        ":link", ":checked", ":disabled", ":enabled", ":dir(rtl)", "p::marker", "p::selection",
        // Invalid:
        "", "p:bogus", "p::bogus", ".1", "#1", "p..a", "p >", "> p", "p,,p", "[title", "[=a]",
        "[title=]", "[title=a b]", "p:not()", "p:not(:bogus)", "a|p", ":nth-child()",
        ":nth-child(n of)", "::before p", ":is(::before)", ".a p*", "p:before:before", "&& p p"}) {
    if (selects(kBody, s)) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
}

TEST(combinators) {
  constexpr std::string_view kBody =
      "<div class='a'><div class='b'><i class='s1'></i>text<i class='s2'></i><i id='x'></i></div>"
      "<b class='c'></b></div>";
  for (const std::string_view s :
       {".a #x", ".b>#x", ".b > #x", ".a > .b > #x", ".s2+#x", ".s1 ~ #x", ".s1 + .s2 + #x",
        ".a .s1 ~ #x", "body #x", "html > body > .a i", ".s1 ~ i", "div div i", ".a>.b #x"}) {
    if (!selects(kBody, s)) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
  for (const std::string_view s : {".a > #x", ".s1 + #x", ".c ~ #x", "#x ~ #x", "#x #x", ".c #x",
                                   "div div div i", ".b > .b #x", "p #x"}) {
    if (selects(kBody, s)) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
  // Backtracking: the nearest .b does not fit, the one further out does.
  EXPECT(selects("<u class='a'><u class='b'><u class='b'><i id='x'></i></u></u></u>",
                 ".a > .b #x"));
  EXPECT(selects("<i class='a'></i><i class='b'></i><i class='b'></i><i id='x'></i>",
                 ".a + .b ~ #x"));
}

TEST(structural_selectors) {
  constexpr std::string_view kBody =
      "<i></i><b></b><i></i><b></b><i id='x' class='m'></i><b class='m'></b><i></i>";  // 5th of 7
  for (const std::string_view s :
       {":nth-child(5)", ":nth-child(odd)", ":nth-child(2n+1)", ":nth-child(2N + 1)",
        ":nth-child(-n+5)", ":nth-child(n)", ":nth-child(+3n-1)", ":nth-child(n+5)",
        ":nth-child( 5 )", ":nth-child(+5)", ":nth-last-child(3)", ":nth-of-type(3)",
        ":nth-last-of-type(2)", ":nth-child(1 of .m)", ":nth-last-child(2 of .m)",
        ":nth-child(-2n+7)", ":nth-child(1 of i.m, u)", ":nth-child(5n)"}) {
    if (!selects(kBody, "#x" + std::string(s))) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
  for (const std::string_view s :
       {":nth-child(even)", ":nth-child(4)", ":nth-child(-n+4)", ":nth-child(n+6)",
        ":nth-child(0)", ":nth-child(-5)", ":nth-child(0n)", ":nth-of-type(2)", ":first-child",
        ":last-of-type", ":nth-child(2 of .m)", ":nth-child(5 of .z)", ":nth-child(+ 5)",
        ":nth-child(3 n)", ":nth-child(5.0)", ":nth-child(n 5)", ":nth-child(2n + -1)",
        ":nth-of-type(1 of .m)"}) {
    if (selects(kBody, "#x" + std::string(s))) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
}

TEST(has_selector) {
  constexpr std::string_view kBody =
      "<div id='x'><p class='a'><b class='c'></b></p></div><p class='d'><u class='e'></u></p>"
      "<s class='f'></s>";
  for (const std::string_view s : {":has(.c)", ":has(> .a)", ":has(> .a > .c)", ":has(> .a .c)",
                                   ":has(+ .d)", ":has(~ .f)", ":has(+ .d .e)", ":has(.z, .a)",
                                   ":not(:has(.z))", ":has(+ .d + .f)"}) {
    if (!selects(kBody, "#x" + std::string(s))) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
  for (const std::string_view s :
       {":has(.d)", ":has(> .c)", ":has(+ .f)", ":has(#x)", ":has(~ .e)", ":has(body .z)",
        ":has(:has(.c))", ":has(:is(:has(.c)))", ":has()", ":has(::before)"}) {
    if (selects(kBody, "#x" + std::string(s))) twb::test::fail(__FILE__, __LINE__) << s << '\n';
  }
}

TEST(state_selectors) {
  EXPECT(selects("<a id='x' href='y'></a>", ":any-link"));
  EXPECT(selects("<a id='x' href='y'></a>", ":link:not(:visited)"));
  EXPECT(!selects("<a id='x' href='y'></a>", "a:visited"));
  EXPECT(selects("<input id='x' type='CHECKBOX' checked=''/>", ":checked"));
  EXPECT(selects("<input id='x' type='CHECKBOX'/>", "[type=checkbox]"));
  EXPECT(selects("<input id='x' required=''/>", ":required"));
  EXPECT(selects("<input id='x'/>", ":optional:enabled:read-write"));
  EXPECT(selects("<input id='x' placeholder='p'/>", ":placeholder-shown"));
  EXPECT(!selects("<input id='x' placeholder='p' value='v'/>", ":placeholder-shown"));
  EXPECT(selects("<fieldset disabled=''><input id='x'/></fieldset>", ":disabled"));
  EXPECT(selects("<fieldset disabled=''><legend><input id='x'/></legend></fieldset>", ":enabled"));
  EXPECT(selects("<p dir='rtl'><i id='x'></i></p>", "i:dir(rtl)"));
  EXPECT(selects("<p dir='auto' id='x'>12 \u05d0b</p>", ":dir(rtl)"));

  Page page("<p id='p'><i id='x'></i></p><i id='y'></i>",
            "p:hover{color:red} i:active{color:blue} p:focus-within{width:1px} i:focus{width:2px}");
  EXPECT(page.engine.dependsOnHover());
  EXPECT_EQ(hex(page.style("p").color), kBlack);
  page.engine.setInteraction({&page["x"], &page["x"], &page["x"]});
  EXPECT_EQ(hex(page.style("p").color), kRed);
  EXPECT_EQ(hex(page.style("x").color), kBlue);
  EXPECT_EQ(hex(page.style("y").color), kBlack);
  EXPECT_EQ(page.style("p").width.px, 1);
  EXPECT_EQ(page.style("x").width.px, 2);
  EXPECT(!Page("", "a{color:red}").engine.dependsOnHover());
  EXPECT(Page("", "a{&:is(.b:hover){color:red}}").engine.dependsOnHover());
}

TEST(quirks_mode) {
  constexpr std::string_view kBody =
      "<table><tr><td class='Foo' id='Bar'><i id='x'></i></td></tr></table>";
  for (const auto mode : {dom::QuirksMode::None, dom::QuirksMode::Limited, dom::QuirksMode::Full}) {
    const bool full = mode == dom::QuirksMode::Full;
    const auto is = [&](std::string_view css) {
      return hex(Page(kBody, css, mode).style().color) == kRed;
    };
    EXPECT_EQ(is(".foo{color:red}"), full);
    EXPECT_EQ(is("#bAR i{color:red}"), full);
    EXPECT_EQ(is(":is(.FOO,#q) #x{color:red}"), full);
    EXPECT_EQ(is("#x{color:ff0000}"), full);
    EXPECT_EQ(is(".Foo{color:red}"), true);
    const auto w = [&](std::string_view css) { return Page(kBody, css, mode).style().width.px; };
    EXPECT_EQ(w("#x{width:7}"), full ? 7.f : 0.f);
    EXPECT_EQ(w("#x{width:3px;width:7}"), full ? 7.f : 3.f);
    EXPECT_EQ(Page(kBody, "body{font-size:30px}", mode).style().fontSize, full ? 16.f : 30.f);
  }
  // Digits are padded, and shorthands other than these do not take part.
  const Page page("<i id='x'></i>", "#x{color:123;margin:1 2;border:3 solid 00ff00}",
                  dom::QuirksMode::Full);
  EXPECT_EQ(hex(page.style().color), 0x000123ffu);
  EXPECT_EQ(page.style().margin.right.px, 2);
  EXPECT_EQ(page.style().border.top.width, 0);
}

// ---- Cascade ----

TEST(cascade_order) {
  constexpr std::string_view kBody = "<p id='x' class='a' style='width:1px'></p>";
  EXPECT_EQ(color(kBody, "p{color:red}p{color:blue}"), kBlue);
  EXPECT_EQ(color(kBody, ".a{color:red}p{color:blue}"), kRed);
  EXPECT_EQ(color(kBody, "#x{color:red}.a.a.a.a.a.a.a.a.a.a.a.a{color:blue}"), kRed);
  EXPECT_EQ(color(kBody, ":where(#x){color:blue}p{color:red}"), kRed);
  EXPECT_EQ(color(kBody, "p{color:red}:where(#x){color:blue}"), kRed);
  EXPECT_EQ(color(kBody, ":is(#q,p){color:red}.a{color:blue}"), kRed);
  EXPECT_EQ(color(kBody, "p:not(#q){color:red}.a{color:blue}"), kRed);
  EXPECT_EQ(color(kBody, "p{color:red!important}#x{color:blue}"), kRed);
  EXPECT_EQ(Page(kBody, "#x{width:2px}").style().width.px, 1);
  EXPECT_EQ(Page(kBody, "p{width:2px!important}").style().width.px, 2);
  EXPECT_EQ(Page("<p id='x' style='width:1px!important'></p>", "p{width:2px!important}")
                .style().width.px, 1);
  // The user agent's !important wins over everything.
  EXPECT_EQ(Page("<input id='x' type='hidden' style='display:block!important'/>").style().display,
            Display::None);
}

TEST(layers) {
  constexpr std::string_view kBody = "<p id='x' class='a'></p>";
  EXPECT_EQ(color(kBody, "@layer a{#x{color:blue}} @layer b{p{color:red}}"), kRed);
  EXPECT_EQ(color(kBody, "@layer b,a; @layer a{p{color:red}} @layer b{#x{color:blue}}"), kRed);
  EXPECT_EQ(color(kBody, "p{color:red} @layer a{#x{color:blue}}"), kRed);
  EXPECT_EQ(color(kBody, "@layer a{p{color:red!important}} @layer b{p{color:blue!important}}"
                         "p{color:blue!important}"), kRed);
  EXPECT_EQ(color(kBody, "@layer a{p{color:red} @layer b{#x{color:blue}}}"), kRed);
  EXPECT_EQ(
      color(kBody,
            "@layer a.b{p{color:blue}} @layer c{p{color:red}} @layer a{@layer b{#x{color:blue}}}"),
      kRed);
  EXPECT_EQ(color(kBody, "@layer {#x{color:blue}} @layer {p{color:red}}"), kRed);
  // The strongest font comes last.
  const Page fonts("<p id='x'></p>", "@layer a,b; @font-face{font-family:f;src:url(1)} @layer b{@font-face{font-family:f;src:url(2)}}"
                                     "@layer a{@font-face{font-family:f;src:url(3)}} @media print{@font-face{font-family:f;src:url(4)}}");
  std::string order;
  for (const auto& f : fonts.engine.fontFaces()) order += f->text("src");
  EXPECT_EQ(order, "url(\"http://t/3\")url(\"http://t/2\")url(\"http://t/1\")");
  // A layer in a @media that does not match does not take a place.
  EXPECT_EQ(color(kBody, "@media print{@layer b;} @layer a{#x{color:blue}} @layer b{p{color:red}}"),
            kRed);
  EXPECT_EQ(color(kBody, "@layer a{p{color:red}} @layer b{p{color:blue;color:revert-layer}}"),
            kRed);

  Page page(kBody);
  const auto sheet = [](std::string_view css) { return Stylesheet::parse(css, nullptr); };
  page.engine.setAuthorSheets(
      {{sheet("#x{color:blue}"), "layer(l) screen"}, {sheet("p{color:red}"), ""}});
  EXPECT_EQ(hex(page.style().color), kRed);
  page.engine.setAuthorSheets({{sheet("p{color:red}"), ""}, {sheet("p{color:blue}"), "print"}});
  EXPECT_EQ(hex(page.style().color), kRed);
}

TEST(wide_keywords) {
  constexpr std::string_view kBody = "<div id='o'><b id='x'></b></div>";
  const auto get = [&](std::string_view css) { return Page(kBody, css).style(); };
  EXPECT_EQ(get("#o{width:5px}#x{width:inherit}").width.px, 5);
  EXPECT_EQ(hex(get("#o{color:red}#x{color:initial}").color), kBlack);
  EXPECT_EQ(hex(get("#o{color:red}b{color:blue}#x{color:unset}").color), kRed);
  EXPECT(get("#x{width:4px;width:unset}").width.isAuto);
  EXPECT_EQ(get("b{font-weight:100}#x{font-weight:revert}").fontWeight, 700);
  EXPECT_EQ(get("#x{font-weight:unset}").fontWeight, 400);
  EXPECT_EQ(get("#o{font-size:20px}#x{font-size:9px;font-size:inherit}").fontSize, 20);
  EXPECT_EQ(get("#x{all:initial}").fontWeight, 400);
  EXPECT_EQ(get("#x{all:revert;width:3px}").fontWeight, 700);
  EXPECT_EQ(get("#x{all:unset;width:3px}").width.px, 3);
  EXPECT_EQ(get("#o{margin:3px}#x{margin:inherit}").margin.left.px, 3);
  EXPECT_EQ(get("#x{border:4px solid;border-width:initial}").border.left.width, 3);
  EXPECT_EQ(hex(get("#x{color:red;border:4px solid blue;border-color:unset}").border.left.color),
            kRed);
  // Reverting an attribute's hint and an important declaration.
  EXPECT_EQ(
      Page("<h1 id='x' align='right'></h1>", "h1{text-align:revert!important}").style().textAlign,
      TextAlign::Start);
}

TEST(custom_properties) {
  constexpr std::string_view kBody = "<div id='o'><p id='x'></p></div>";
  const auto c = [&](std::string_view css) { return color(kBody, css); };
  EXPECT_EQ(c("#o{--a:red}#x{color:var(--a)}"), kRed);
  EXPECT_EQ(c("#o{--A:red}#x{color:blue;color:var(--a)}"), kBlack);  // case-sensitive; unset
  EXPECT_EQ(c("#x{color:var(--a,red)}"), kRed);
  EXPECT_EQ(c("#x{color:var(--a,var(--b,red))}"), kRed);
  EXPECT_EQ(c("#x{--b:var(--a);--a:var(--c);--c:red;color:var(--b)}"), kRed);
  EXPECT_EQ(c("#x{--a:255,0;color:rgb(var(--a),0)}"), kRed);
  EXPECT_EQ(c("#x{--a:blue}#x{--a:red}#x{color:var(--a)}"), kRed);
  EXPECT_EQ(c("#x{--a:red;--a:blue}#x{--a:red!important;--a:blue;color:var(--a)}"), kRed);
  // A cycle invalidates its members, but not what refers to them.
  EXPECT_EQ(c("#x{--a:var(--b);--b:var(--a,blue);color:var(--a,red)}"), kRed);
  EXPECT_EQ(c("#x{--a:var(--a,blue);color:var(--a,red)}"), kRed);
  EXPECT_EQ(c("#x{--a:var(--c,var(--b));--b:var(--a);--c:blue;color:var(--b,red)}"), kRed);
  EXPECT_EQ(c("#x{--a:var(--b);--b:var(--b);--c:var(--a,red);color:var(--c)}"), kRed);
  EXPECT_EQ(c("#o{--a:blue}#x{--a:initial;color:var(--a,red)}"), kRed);
  EXPECT_EQ(c("#o{--a:red}#x{--a:blue;--a:inherit;color:var(--a)}"), kRed);
  EXPECT_EQ(c("#o{color:red;--a:nonsense}#x{color:blue;color:var(--a)}"), kRed);  // inherits
  EXPECT_EQ(c("#x{color:red;color:var(a)}"), kRed);  // invalid when parsed
  EXPECT_EQ(c("#x{color:red;color:var()}"), kRed);
  EXPECT_EQ(c("#x{color:red;--a:;}#x{color:red var(--a)}"), kRed);
  EXPECT_EQ(c("#x{--a:{;};color:red}"), kRed);
  EXPECT_EQ(c("#o{color:red}#x{--a:inherit;color:var(--b,inherit)}"), kRed);

  const auto s = Page(kBody, "#x{--m:1px 2px;--w:3px;margin:var(--m);border:var(--w) solid red;"
                             "padding:env(safe-area-inset-top,9px) env(nope,4px);"
                             "width:calc(var(--w)*2 + 1px);margin-left:7px;"
                             "background:var(--none, url(i.png)) }").style();
  EXPECT(s.margin.top.px == 1 && s.margin.right.px == 2 && s.margin.left.px == 7);
  EXPECT(s.border.left.width == 3 && hex(s.border.left.color) == kRed);
  EXPECT(s.padding.top.px == 0 && s.padding.left.px == 4);
  EXPECT_EQ(s.width.px, 7);
  EXPECT_EQ(valueOf(s, Prop::BackgroundImage), "url(\"http://t/i.png\")");
}

TEST(custom_property_explosion) {
  std::string css = "#x{--a0:red red;";
  for (int i = 1; i < 60; ++i) {
    const std::string p = "var(--a" + std::to_string(i - 1) + ") ";
    css += "--a" + std::to_string(i) + ":" + p + p + p + p + ";";
  }
  EXPECT_EQ(color("<p id='x'></p>", css + "color:var(--a59,red)}"), kRed);
  css = "#x{--a0:red;";
  for (int i = 1; i < 5000; ++i) {
    css += "--a" + std::to_string(i) + ":var(--a" + std::to_string(i - 1) + ");";
  }
  EXPECT_EQ(color("<p id='x'></p>", css + "color:var(--a4999)}"), kRed);
  EXPECT_EQ(color("<p id='x'></p>", css + "--a0:var(--a4999);color:var(--a7,red)}"), kRed);
}

TEST(many_custom_property_levels) {
  // Deeper than the chain of shared maps may get.
  std::string body, css, end;
  for (int i = 0; i < 20; ++i) {
    const std::string n = std::to_string(i);
    body += "<div id='d" + n + "'>";
    end += "</div>";
    css += "#d" + n + "{--v" + n + ":" + n + "px;--same:" + n + "px}";
  }
  const Page page(body + "<p id='x'></p>" + end,
                  css + "#x{width:var(--v0);height:var(--v19);margin:var(--same)}");
  EXPECT(page.style().width.px == 0 && !page.style().width.isAuto);
  EXPECT_EQ(page.style().height.px, 19);
  EXPECT_EQ(page.style().margin.top.px, 19);
}

// ---- Values ----

TEST(colors) {
  constexpr std::pair<std::string_view, uint32_t> kCases[] = {
      {"red", kRed},
      {"ReBeccaPurple", 0x663399ff},
      {"#f00", kRed},
      {"#F008", 0xff000088},
      {"#ff0000", kRed},
      {"#0102037f", 0x0102037f},
      {"transparent", 0},
      {"rgb(255,0,0)", kRed},
      {"rgb(255 0 0)", kRed},
      {"rgba(255,0,0,.5)", 0xff000080},
      {"rgb(255 0 0 / 50%)", 0xff000080},
      {"rgb(100%,0%,0%)", kRed},
      {"rgb(300,-5,0)", kRed},
      {"rgb(100% 0 none)", kRed},
      {"rgb(calc(200 + 55),0,0)", kRed},
      {"rgb(127.6 0 0)", 0x800000ff},
      {"hsl(0,100%,50%)", kRed},
      {"hsl(0 100% 50%)", kRed},
      {"hsl(120deg 100% 50% / 1)", 0x00ff00ff},
      {"hsla(-240,100%,50%,1)", 0x00ff00ff},
      {"hsl(0.5turn 100 50)", 0x00ffffff},
      {"hwb(0 0% 0%)", kRed},
      {"hwb(0 100% 100%)", 0x808080ff},
      {"hwb(120 20% 20%)", 0x33cc33ff},
      {"lab(54.29 80.81 69.89)", kRed},
      {"lab(100% 0 0)", 0xffffffff},
      {"lch(54.29 106.84 40.85)", kRed},
      {"oklab(0.62796 0.22486 0.12585)", kRed},
      {"oklch(0.62796 0.25768 29.234)", kRed},
      {"oklch(100% 0 0)", 0xffffffff},
      {"color(srgb 1 0 0)", kRed},
      {"color(srgb-linear 1 0 0 / .5)", 0xff000080},
      {"color(display-p3 0 0 0)", kBlack},
      {"color(xyz 0.4124 0.2126 0.0193)", kRed},
      {"color-mix(in srgb, red, blue)", 0x800080ff},
      {"color-mix(in srgb, red 25%, blue)", 0x4000bfff},
      {"color-mix(in srgb, red 50%, transparent)", 0xff000080},
      {"color-mix(in oklab, red, red)", kRed},
      {"color-mix(in lab, blue 100%, red)", kBlue},
      {"color-mix(in hsl, red, lime)", 0xffff00ff},
      {"light-dark(red, blue)", kRed},
      {"CanvasText", kBlack},
      {"buttonface", 0xefefefff},
      // Invalid, so the earlier declaration stays.
      {"#ff", kGreen},
      {"#ggg", kGreen},
      {"rgb(1,2)", kGreen},
      {"rgb(1,2 3)", kGreen},
      {"rgb(1 2 3 4)", kGreen},
      {"rgb(1 2 3,4)", kGreen},
      {"rgb(1%,2,3)", kGreen},
      {"rgb(1px 2 3)", kGreen},
      {"hsl(0,1,1)", kGreen},
      {"rgb(none,0,0)", kGreen},
      {"lab(1,2,3)", kGreen},
      {"redd", kGreen},
      {"color(foo 1 1 1)", kGreen},
      {"f00", kGreen},
      {"color-mix(in srgb, red)", kRed},
      {"rgb()", kGreen},
      {"red()", kGreen},
  };
  for (const auto& [text, want] : kCases) {
    if (value(text) != want) {
      twb::test::fail(__FILE__, __LINE__)
          << text << " is " << std::hex << value(text) << std::dec << '\n';
    }
  }
  EXPECT_EQ(hex(styled("color:red;background:currentcolor").backgroundColor), kRed);
  EXPECT_EQ(hex(styled("background:CurrentColor;color:red").backgroundColor), kRed);
  EXPECT_EQ(
      hex(Page("<p style='color:red'><i id='x'></i></p>", "#x{color:currentcolor}").style().color),
      kRed);
}

// Each space keeps what it was written with, and is painted in sRGB.
TEST(color_spaces) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"lab(20 0 10/50%)", "lab(20 0 10 / 0.5)"},
      {"lab(400 0 10)", "lab(100 0 10)"},
      {"lab(50% 50% -20%)", "lab(50 62.5 -25)"},
      {"lab(none none none / none)", "lab(none none none / none)"},
      {"lab(20 none 10 / 1)", "lab(20 none 10)"},
      {"lch(50 -20 370)", "lch(50 0 10)"},
      {"oklab(4 0 0.1/50%)", "oklab(1 0 0.1 / 0.5)"},
      {"oklch(0.5 0.1 120)", "oklch(0.5 0.1 120)"},
      {"color(display-p3 1 0 0)", "color(display-p3 1 0 0)"},
      {"color(srgb 1.5 -200% 0 / 110%)", "color(srgb 1.5 -2 0)"},
      {"color(xyz 0.2 0.5 0.3)", "color(xyz-d65 0.2 0.5 0.3)"},
      {"color(xyz-d50 1.00 0.50 0.200)", "color(xyz-d50 1 0.5 0.2)"},
      {"color(srgb-linear 0 0 0 / 0.5)", "color(srgb-linear 0 0 0 / 0.5)"},
      {"rgb(none 0 0)", "color(srgb none 0 0)"},
      {"rgb(128 none none / none)", "color(srgb 0.501961 none none / none)"},
      {"rgb(255 0 0 / 0.5)", "rgba(255, 0, 0, 0.5)"},
      {"hsl(120 30% 50%)", "rgb(89, 166, 89)"},
      {"hsl(none none none)", "hsl(none none none)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::Color, styled("color:" + std::string(written))), std::string(expected));
  }
  EXPECT_EQ(value("lab(100 0 0)"), 0xffffffff);
  EXPECT_EQ(value("color(srgb 1.5 0 0)"), kRed);
  EXPECT_EQ(value("oklch(1 0 0)"), 0xffffffff);
}

// The RGB spaces of color() keep their names, and paint white for their white.
TEST(color_rgb_spaces) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"color(a98-rgb 0 1 0)", "color(a98-rgb 0 1 0)"},
      {"color(rec2020 1 0 0)", "color(rec2020 1 0 0)"},
      {"color(prophoto-rgb 0 0 1)", "color(prophoto-rgb 0 0 1)"},
      {"color(display-p3-linear 1 0 0 / 0.5)", "color(display-p3-linear 1 0 0 / 0.5)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::Color, styled("color:" + std::string(written))), std::string(expected));
  }
  EXPECT_EQ(value("color(a98-rgb 1 1 1)"), 0xffffffff);
  EXPECT_EQ(value("color(rec2020 1 1 1)"), 0xffffffff);
  EXPECT_EQ(value("color(display-p3-linear 1 1 1)"), 0xffffffff);
  // Mixing in a space mixes the channels of that space: here the encoded ProPhoto values, halfway.
  EXPECT_EQ(value("color-mix(in rec2020, white, white)"), 0xffffffff);
  const uint32_t grey = value("color-mix(in prophoto-rgb, black, white)") >> 8 & 0xff;
  EXPECT(grey > 140 && grey < 150);
  EXPECT_EQ(value("color(from red a98-rgb r g b)"), kRed);
  EXPECT_EQ(value("color(from red prophoto-rgb r g b)"), kRed);
  EXPECT_EQ(value("color(from red rec2020 r g b)"), kRed);
}

// Channel keywords take the channels of the origin colour, in the space of the function.
TEST(relative_colors) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"rgb(from red r g b)", "color(srgb 1 0 0)"},
      {"rgb(from red r g b / 0.5)", "color(srgb 1 0 0 / 0.5)"},
      {"rgb(from red r g b / alpha)", "color(srgb 1 0 0)"},
      {"rgb(from rgb(0 0 255 / 50%) r g b)", "color(srgb 0 0 1 / 0.501961)"},
      {"rgb(from transparent r g b / 1)", "color(srgb 0 0 0)"},
      {"color(from red srgb r g b / 0.5)", "color(srgb 1 0 0 / 0.5)"},
      {"color(from red srgb-linear r g b)", "color(srgb-linear 1 0 0)"},
      {"rgb(from lab(50 0 0) r g b)", "color(srgb 0.466327 0.466327 0.466327)"},
      {"rgb(from red none g b)", "color(srgb none 0 0)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::Color, styled("color:" + std::string(written))), std::string(expected));
  }
  // Inline styles keep the space too, as they are kept as text.
  InlineStyle written;
  EXPECT(written.set("color", "lab(0 0 0 / 0.5)", false));
  EXPECT_EQ(written.text(), std::string("color: lab(0 0 0 / 0.5);"));
  // Round trips through the other spaces paint the origin again.
  EXPECT_EQ(value("lab(from red l a b)"), kRed);
  EXPECT_EQ(value("oklch(from red l c h)"), kRed);
  EXPECT_EQ(value("hsl(from red h s l)"), kRed);
  EXPECT_EQ(value("hwb(from red h w b)"), kRed);
  EXPECT_EQ(value("color(from red xyz-d50 x y z)"), kRed);
}

// Without an alpha of its own, a relative colour takes the alpha of its origin, and `none` is carried.
TEST(relative_colors_alpha_and_none) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"rgb(from rgb(0 0 0 / .5) r g b)", "color(srgb 0 0 0 / 0.501961)"},
      {"rgb(from rgb(0 0 0 / 50%) r g b / alpha)", "color(srgb 0 0 0 / 0.501961)"},
      {"rgb(from rgb(20% 40% 60% / none) r g b)", "color(srgb 0.2 0.4 0.6 / none)"},
      {"rgb(from rgb(20% 40% 60% / none) r g b / alpha)", "color(srgb 0.2 0.4 0.6 / none)"},
      {"rgb(from rebeccapurple r g b / none)", "color(srgb 0.4 0.2 0.6 / none)"},
      {"rgb(from rgb(20% none 60%) r g b)", "color(srgb 0.2 none 0.6)"},
      {"rgb(from rgb(none none none) r g b)", "color(srgb none none none)"},
      {"rgb(from rebeccapurple none none none / none)", "color(srgb none none none / none)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::Color, styled("color:" + std::string(written))), std::string(expected));
  }
  EXPECT_EQ(value("rgb(from rgb(0 0 0 / .5) r g b)") & 0xff, 128u);
  EXPECT_EQ(value("rgb(from rgb(0 0 255 / 0) r g b)") & 0xff, 0u);
}

// calc() in the channels of a relative colour may name the channels of the origin.
TEST(relative_colors_calc) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"rgb(from rebeccapurple r calc(g * 2) 10)", "color(srgb 0.4 0.4 0.039216)"},
      {"rgb(from rebeccapurple b calc(r * .5) 10)", "color(srgb 0.6 0.2 0.039216)"},
      {"rgb(from rebeccapurple r calc(b * .5 - g * .5) 10)", "color(srgb 0.4 0.2 0.039216)"},
      {"rgb(from rebeccapurple calc(r) calc(g) calc(b))", "color(srgb 0.4 0.2 0.6)"},
      {"rgb(from rgb(100 110 120 / 0.8) calc(r + 1) calc(g + 1) calc(b + 1) / calc(alpha + 0.01))",
       "color(srgb 0.396078 0.435294 0.47451 / 0.81)"},
      {"rgb(from rgb(from rebeccapurple r g b / calc(alpha + 0.5)) r g b / calc(alpha - 0.5))",
       "color(srgb 0.4 0.2 0.6 / 0.5)"},
      {"rgb(from red calc(r * 2) g b)", "color(srgb 1 0 0)"},
      {"rgb(from rebeccapurple 0 0 calc(infinity))", "color(srgb 0 0 1)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::Color, styled("color:" + std::string(written))), std::string(expected));
  }
}

// color-mix() keeps the space it mixes in, and is written as the function.
TEST(color_mix) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"color-mix(in a98-rgb, color(a98-rgb 0 1 0), color(a98-rgb 0 1 0))", "color(a98-rgb 0 1 0)"},
      {"color-mix(in hsl, hsl(none none none), hsl(none none none))", "hsl(none none none)"},
      {"color-mix(in hsl, white, blue)", "color(srgb 0.625 0.625 0.875)"},
      {"color-mix(in hsl, hsl(none none none), hsl(30deg 40% 80%))", "color(srgb 0.878431 0.8 0.721569)"},
      {"color-mix(in lab, lab(10 20 30) 12.5%, lab(50 60 70) 37.5%)", "lab(40 50 60 / 0.5)"},
      {"color-mix(in lab, lab(10 20 30 / .4), lab(50 60 70 / .8))", "lab(36.6667 46.6667 56.6667 / 0.6)"},
      {"color-mix(in hsl shorter hue, red, transparent)", "color(srgb 1 0 0 / 0.5)"},
      {"color-mix(in srgb, color(srgb 0.1 0.2 0.3) 0%, color(srgb 0.5 0.6 0.7) 0%)", "color(srgb 0.3 0.4 0.5 / 0)"},
      {"color-mix(in hsl, hsl(180 50% none))", "hsl(180 50% none)"},
      {"color-mix(in hsl, red)", "color(srgb 1 0 0)"},
      {"color-mix(in hsl longer hue, red, transparent)", "color(srgb 0 1 1 / 0.5)"},
      {"color-mix(in hsl decreasing hue, hsl(40deg 50% 50%), hsl(60deg 50% 50%))", "color(srgb 0.25098 0.333333 0.74902)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::Color, styled("color:" + std::string(written))), std::string(expected));
  }
  // As written, with the default space and the percentages that are not 50%.
  constexpr std::pair<std::string_view, std::string_view> kWritten[] = {
      {"color-mix(in srgb, 70% red, 50% blue)", "color-mix(in srgb, red 70%, blue 50%)"},
      {"color-mix(in hsl, red 50%, blue)", "color-mix(in hsl, red, blue)"},
      {"color-mix(in hsl, hsl(120, 100%, 50%), red)", "color-mix(in hsl, rgb(0, 255, 0), red)"},
      {"color-mix(in hsl, red)", "color-mix(in hsl, red)"},
      {"color-mix(in lch decreasing hue, red, hsl(120, 100%, 50%))", "color-mix(in lch decreasing hue, red, rgb(0, 255, 0))"},
      {"color-mix(red, blue)", "color-mix(in oklab, red, blue)"},
      {"color-mix(in hsl, hsl(180 50% none))", "color-mix(in hsl, hsl(180 50% none))"},
  };
  for (const auto& [written, expected] : kWritten) {
    InlineStyle inline_;
    EXPECT(inline_.set("color", std::string(written), false));
    EXPECT_EQ(inline_.text(), "color: " + std::string(expected) + ";");
  }
}

// Colours that need the colour of the element, or lengths, are worked out when they are used.
TEST(deferred_colors) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"color-mix(in srgb, currentcolor, red)", "color(srgb 0.7 0.1 0.3)"},
      {"rgb(from currentcolor r g b)", "color(srgb 0.4 0.2 0.6)"},
      {"rgb(from color-mix(in srgb, currentcolor, red) r g b / alpha)", "color(srgb 0.7 0.1 0.3)"},
      {"color(srgb calc(0.5 + (sign(1em - 10px) * 0.1)) 0 0)", "color(srgb 0.6 0 0)"},
      {"color(srgb calc(0.5 + (sign(1em - 20px) * 0.1)) 0 0)", "color(srgb 0.4 0 0)"},
      {"color(srgb 0.5 0 0 / calc(0.5 + (sign(1em - 10px) * 0.1)))", "color(srgb 0.5 0 0 / 0.6)"},
  };
  for (const auto& [written, expected] : kCases) {
    EXPECT_EQ(serialize(Prop::BackgroundColor, styled("color:rebeccapurple;background-color:" + std::string(written))),
              std::string(expected));
  }
  // As written, until it is used.
  InlineStyle inline_;
  EXPECT(inline_.set("color", "color-mix(in srgb, currentcolor, red)", false));
  EXPECT_EQ(inline_.text(), std::string("color: color-mix(in srgb, currentcolor, red);"));
  // A length in a channel is not a number, so the colour is invalid.
  EXPECT_EQ(serialize(Prop::BackgroundColor, styled("background-color:color(srgb 0.5 0 calc(1px * 2))")),
            serialize(Prop::BackgroundColor, styled("")));
}

// A currentcolor that is not known when the style is written is kept as written, so that the text
// parses to the same colour when it is read again.
TEST(currentcolor_round_trip) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"alpha(from currentcolor / 0.5)", "color(srgb 1 0 0 / 0.5)"},
      {"rgb(from currentcolor r g b / 0.5)", "color(srgb 1 0 0 / 0.5)"},
      {"color-mix(in srgb, currentcolor, blue)", "color(srgb 0.5 0 0.5)"},
      {"light-dark(currentcolor, blue)", "rgb(255, 0, 0)"},
      {"contrast-color(currentcolor)", "rgb(0, 0, 0)"},
  };
  for (const auto& [written, computed] : kCases) {
    InlineStyle inline_;
    EXPECT(inline_.set("background-color", written, false));
    const std::string text = inline_.text();
    EXPECT(text.find("currentcolor") != std::string::npos);
    // Read again, from the text as it is written.
    Page again("<div id='x' style='color:red;" + text + "'></div>", "");
    EXPECT_EQ(serialize(Prop::BackgroundColor, again.style(again["x"])), std::string(computed));
  }
}

// alpha(from) keeps the colour and its space, and changes only the alpha.
TEST(alpha_function) {
  EXPECT_EQ(serialize(Prop::Color, styled("color:alpha(from red / 0.5)")), std::string("color(srgb 1 0 0 / 0.5)"));
  EXPECT_EQ(serialize(Prop::Color, styled("color:alpha(from red / 50%)")), std::string("color(srgb 1 0 0 / 0.5)"));
  EXPECT_EQ(serialize(Prop::Color, styled("color:alpha(from red / none)")), std::string("color(srgb 1 0 0 / none)"));
  EXPECT_EQ(serialize(Prop::Color, styled("color:alpha(from lab(50 40 30) / 0.25)")), std::string("lab(50 40 30 / 0.25)"));
  // A missing alpha takes the other colour's alpha in a mix.
  EXPECT_EQ(serialize(Prop::Color, styled("color:color-mix(in srgb, rgb(255 0 0 / 0.5), alpha(from red / none))")),
            std::string("color(srgb 1 0 0 / 0.501961)"));
}

// opacity is written as the number that it is.
TEST(opacity_as_written) {
  InlineStyle a;
  EXPECT(a.set("opacity", "-100%", false));
  EXPECT_EQ(a.text(), std::string("opacity: -1;"));
  InlineStyle b;
  EXPECT(b.set("opacity", "2.5e1%", false));
  EXPECT_EQ(b.text(), std::string("opacity: 0.25;"));
}

// Colours in lists, such as shadows and gradients, keep their space, and are worked out when used.
TEST(colors_in_terms) {
  EXPECT_EQ(serialize(Prop::BoxShadow, styled("color:rebeccapurple;box-shadow:0 0 1px light-dark(currentcolor, red)")), "rgb(102, 51, 153) 0px 0px 1px 0px");
  EXPECT_EQ(serialize(Prop::BoxShadow, styled("box-shadow:0 0 1px color(srgb 1 0 0)")), "color(srgb 1 0 0) 0px 0px 1px 0px");
  EXPECT_EQ(serialize(Prop::BoxShadow, styled("color:rebeccapurple;box-shadow:0 0 1px currentcolor")), "rgb(102, 51, 153) 0px 0px 1px 0px");
}

// Two computed styles with the same colour are the same, though their colours are new objects.
TEST(computed_colors_compare_by_value) {
  const std::string declaration = "box-shadow:0 0 1px rgb(from currentcolor r g b / 0.5)";
  EXPECT(isSame(Prop::BoxShadow, styled(declaration), styled(declaration)));
  EXPECT(!isSame(Prop::BoxShadow, styled(declaration), styled("box-shadow:0 0 1px rgb(from currentcolor r g b / 0.4)")));
}

// Where the two ends cannot be mixed, the value at each end is the one that it is.
TEST(mix_at_the_ends_with_oklab_colors) {
  const ComputedStyle shadowA = styled("box-shadow:inset 0 0 1px lab(50 40 30)"), shadowB = styled("box-shadow:0 0 1px red");
  const ComputedStyle imageA = styled("background-image:none"), imageB = styled("background-image:linear-gradient(lab(50 40 30), red)");
  for (const auto& [from, to, p] : {std::tuple{shadowA, shadowB, Prop::BoxShadow}, std::tuple{imageA, imageB, Prop::BackgroundImage}}) {
    ComputedStyle out;
    EXPECT(mix(p, from, to, 0, out));
    EXPECT_EQ(valueOf(out, p), valueOf(from, p));
    EXPECT(mix(p, from, to, 1, out));
    EXPECT_EQ(valueOf(out, p), valueOf(to, p));
  }
}

// `currentcolor` is the colour of the element as it is, including its space.
TEST(background_currentcolor_keeps_space) {
  EXPECT_EQ(serialize(Prop::BackgroundColor, styled("color:lab(50 40 30);background-color:currentcolor")), std::string("lab(50 40 30)"));
}

// A missing component is carried over only where it is analogous: lightness, a and b to oklab,
// and the same kinds of channel between colour spaces.
TEST(none_is_carried_by_analogous_channels) {
  // Lch's hue is not b, so it is not missing from the mix in oklab.
  ComputedStyle out;
  const ComputedStyle lch = styled("color:lch(50 30 none)");
  EXPECT(mix(Prop::Color, lch, lch, 0.5, out));
  EXPECT(serialize(Prop::Color, out).find("none") == std::string::npos);
  // Nor is hsl's hue a lightness.
  const ComputedStyle hsl = styled("color:hsl(none 50% 50%)");
  EXPECT(mix(Prop::Color, hsl, hsl, 0.5, out));
  EXPECT(serialize(Prop::Color, out).find("none") == std::string::npos);
  // Saturation is carried to chroma, so the missing chroma stays missing in lch.
  EXPECT(serialize(Prop::Color, styled("color:color-mix(in lch, hsl(120 none 50%), hsl(120 none 50%))")).find("none") != std::string::npos);
}

// A colour that is worked out later keeps its own text, so that the text it was read from can go.
TEST(deferred_colors_own_text) {
  Value v;
  {
    const std::string text = "rgb(from currentcolor r g b)";
    const TokenList list = tokenize(text);
    Reader c(list.tokens);
    ParseContext context;
    EXPECT(parseColor(c, context, v));
    EXPECT(v.data && v.data->deferred);
  }
  const Value out = resolveColor(v, CurrentColorValue{gfx::Color{0, 0, 255, 255}, nullptr}, LengthContext{});
  EXPECT(out.data && out.data->color);
  EXPECT_EQ(serialize(*out.data->color), std::string("color(srgb 0 0 1)"));
}

// A relative colour is written as its function, with its origin and the parts as they are.
TEST(relative_colors_as_written) {
  constexpr std::pair<std::string_view, std::string_view> kCases[] = {
      {"rgba(from rebeccapurple r g b / .25)", "rgb(from rebeccapurple r g b / 0.25)"},
      {"rgb(from rgb(20%, 40%, 60%, 80%) r g b / alpha)", "rgb(from rgba(51, 102, 153, 0.8) r g b / alpha)"},
      {"rgb(from rebeccapurple 20% g b / 20%)", "rgb(from rebeccapurple 20% g b / 20%)"},
      {"rgb(from red calc(g * 2) none b)", "rgb(from red calc(g * 2) none b)"},
      {"rgb(from currentColor r g b)", "rgb(from currentcolor r g b)"},
  };
  for (const auto& [written, expected] : kCases) {
    InlineStyle inline_;
    EXPECT(inline_.set("color", std::string(written), false));
    EXPECT_EQ(inline_.text(), "color: " + std::string(expected) + ";");
  }
}

TEST(lengths) {
  constexpr std::pair<std::string_view, float> kCases[] = {
      {"5px", 5}, {"5PX", 5}, {"+.5px", .5f}, {"1e2px", 100}, {"0", 0}, {"1in", 96}, {"72pt", 96},
      {"6pc", 96}, {"2.54cm", 96}, {"25.4mm", 96}, {"101.6q", 96}, {"2em", 32}, {"2rem", 32},
      {"2ex", 16}, {"2ch", 16}, {"10vw", 80}, {"10vh", 60}, {"10vmin", 60}, {"10vmax", 80},
      {"10svw", 80}, {"10dvh", 60}, {"10lvmin", 60}, {"calc(1px + 2em)", 33},
      {"calc(2 * (3px + 1px) / 4)", 2}, {"calc(3*1px)", 3}, {"-webkit-calc(1px + 1px)", 2},
      {"calc(1px - 5px)", 0}, {"min(5px, 1em)", 5}, {"max(5px, 1em, 3px)", 16},
      {"clamp(10px, 50px, 20px)", 20}, {"clamp(10px, 5px, 20px)", 10},
      {"clamp(30px, 5px, 20px)", 30}, {"calc(min(1px,2px)*3)", 3}, {"calc(pi*1px)", 3.1415927f},
      {"round(7px, 5px)", 5}, {"round(up, 7px, 5px)", 10}, {"mod(7px, 5px)", 2},
      {"abs(-3px)", 3}, {"calc(sign(-3px)*-4px)", 4}, {"calc((1px))", 1},
  };
  for (const auto& [text, want] : kCases) {
    if (!near(width(text), want))
      twb::test::fail(__FILE__, __LINE__) << text << " is " << width(text) << '\n';
  }
  for (const std::string_view bad :
       {"5", "-1px", "5foo", "calc(1px+2px)", "calc(1 + 1px)", "calc(1px * 1px)", "calc(1 / 1px)",
        "calc()", "calc(5)", "calc(1px 2px)", "min()", "clamp(1px,2px)", "5px 5px", "calc(1deg)",
        "auto auto", "calc(1px + )", "min(1px,2)", "fit-contents"}) {
    const auto s = styled("width:3px;width:" + std::string(bad));
    if (s.width.px != 3) twb::test::fail(__FILE__, __LINE__) << bad << " is " << s.width.px << '\n';
  }
  Length l = styled("width:calc(50% - 10px)").width;
  EXPECT(l.percent == 50 && l.px == -10);
  l = styled("width:calc((100% - 30px) / 3)").width;
  EXPECT(near(l.percent, 33.333f) && l.px == -10);
  EXPECT(styled("width:5px;width:auto").width.isAuto);
  EXPECT(styled("max-width:5px;max-width:none").maxWidth.isAuto);
  EXPECT(!styled("min-width:auto").minWidth.isAuto);
  // Only layout could compare these exactly; the viewport is 800 pixels wide.
  EXPECT_EQ(styled("width:min(100%, 500px)").width.px, 500);
  EXPECT_EQ(styled("width:min(50%, 500px)").width.percent, 50);
  // Extreme values stay finite.
  EXPECT(width("1e999px") < 1e9 && width("calc(1px * infinity)") < 1e9 &&
         width("calc(1px / 0)") > 1e6);
  EXPECT_EQ(width("calc(0px / 0)"), 0);
  EXPECT_EQ(Page("<html id='r'><body><p id='x'></p></body></html>",
                 "html{font-size:2rem}#x{width:1rem}").style().width.px, 32);
}

TEST(fonts) {
  const auto size = [](std::string_view css) {
    return Page("<div style='font-size:20px'><p id='x'></p></div>", "#x{" + std::string(css) + "}")
        .style()
        .fontSize;
  };
  EXPECT_EQ(size("font-size:medium"), 16);
  EXPECT_EQ(size("font-size:x-large"), 24);
  EXPECT_EQ(size("font-size:larger"), 24);
  EXPECT(near(size("font-size:smaller"), 16.667f));
  EXPECT_EQ(size("font-size:150%"), 30);
  EXPECT_EQ(size("font-size:2em"), 40);
  EXPECT_EQ(size("font-size:calc(50% + 1px)"), 11);
  EXPECT_EQ(size("font-size:clamp(1rem, 50%, 2rem)"), 16);
  EXPECT_EQ(size("font-size:-1px"), 20);
  EXPECT_EQ(size("font-family:monospace"), 16.25f);
  EXPECT_EQ(size("font-family:monospace,monospace"), 20);
  EXPECT_EQ(size("font:medium monospace"), 13);
  EXPECT_EQ(Page("<code><i id='x'></i></code>", "i{font-family:serif}").style().fontSize, 16);

  auto s = styled("font:italic bold 12px/1.5 'A b', Foo  Bar ,SANS-serif");
  EXPECT(s.italic && s.fontWeight == 700 && s.fontSize == 12);
  EXPECT(s.lineHeight.kind == LineHeight::Kind::Number && s.lineHeight.value == 1.5f);
  EXPECT((s.fontFamilies == std::vector<std::string>{"A b", "Foo Bar", "sans-serif"}));
  s = styled("font-weight:900;line-height:3;font:normal normal 1em x");
  EXPECT(s.fontWeight == 400 && s.lineHeight.kind == LineHeight::Kind::Normal);
  EXPECT_EQ(styled("font:small-caps 600 10px/20px a").lineHeight.value, 20);
  EXPECT_EQ(styled("font:12px").fontSize, 16);
  EXPECT_EQ(styled("font:bold a").fontWeight, 400);
  EXPECT(styled("font:menu").fontFamilies[0] == "system-ui");
  EXPECT(styled("font-family:inherit,a").fontFamilies[0] == "serif");
  EXPECT_EQ(styled("font-weight:1001").fontWeight, 400);
  EXPECT_EQ(styled("font-weight:350").fontWeight, 350);
  EXPECT(styled("font-style:oblique 10deg").italic);
  EXPECT_EQ(Page("<b><b id='x'></b></b>").style().fontWeight, 900);
  EXPECT_EQ(Page("<b><i id='x' style='font-weight:lighter'></i></b>").style().fontWeight, 400);

  EXPECT_EQ(styled("font-size:20px;line-height:150%").lineHeight.value, 30);
  EXPECT_EQ(styled("line-height:0").lineHeight.kind, LineHeight::Kind::Number);
  EXPECT_EQ(styled("letter-spacing:.1em;letter-spacing:normal").letterSpacing, 0);
  EXPECT_EQ(styled("word-spacing:.5em").wordSpacing, 8);
}

TEST(box_shorthands) {
  auto s = styled("margin:1px 2px 3px 4px;padding:1px 2px 3px;inset:1px 2px");
  EXPECT(s.margin.top.px == 1 && s.margin.right.px == 2 && s.margin.bottom.px == 3 &&
         s.margin.left.px == 4);
  EXPECT(s.padding.top.px == 1 && s.padding.right.px == 2 && s.padding.bottom.px == 3 &&
         s.padding.left.px == 2);
  EXPECT(s.inset.top.px == 1 && s.inset.left.px == 2 && s.inset.bottom.px == 1);
  s = styled(
      "margin:-5px auto;padding:1px;padding:-1px;padding:1px 2px 3px 4px 5px;margin-top:auto");
  EXPECT(s.margin.left.isAuto && s.margin.top.isAuto && s.margin.bottom.px == -5 &&
         s.padding.left.px == 1);

  s = styled("color:red;border:2px dashed");
  EXPECT(s.border.top.width == 2 && s.border.left.style == BorderStyle::Dashed);
  EXPECT_EQ(hex(s.border.bottom.color), kRed);
  s = styled("border-style:solid");
  EXPECT_EQ(s.border.top.width, 3);
  EXPECT_EQ(styled("border-width:5px").border.top.width, 0);
  EXPECT_EQ(styled("border:5px solid;border:none").border.top.width, 0);
  EXPECT_EQ(styled("border:solid;border:1px 2px solid").border.top.width, 3);
  s = styled(
      "border:solid;border-width:thin medium thick 1.7px;border-color:red blue;border-left:0");
  EXPECT(s.border.top.width == 1 && s.border.right.width == 3 && s.border.bottom.width == 5);
  EXPECT(s.border.left.style == BorderStyle::None && hex(s.border.right.color) == kBlue);
  EXPECT_EQ(styled("border:0.2px solid").border.top.width, 1);
  s = styled("border-radius:1px 2px 3px / 9px;border-top-left-radius:50% 3px");
  EXPECT(radius(s, 0).percent == 50 && radius(s, 1).px == 2 &&
         radius(s, 2).px == 3 && radius(s, 3).px == 2);
}

TEST(logical_properties) {
  constexpr std::string_view kCss =
      "margin-inline:1px 2px;padding-inline-start:3px;inset-inline-end:4px;margin-block:5px;"
      "border-inline-start:6px solid red;border-start-start-radius:7px;inline-size:8px";
  auto s = styled(kCss);
  EXPECT(s.margin.left.px == 1 && s.margin.right.px == 2 && s.padding.left.px == 3 &&
         s.inset.right.px == 4);
  EXPECT(s.margin.top.px == 5 && s.margin.bottom.px == 5 && s.border.left.width == 6 &&
         s.width.px == 8);
  EXPECT(radius(s, 0).px == 7 && radius(s, 1).px == 0);
  s = styled(std::string(kCss) + ";direction:rtl");
  EXPECT(s.margin.left.px == 2 && s.margin.right.px == 1 && s.padding.right.px == 3 &&
         s.inset.left.px == 4);
  EXPECT(s.border.right.width == 6 && s.border.left.width == 0 && radius(s, 1).px == 7);
  // Both kinds take part in one cascade.
  EXPECT_EQ(styled("margin-left:1px;margin-inline-start:2px").margin.left.px, 2);
  EXPECT_EQ(styled("margin-inline-start:2px;margin-left:1px").margin.left.px, 1);
  EXPECT_EQ(Page("<ul id='x' dir='rtl'></ul>").style().padding.right.px, 40);
}

TEST(backgrounds) {
  auto s = styled("background:red url(a.png) no-repeat 10px center / cover fixed");
  EXPECT_EQ(hex(s.backgroundColor), kRed);
  EXPECT_EQ(valueOf(s, Prop::BackgroundImage), "url(\"http://t/a.png\")");
  EXPECT_EQ(valueOf(s, Prop::BackgroundRepeat), "no-repeat");
  s = styled("background:url('a.png') repeat-x;background:blue");
  EXPECT(isInitial(s, Prop::BackgroundImage) && isInitial(s, Prop::BackgroundRepeat));
  EXPECT_EQ(hex(styled("background:red;background:linear-gradient(blue,red)").backgroundColor), 0u);
  EXPECT_EQ(hex(styled("background:blue;background:linear-gradient(blue,red),red").backgroundColor),
            kRed);
  EXPECT_EQ(hex(styled("background:red;background:blue,red url(b)").backgroundColor), kRed);
  EXPECT_EQ(hex(styled("background:red;background:none").backgroundColor), 0u);
  EXPECT_EQ(valueOf(styled("background-image:url(a),url(b)"), Prop::BackgroundImage), "url(\"http://t/a\"), url(\"http://t/b\")");
  EXPECT(isInitial(styled("background-image:url(a);background-image:none"), Prop::BackgroundImage));
  EXPECT_EQ(valueOf(styled("list-style-image:none"), Prop::ListStyleImage), "none");
  EXPECT_EQ(valueOf(styled("background-image:none, url(a)"), Prop::BackgroundImage), "none, url(\"http://t/a\")");
  EXPECT_EQ(valueOf(styled("mask-image:none"), Prop::MaskImage), "none");
  EXPECT_EQ(valueOf(styled("background-image:url( \"a\\62\" )"), Prop::BackgroundImage), "url(\"http://t/ab\")");
  EXPECT_EQ(valueOf(styled("background-repeat:repeat no-repeat"), Prop::BackgroundRepeat), "repeat-x");
}

TEST(other_properties) {
  EXPECT_EQ(styled("list-style:square inside url(a)").listStyleType, ListStyleType::Square);
  EXPECT_EQ(styled("list-style:none").listStyleType, ListStyleType::None);
  EXPECT_EQ(styled("list-style:none inside").listStylePosition, ListStylePosition::Inside);
  EXPECT_EQ(styled("list-style-type:upper-latin").listStyleType, ListStyleType::UpperAlpha);
  EXPECT_EQ(styled("list-style-type:thai").listStyleType, ListStyleType::Decimal);
  auto s = styled("text-decoration:underline overline wavy red 2px");
  EXPECT(s.textDecoration.underline && s.textDecoration.overline && !s.textDecoration.lineThrough);
  EXPECT_EQ(hex(s.textDecoration.color), kRed);
  EXPECT(!styled("text-decoration:underline;text-decoration:none").textDecoration.underline);
  EXPECT(styled("text-decoration-line:line-through").textDecoration.lineThrough);
  s = styled("overflow:hidden");
  EXPECT(s.overflowX == Overflow::Hidden && s.overflowY == Overflow::Hidden);
  s = styled("overflow-x:scroll");
  EXPECT(s.overflowX == Overflow::Scroll && s.overflowY == Overflow::Auto);
  s = styled("overflow:clip visible");
  EXPECT(s.overflowX == Overflow::Clip && s.overflowY == Overflow::Visible);
  EXPECT_EQ(styled("overflow:clip auto").overflowX, Overflow::Hidden);
  EXPECT_EQ(styled("vertical-align:-3px").verticalAlignLength.px, -3);
  EXPECT_EQ(styled("vertical-align:10%").verticalAlign, VerticalAlign::Length);
  EXPECT_EQ(styled("vertical-align:text-top").verticalAlign, VerticalAlign::TextTop);
  EXPECT_EQ(styled("opacity:50%").opacity, .5f);
  EXPECT_EQ(styled("opacity:7").opacity, 1);
  EXPECT(styled("z-index:-3").zIndex == -3 && !styled("z-index:0").zIndexAuto);
  EXPECT(styled("z-index:1.5").zIndexAuto && styled("z-index:4;z-index:auto").zIndexAuto);
  EXPECT_EQ(styled("z-index:99999999999").zIndex, 2147483647);
  EXPECT_EQ(styled("tab-size:3").tabSize, 3);
  EXPECT_EQ(styled("cursor:url(a) 1 2, url(b), pointer").cursor, Cursor::Pointer);
  EXPECT_EQ(styled("cursor:url(a)").cursor, Cursor::Auto);
  EXPECT_EQ(styled("cursor:wait").cursor, Cursor::Other);
  EXPECT_EQ(styled("word-wrap:break-word").overflowWrap, OverflowWrap::BreakWord);
  EXPECT_EQ(styled("word-break:break-word").overflowWrap, OverflowWrap::Anywhere);
  EXPECT_EQ(styled("white-space:pre-line").whiteSpace, WhiteSpace::PreLine);
  EXPECT_EQ(styled("text-transform:capitalize").textTransform, TextTransform::Capitalize);
  EXPECT_EQ(styled("text-indent:10%").textIndent.percent, 10);
  EXPECT_EQ(styled("box-sizing:border-box").boxSizing, BoxSizing::BorderBox);
  EXPECT_EQ(styled("visibility:hidden").visibility, Visibility::Hidden);
}

TEST(display_and_fixups) {
  const auto d = [](std::string_view css) { return styled("display:" + std::string(css)).display; };
  EXPECT_EQ(d("inline"), Display::Inline);
  EXPECT_EQ(d("inline flow-root"), Display::InlineBlock);
  EXPECT_EQ(d("block flow"), Display::Block);
  EXPECT_EQ(d("flow-root block"), Display::FlowRoot);
  EXPECT_EQ(d("inline grid"), Display::InlineGrid);
  EXPECT_EQ(d("-webkit-box"), Display::Flex);
  EXPECT_EQ(d("table-caption"), Display::TableCaption);
  EXPECT_EQ(d("none;display:none block"), Display::None);
  EXPECT_EQ(d("none;display:inline-block flow"), Display::None);
  EXPECT_EQ(d("none;display:bogus"), Display::None);
  EXPECT_EQ(d("inline;float:left"), Display::Block);
  EXPECT_EQ(d("inline-table;position:absolute"), Display::Table);
  EXPECT_EQ(d("table-cell;float:right"), Display::Block);
  EXPECT_EQ(d("none;float:right"), Display::None);
  EXPECT_EQ(d("inline;position:relative"), Display::Inline);
  EXPECT_EQ(styled("float:left;position:fixed").floating, Float::None);
  EXPECT_EQ(styled("position:-webkit-sticky").position, Position::Sticky);
  const Page page("<html id='x'><body></body></html>", "html{display:inline}");
  EXPECT_EQ(page.style().display, Display::Block);
}

TEST(pseudo_elements) {
  const auto text = [](std::string_view content,
                       std::string_view body = "<q id='x' title='T'></q>") {
    const Page page(body, "#x::before{content:" + std::string(content) + "}");
    const auto s = page.pseudo(PseudoElement::Before);
    return s ? s->content : "(none)";
  };
  EXPECT_EQ(text("'a' \"b\" attr(title)"), "abT");
  EXPECT_EQ(text("''"), "");
  EXPECT_EQ(text("none"), "(none)");
  EXPECT_EQ(text("normal"), "(none)");
  EXPECT_EQ(text("'\\201C'"), "\u201c");
  EXPECT_EQ(text("bogus"), "\u201c");  // the built-in rule
  EXPECT_EQ(text("open-quote", "<q><q id='x'></q></q>"), "\u2018");
  EXPECT_EQ(text("'x' / 'alt'"), "x");
  EXPECT_EQ(text("attr(nope)"), "");
  EXPECT_EQ(text("'a';display:none"), "(none)");

  const Page page(
      "<p id='x' class='a'></p>",
      "p{color:red;width:9px} p:after{content:'z';float:left} .a::after{height:2em;font-size:10px}"
      "p::before{color:blue}");
  const auto s = page.pseudo(PseudoElement::After);
  EXPECT(s && hex(s->color) == kRed && s->width.isAuto && s->height.px == 20 &&
         s->display == Display::Block);
  EXPECT(!page.pseudo(PseudoElement::Before));
  EXPECT_EQ(page.style().height.isAuto, true);
}

// ---- Conditions ----

TEST(media_queries) {
  Page page("<p id='x'></p>");
  for (const std::string_view q : {"",
                                   " ",
                                   "all",
                                   "screen",
                                   "SCREEN",
                                   "only screen",
                                   "not print",
                                   "print, screen",
                                   "(min-width:800px)",
                                   "(max-width:800px)",
                                   "screen and (min-width:50em)",
                                   "(width:800px)",
                                   "(width>=800px)",
                                   "(400px<width<=800px)",
                                   "(800px>=width>400px)",
                                   "(width > 10em)",
                                   "(799px < width)",
                                   "(orientation:landscape)",
                                   "(aspect-ratio:4/3)",
                                   "(min-aspect-ratio: 1)",
                                   "(resolution:1dppx)",
                                   "(min-resolution:96dpi)",
                                   "(-webkit-min-device-pixel-ratio:1)",
                                   "(prefers-color-scheme:light)",
                                   "(prefers-reduced-motion:no-preference)",
                                   "(hover)",
                                   "(hover:hover) and (pointer:fine)",
                                   "(any-pointer)",
                                   "(color)",
                                   "(min-color:8)",
                                   "not (width<100px)",
                                   "(width<1px) or (height)",
                                   "((width))",
                                   "not ((width<1px) or (height<1px))",
                                   "(min-width:calc(100px*8))",
                                   "(bogus) or (width)",
                                   "not all and (width<1px)",
                                   "(bogus), all",
                                   "not (scripting)",
                                   "screen and (width) and (height)",
                                   "supports(color:red) screen",
                                   "layer(a.b) all"}) {
    if (!page.engine.matchesMedia(q)) twb::test::fail(__FILE__, __LINE__) << q << '\n';
  }
  for (const std::string_view q : {"print",
                                   "not all",
                                   "not screen",
                                   "tv",
                                   "(min-width:801px)",
                                   "(max-width:799.9px)",
                                   "(width<800px)",
                                   "(orientation:portrait)",
                                   "(min-resolution:2x)",
                                   "(prefers-color-scheme:dark)",
                                   "(prefers-reduced-motion)",
                                   "(hover:none)",
                                   "(pointer:coarse)",
                                   "(bogus)",
                                   "not (bogus)",
                                   "(width",
                                   "(width)and(height), ",
                                   "(width) and (height) or (color)",
                                   "screen (width)",
                                   "screen or (width)",
                                   "and",
                                   "screen and",
                                   "(min-width)",
                                   "(min-width:5)",
                                   "(width:>5px)",
                                   "(400px<width>300px)",
                                   "(monochrome)",
                                   "(-webkit-min-device-pixel-ratio:1.5)",
                                   "5px",
                                   ",",
                                   "supports(bogus:1) all"}) {
    if (page.engine.matchesMedia(q) && q != "(width") {
      twb::test::fail(__FILE__, __LINE__) << q << '\n';
    }
  }
  page.setCss(
      "p{color:red}@media (max-width:500px){p{color:blue}@media (height<100px){p{color:lime}}}");
  EXPECT_EQ(hex(page.style().color), kRed);
  page.engine.setViewport({400, 600, 2});
  EXPECT_EQ(hex(page.style().color), kBlue);
  EXPECT(page.engine.matchesMedia("(min-resolution:2dppx) and (orientation:portrait)"));
  page.engine.setViewport({400, 60, 2});
  EXPECT_EQ(hex(page.style().color), 0x00ff00ffu);
  page.setCss("p{width:10vw;border:1.7px solid}");
  EXPECT_EQ(page.style().width.px, 40);
  EXPECT_EQ(page.style().border.top.width, 1.5f);  // whole device pixels
}

TEST(supports) {
  const auto is = [](std::string_view condition) {
    return color("<p id='x'></p>", "@supports " + std::string(condition) + "{p{color:red}}") ==
           kRed;
  };
  for (const std::string_view c :
       {"(color:red)", "(--a:b)", "(margin: 1px 2px)", "(color:red) and (width:1px)",
        "(display:var(--a))", "(foo:bar) or (color:red)", "not (foo:bar)", "((color:red))",
        "(not (foo:bar))", "selector(a > b)", "(selector(a:is(b)))", "(display:grid)",
        "not selector(:bogus)", "(color:red !important)"}) {
    if (!is(c)) twb::test::fail(__FILE__, __LINE__) << c << '\n';
  }
  for (const std::string_view c :
       {"(foo:bar)", "(color:bogus)", "not (color:red)", "(color:red) and (foo:bar)", "",
        "color:red", "not (display:grid)", "(color:red) or (color:red) and (color:red)",
        "selector(:bogus)", "(color)", "font-tech(color-COLRv1)"}) {
    if (is(c)) twb::test::fail(__FILE__, __LINE__) << c << '\n';
  }
}

// ---- Flexible boxes ----

TEST(flex_properties) {
  auto s = styled("flex:1");
  EXPECT(s.flexGrow == 1 && s.flexShrink == 1 && s.flexBasis == (Length{false, 0, 0}));
  s = styled("flex:2 3px");
  EXPECT(s.flexGrow == 2 && s.flexShrink == 1 && s.flexBasis.px == 3);
  s = styled("flex:none");
  EXPECT(s.flexGrow == 0 && s.flexShrink == 0 && s.flexBasis.isAuto);
  s = styled("flex-flow:wrap column-reverse;gap:1px 2%;order:-3");
  EXPECT(s.flexWrap == FlexWrap::Wrap && s.flexDirection == FlexDirection::ColumnReverse && s.order == -3);
  EXPECT(s.rowGap.px == 1 && s.columnGap.percent == 2);
  s = styled("place-items:center end;justify-content:safe center;align-content:left;align-self:last baseline");
  EXPECT(s.alignItems.kind == Alignment::Kind::Center && s.justifyItems.kind == Alignment::Kind::End);
  EXPECT(s.justifyContent.safety == Alignment::Safety::Safe && s.alignContent.kind == Alignment::Kind::Normal);
  EXPECT(s.alignSelf.kind == Alignment::Kind::LastBaseline);
  s = styled("aspect-ratio:16/9;width:fit-content;min-width:auto;max-height:max-content");
  EXPECT(std::abs(s.aspectRatio - 16.f / 9) < 1e-5f && !s.aspectRatioAuto);
  EXPECT(s.width.intrinsic == Intrinsic::FitContent && s.maxHeight.intrinsic == Intrinsic::MaxContent);
}

// ---- Built-in styles ----

TEST(grid_properties) {
  const auto text = [](std::string_view style, Prop p) { return serialize(p, styled(style)); };
  EXPECT_EQ(text("grid-template-columns:[a] 1fr [b c] minmax(1em, auto) repeat(2, 10px [d])", Prop::GridTemplateColumns),
            "[a] 1fr [b c] minmax(16px, auto) 10px [d] 10px [d]");
  EXPECT_EQ(text("grid-template-columns:repeat(auto-fill, minmax(10%, 1fr))", Prop::GridTemplateColumns),
            "repeat(auto-fill, minmax(10%, 1fr))");
  EXPECT_EQ(text("grid-template-areas:'a  a' 'b .'", Prop::GridTemplateAreas), "\"a a\" \"b .\"");
  EXPECT_EQ(text("grid-template-areas:'a b' 'b a'", Prop::GridTemplateAreas), "none");
  EXPECT_EQ(text("grid-area:x", Prop::GridArea), "x");
  EXPECT_EQ(text("grid-area:x", Prop::GridColumnEnd), "x");
  EXPECT_EQ(text("grid-area:1 / 2", Prop::GridArea), "1 / 2");
  EXPECT_EQ(text("grid-row:span 2 / -1", Prop::GridRow), "span 2 / -1");
  EXPECT_EQ(text("grid-row:0", Prop::GridRow), "auto");
  EXPECT_EQ(text("grid-auto-flow:dense", Prop::GridAutoFlow), "dense");
  EXPECT_EQ(text("grid:auto-flow dense 10px / 1fr", Prop::GridAutoRows), "10px");
  EXPECT_EQ(text("grid:auto-flow dense 10px / 1fr", Prop::GridTemplateColumns), "1fr");
  EXPECT_EQ(text("grid-template:'a' 10px 'b' / 1fr", Prop::GridTemplateRows), "10px auto");
}

TEST(user_agent_styles) {
  const Page page(
      "<h1 id='h'></h1><ul id='u'><li id='l'><ul id='v'><li><ol><li><ul "
      "id='w'></ul></li></ol></li></ul></li></ul>"
      "<pre id='p'></pre><a id='a' href='x'></a><a id='n'></a><table id='t'><tr id='r'><th "
      "id='c'></th></tr></table>"
      "<noscript id='s'></noscript><script id='j'></script><template id='m'></template><center "
      "id='e'>"
      "<table id='f'></table><p id='g' style='margin:0 1px'></p></center><hr id='k'/><p id='q'></p>"
      "<div hidden='' id='i'></div><div hidden='' id='o' style='display:block'></div>");
  EXPECT_EQ(page.style(*page.document.body()).margin.left.px, 8);
  EXPECT_EQ(page.style(*page.document.head()).display, Display::None);
  const auto h = page.style("h");
  EXPECT(h.fontSize == 32 && h.fontWeight == 700 && near(h.margin.top.px, 21.44f) &&
         h.display == Display::Block);
  EXPECT(page.style("u").listStyleType == ListStyleType::Disc &&
         page.style("u").margin.top.px == 16);
  EXPECT(page.style("v").listStyleType == ListStyleType::Circle &&
         page.style("v").margin.top.px == 0);
  EXPECT_EQ(page.style("w").listStyleType, ListStyleType::Square);
  EXPECT_EQ(page.style("l").display, Display::ListItem);
  EXPECT(page.style("p").whiteSpace == WhiteSpace::Pre && page.style("p").fontSize == 13);
  EXPECT(hex(page.style("a").color) == 0x0000eeff && page.style("a").textDecoration.underline);
  EXPECT_EQ(page.style("a").cursor, Cursor::Pointer);
  EXPECT_EQ(hex(page.style("n").color), kBlack);
  const auto th = page.style("c");
  EXPECT(th.textAlign == TextAlign::Center && th.fontWeight == 700 &&
         th.verticalAlign == VerticalAlign::Middle);
  EXPECT(th.display == Display::TableCell && th.padding.left.px == 1);
  EXPECT_EQ(page.style("s").display, Display::Inline);
  EXPECT_EQ(page.style("j").display, Display::None);
  EXPECT_EQ(page.style("m").display, Display::None);
  EXPECT(page.style("f").margin.left.isAuto && page.style("f").margin.right.isAuto);
  EXPECT_EQ(page.style("g").margin.left.px, 1);
  EXPECT_EQ(page.style("g").textAlign, TextAlign::Center);
  EXPECT(page.style("k").border.top.width == 1 && page.style("k").margin.left.isAuto);
  EXPECT_EQ(page.style("q").margin.top.px, 16);
  EXPECT_EQ(page.style("i").display, Display::None);
  EXPECT_EQ(page.style("o").display, Display::Block);
}

TEST(presentational_attributes) {
  const Page page(
      "<html><body bgcolor='#112233' text='red' link='lime' topmargin='3'>"
      "<table id='t' width='50%' height='20' border='2' cellpadding='5' align='center' "
      "bgcolor='chucknorris'>"
      "<tr valign='top' align='right'><td id='d' width='30' nowrap='' "
      "background='b.png'></td></tr></table>"
      "<font id='f' color='#0f0' size='+2' face='Arial, serif'></font><font id='g' size='1'></font>"
      "<img id='i' align='left' width='10' height='20%' hspace='4' border='1'/><img id='j' "
      "align='middle'/>"
      "<ol id='o' type='a'></ol><li id='l' type='I'></li><p id='p' align='CENTER'></p>"
      "<div id='v' align='right'><div id='w'></div></div><br id='b' clear='all'/><a id='a' "
      "href='x'></a>"
      "<hr id='h' align='left' size='10' color='red' width='50'/><table id='u' border='0' "
      "align='right'></table>"
      "</body></html>",
      "#g{color:blue}");
  const auto body = page.style(*page.document.body());
  EXPECT(hex(body.backgroundColor) == 0x112233ff && hex(body.color) == kRed);
  EXPECT(body.margin.top.px == 3 && body.margin.left.px == 8);
  const auto t = page.style("t");
  EXPECT(t.width.percent == 50 && t.height.px == 20 && t.border.top.width == 2 &&
         t.margin.left.isAuto);
  EXPECT(t.border.top.style == BorderStyle::Outset && hex(t.backgroundColor) == 0xc00000ff);
  const auto d = page.style("d");
  EXPECT(d.width.px == 30 && d.padding.top.px == 5 && d.border.top.width == 1);
  EXPECT(d.whiteSpace == WhiteSpace::Nowrap && d.textAlign == TextAlign::Right);
  EXPECT(d.verticalAlign == VerticalAlign::Top && valueOf(d, Prop::BackgroundImage) == "url(\"http://t/b.png\")");
  const auto f = page.style("f");
  EXPECT(hex(f.color) == 0x00ff00ff && f.fontSize == 24 && f.fontFamilies[0] == "Arial");
  EXPECT(page.style("g").fontSize == 10 && hex(page.style("g").color) == kBlue);
  const auto i = page.style("i");
  EXPECT(i.floating == Float::Left && i.width.px == 10 && i.height.percent == 20 &&
         i.margin.right.px == 4);
  EXPECT(i.border.left.width == 1 && page.style("j").verticalAlign == VerticalAlign::Middle);
  EXPECT_EQ(page.style("o").listStyleType, ListStyleType::LowerAlpha);
  EXPECT_EQ(page.style("l").listStyleType, ListStyleType::UpperRoman);
  EXPECT_EQ(page.style("p").textAlign, TextAlign::Center);
  EXPECT_EQ(page.style("v").textAlign, TextAlign::Right);
  EXPECT(page.style("w").margin.left.isAuto && !page.style("w").margin.right.isAuto);
  EXPECT_EQ(page.style("b").clear, Clear::Both);
  EXPECT_EQ(hex(page.style("a").color), 0x00ff00ffu);
  const auto h = page.style("h");
  EXPECT(h.margin.left.px == 0 && h.margin.right.isAuto && h.height.px == 8 && h.width.px == 50);
  EXPECT(h.border.top.style == BorderStyle::Solid && hex(h.border.top.color) == kRed);
  EXPECT(page.style("u").border.top.width == 0 && page.style("u").floating == Float::Right);
}

TEST(inherited_from) {
  const Page page("<p id='x'></p>", "p{color:red;width:3px;--a:4px;font-family:F}");
  const auto s = ComputedStyle::inheritedFrom(page.style());
  EXPECT(hex(s.color) == kRed && s.width.isAuto && s.fontFamilies[0] == "F" && s.internal);
  EXPECT(hex(s.border.top.color) == kRed && s.display == Display::Inline);
}

TEST(document_changes) {
  Page page("<p id='x'></p>", ".a{color:red} [k]{width:1px}");
  EXPECT_EQ(hex(page.style().color), kBlack);
  page["x"].setAttribute(Atom("class"), "a");
  page["x"].setAttribute(Atom("k"), "");
  EXPECT(hex(page.style().color) == kRed && page.style().width.px == 1);
  page["x"].setAttribute(Atom("style"), "color:blue");
  EXPECT_EQ(hex(page.style().color), kBlue);
  page.document.quirksMode = dom::QuirksMode::Full;
  page["x"].setAttribute(Atom("class"), "A");
  page["x"].removeAttribute("style");
  EXPECT_EQ(hex(page.style().color), kRed);
}

// Prints how long a large page takes. The limit is far above that, so that it
// only catches a change in complexity.
TEST(large_page) {
  std::string css = ":root{--c:#123456;--pad:3px}";
  for (int i = 0; i < 2000; ++i) {
    const std::string n = std::to_string(i);
    switch (i % 5) {
      case 0: css += ".c" + n + "{color:var(--c);padding:var(--pad) 4px;margin:0 auto}"; break;
      case 1: css += ".s" + n + " .c" + n + " > a{display:block;width:calc(100% - 4px)}"; break;
      case 2: css += "#i" + n + ",div.c" + n + ":hover{border:1px solid red}"; break;
      case 3: css += ".c" + n + " li:first-child{font-size:1.2em;line-height:1.5}"; break;
      default: css += "ul.c" + n + " li a:not(.c1){background:#fff;text-decoration:none}";
    }
  }
  std::string body;
  for (int i = 0; i < 1250; ++i) {
    const std::string n = std::to_string(i * 7 % 2000), m = std::to_string(i % 2000);
    body += "<div class='s" + n + " wrap'><ul class='c" + n + " c" + m + "' id='i" + n +
            "'><li><a href='x'>t</a></li><li class='c" + m +
            "'><a href='y' class='c1'>u</a></li></ul>"
            "<p class='c" +
            n + "'>v</p><span>w</span></div>";
  }
  const Page page(body, css);
  struct Item {
    const dom::Element* element;
    size_t parent;
  };
  std::vector<Item> items;
  std::vector<ComputedStyle> styles;
  const std::clock_t start = std::clock();  // not affected by other processes
  const dom::Element* root = page.document.documentElement();
  styles.push_back(page.engine.styleFor(*root, nullptr));
  items.push_back({root, 0});
  for (size_t i = 0; i < items.size(); ++i) {
    for (const dom::Element* c = items[i].element->firstElementChild(); c; c = c->nextElement()) {
      items.push_back({c, i});
      styles.push_back(page.engine.styleFor(*c, &styles[i]));
      page.engine.styleForPseudo(*c, PseudoElement::Before, styles.back());
    }
  }
  const double ms = 1000.0 * static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
  std::cerr << "styled " << items.size() << " elements in " << ms << " ms\n";
  EXPECT(items.size() > 10000);
  EXPECT(ms < 20000);
}

TEST(matrices_can_be_taken_apart) {
  const auto near = [](const Matrix& a, const Matrix& b) {
    for (size_t i = 0; i < 16; ++i) {
      if (std::abs(a.m[i] - b.m[i]) > 1e-6) return false;
    }
    return true;
  };
  const Matrix all[] = {
      Matrix(),
      Matrix::translation(3, -4, 5) * Matrix::rotation(0, 0, 1, 30) * Matrix::scaling(2, 3),
      Matrix::rotation(1, 2, 3, 100) * Matrix::scaling(1, 2, 3),
      Matrix::rotation(0, 1, 0, 180),
      Matrix::skewing(20, 0) * Matrix::rotation(1, 0, 0, -50),
      Matrix::perspective(300) * Matrix::rotation(0, 1, 0, 40) * Matrix::translation(1, 2, 3),
      Matrix::scaling(-1, 1) * Matrix::rotation(0, 0, 1, 10),
  };
  for (const Matrix& m : all) {
    const auto parts = decompose(m);
    Matrix same = m;  // as projections go
    for (double& v : same.m) v /= m.m[15];
    EXPECT(parts && near(recompose(*parts), same));
    EXPECT(m.inverse() && near(*m.inverse() * m, Matrix()));
  }
  EXPECT(near(mix(Matrix(), Matrix::rotation(0, 0, 1, 80), 0.25), Matrix::rotation(0, 0, 1, 20)));
  EXPECT(near(mix(Matrix::translation(10, 0), Matrix::translation(20, 0) * Matrix::scaling(3, 3), 0.5), Matrix::translation(15, 0) * Matrix::scaling(2, 2)));
}

TEST(values_that_are_lists) {
  const auto value = [](std::string_view css, Prop p) { return valueOf(styled(std::string(css)), p); };
  EXPECT_EQ(value("box-shadow:red 1px 1em", Prop::BoxShadow), "rgb(255, 0, 0) 1px 16px 0px 0px");
  EXPECT_EQ(value("transform:translate(50%, 1em) rotate(.5turn)", Prop::Transform), "translate(50%, 16px) rotate(180deg)");
  EXPECT_EQ(value("transform:translate(5)", Prop::Transform), "none");
  EXPECT_EQ(value("filter:blur(2px) brightness(50%)", Prop::Filter), "blur(2px) brightness(0.5)");
  EXPECT_EQ(value("background-image:radial-gradient(circle at left, red, blue 30%)", Prop::BackgroundImage),
            "radial-gradient(circle at 0% 50%, rgb(255, 0, 0), rgb(0, 0, 255) 30%)");
  EXPECT_EQ(value("transition:opacity 1s ease-in 200ms, left 2s", Prop::TransitionProperty), "opacity, left");
  EXPECT_EQ(value("transition:opacity 1s ease-in 200ms, left 2s", Prop::TransitionDelay), "0.2s, 0s");
  EXPECT_EQ(value("animation:1s spin infinite", Prop::AnimationName), "spin");
  EXPECT_EQ(value("clip-path:inset(1px 2px round 3px)", Prop::ClipPath), "inset(1px 2px round 3px)");
}

TEST(values_in_between) {
  const auto between = [](std::string from, std::string to, double at, Prop p) {
    const ComputedStyle a = styled(from), b = styled(to);
    ComputedStyle out = a;
    return mix(p, a, b, at, out) ? hasTerms(p) ? valueOf(out, p) : serialize(p, out) : "nothing";
  };
  EXPECT_EQ(between("width:10px", "width:50%", 0.5, Prop::Width), "calc(25% + 5px)");
  EXPECT_EQ(between("width:10px", "width:20px", -2, Prop::Width), "0px");
  EXPECT_EQ(between("width:auto", "width:20px", 0.5, Prop::Width), "nothing");
  EXPECT_EQ(between("z-index:-2", "z-index:-1", 0.5, Prop::ZIndex), "-1");
  EXPECT_EQ(between("background-color:transparent", "background-color:red", 0.5, Prop::BackgroundColor), "rgba(255, 0, 0, 0.5)");
  EXPECT_EQ(between("transform:none", "transform:translate(10px) rotate(90deg)", 0.5, Prop::Transform), "translate(5px, 0px) rotate(45deg)");
  EXPECT_EQ(between("box-shadow:none", "box-shadow:black 2px 4px", 0.5, Prop::BoxShadow), "rgba(0, 0, 0, 0.5) 1px 2px 0px 0px");
  // Worked out first, not mixed as transparent black.
  EXPECT_EQ(between("box-shadow:light-dark(currentcolor, red) 0 0", "box-shadow:light-dark(currentcolor, red) 2px 4px", 0.5, Prop::BoxShadow), "rgb(0, 0, 0) 1px 2px 0px 0px");
  EXPECT_EQ(between("float:left", "float:right", 0.5, Prop::Float), "nothing");
}

TEST(timing_functions) {
  const auto at = [](const std::string& f, double x, bool isBefore = false) {
    return ease(termsOf(styled("animation-timing-function:" + f), Prop::AnimationTimingFunction)[0], x, isBefore);
  };
  const auto isAbout = [](double a, double b) { return std::abs(a - b) < 0.001; };
  EXPECT(isAbout(at("linear", 0.3), 0.3));
  EXPECT(isAbout(at("ease-in-out", 0.5), 0.5));
  EXPECT(isAbout(at("cubic-bezier(0,0,1,.5)", 2), 1));
  EXPECT(isAbout(at("steps(2)", 0.6), 0.5));
  EXPECT(isAbout(at("steps(2, start)", 0), 0.5));
  EXPECT(isAbout(at("steps(2, start)", 0, true), 0));
  EXPECT(isAbout(at("linear(0, 1 25%, 0)", 0.25), 1));
}

TEST(where_an_animation_is) {
  Timing t;
  t.delay = 100;
  t.duration = 1000;
  t.iterations = 2.5;
  t.direction = Timing::Direction::Alternate;
  EXPECT(momentAt(t, 50, false).phase == Phase::Before);
  EXPECT(!momentAt(t, 50, false).progress);
  EXPECT_EQ(*momentAt(t, 350, false).progress, 0.25);
  EXPECT_EQ(*momentAt(t, 1350, false).progress, 0.75);
  EXPECT_EQ(momentAt(t, 1350, false).iteration, 1);
  EXPECT(!momentAt(t, 9999, false).progress);
  t.fill = Timing::Fill::Both;
  EXPECT_EQ(*momentAt(t, 50, false).progress, 0);
  EXPECT_EQ(*momentAt(t, 9999, false).progress, 0.5);

  using State = Animation::State;
  Animation a(Animation::Kind::Script);
  a.timing.duration = 100;
  EXPECT(a.state(0) == State::Idle);
  a.play(0);
  EXPECT(a.isPending());
  a.tick(10);
  EXPECT_EQ(*a.time(60), 50);
  a.reverse(60);
  a.tick(60);
  EXPECT_EQ(*a.time(80), 30);
  a.pause(80);
  a.tick(80);
  EXPECT_EQ(*a.time(1000), 30);
  a.finish(1000);
  EXPECT(a.state(1000) == State::Finished);
  EXPECT_EQ(*a.time(1000), 0);
  a.cancel(1000);
  EXPECT(a.state(1000) == State::Idle);
}

TEST(registered_properties) {
  constexpr std::string_view kBody = "<div id='o'><p id='x'></p></div>";
  const auto value = [&](std::string css, std::string_view id = "x", std::string_view name = "--a") {
    const Page p(kBody, css);
    return customProperty(p.style(id), name);
  };
  const std::string length = "@property --a{syntax:'<length>';inherits:false;initial-value:3px}";
  EXPECT_EQ(value(length), "3px");
  EXPECT_EQ(value(length + "#x{font-size:20px;--a:calc(1em + 2px)}"), "22px");
  EXPECT_EQ(value(length + "#o{--a:5px}"), "3px");
  EXPECT_EQ(value(length + "#o{--a:5px}", "o"), "5px");
  EXPECT_EQ(value(length + "#o{--a:5px}#x{--a:inherit}"), "5px");
  EXPECT_EQ(value(length + "#o{--a:5px}#x{--a:red}"), "3px");  // invalid
  EXPECT_EQ(value(length + "#o{--b:1;--a:5px}#x{--b:var(--a)}", "x", "--b"), "3px");
  const std::string color = "@property --a{syntax:'<color>|none';inherits:true;initial-value:none}";
  EXPECT_EQ(value(color + "#o{--a:red}"), "rgb(255, 0, 0)");
  EXPECT_EQ(value(color + "#o{--a:red}#x{--a:1px}"), "rgb(255, 0, 0)");
  EXPECT_EQ(value(color + "#o{--a:red}#x{--a:initial}"), "none");
  // The last one counts, but not one that isn't valid or doesn't apply.
  EXPECT_EQ(value(color + length + "@property --a{syntax:'<length>';inherits:false}@media print{" + color + "}"), "3px");
  EXPECT_EQ(value("@property --a{syntax:'<length>';inherits:false;initial-value:1em}"), "");
  EXPECT_EQ(value("@property --a{syntax:'*';inherits:false}#o{--a:x}"), "");
  EXPECT_EQ(value("@property --a{syntax:'<transform-list>';inherits:false;initial-value:translateX(calc(1px + 1px)) scale(2)}"), "translateX(2px) scale(2)");
  // None is no image, though a light-dark() of two may be none each; a property that takes none names it itself.
  EXPECT_EQ(value("@property --a{syntax:'<image>';inherits:false;initial-value:none}"), "");
  EXPECT_EQ(value("@property --a{syntax:'<image>';inherits:false;initial-value:url(a.png) none}"), "");
  EXPECT_EQ(value("@property --a{syntax:'<image>';inherits:false;initial-value:light-dark(none, none)}"), "none");
  EXPECT_EQ(value("@property --a{syntax:'<image>';inherits:false;initial-value:light-dark(none, url(a.png))}"), "none");
  EXPECT(value("@property --a{syntax:'<image>';inherits:false;initial-value:url(a.png)}").starts_with("url("));

  EXPECT(Syntax::parse(" * ") && Syntax::parse("<length>+ | a\\ b#") && Syntax::parse("<transform-list>"));
  for (const std::string_view s : {"", "|", "a b", "<length", "<Length>", "<length>++", "* | a", "initial", "<transform-list>+", "a,b", "<length> #"}) EXPECT(!Syntax::parse(s));
  const auto rule = RuleNode::parseSheet("@property --a{initial-value:  1px ;inherits:TRUE;syntax:\"<length>\"}@property a{syntax:'*';inherits:true}");
  EXPECT_EQ(rule->rules().size(), 1);
  EXPECT_EQ(rule->rules()[0]->text(), "@property --a { syntax: \"<length>\"; inherits: true; initial-value: 1px; }");
}

TEST(animations_as_one_value) {
  const auto value = [](std::string css) { return serialize(Prop::Animation, styled("animation:" + css)); };
  EXPECT_EQ(value("none"), "none");
  EXPECT_EQ(value("spin 1s linear infinite, 2s b"), "1s linear infinite spin, 2s b");
  EXPECT(value("ease ease 1s").ends_with(" ease"));
  EXPECT_EQ(valueOf(styled("animation-name:'a b', \"none\", c"), Prop::AnimationName), "a\\ b, \"none\", c");
}

TEST(stylesheets_as_scripts_see_them) {
  const auto text = [](const std::string& source) {
    std::string out;
    const auto sheet = RuleNode::parseSheet(source);
    for (const auto& r : sheet->rules()) out += r->text() + "|";
    return out;
  };
  EXPECT_EQ(text("P>b , a:HOVER:before{color:RED;margin:1px 1px;nope:1}"), "P > b, a:hover::before { color: red; margin: 1px; }|");
  EXPECT_EQ(text("*.a *|b:nth-child( ODD of .x)[c = d i]{}"), ".a b:nth-child(2n+1 of .x)[c=\"d\" i] { }|");
  EXPECT_EQ(text(".a{width:1px;.b{width:2px}+ i &{}height:3px}"),
            ".a {\n  width: 1px;\n  & .b { width: 2px; }\n  & + i & { }\n  height: 3px;\n}|");
  EXPECT_EQ(text("@media ALL and (MIN-width:3px),foo bar{a{}}"), "@media (min-width: 3px), not all {\n  a { }\n}|");
  EXPECT_EQ(text("@keyframes 'x y'{FROM,50%{top:0}nope{}}"), "@keyframes x\\ y {\n  0%, 50% { top: 0px; }\n}|");
  EXPECT_EQ(text("@import 'a.css' layer(b.c) supports(top:0) print;@layer a , b;@import 'd';::nope{}@nope{}a{}"),
            "@import url(\"a.css\") layer(b.c) supports(top:0) print;|@layer a, b;|@import url(\"d\");|a { }|");

  // Only what has changed is written anew.
  SheetModel model(Stylesheet::parse("a{ color :red }\n@media print{ b{}", nullptr), nullptr);
  const auto before = model.sheet();
  EXPECT_EQ(model.root().rules().size(), 2);
  EXPECT(model.sheet() == before);
  EXPECT(!RuleNode::parseRule("a{} b{}", model.root()));
  EXPECT(!RuleNode::parseRule("a", model.root()));
  model.root().rules()[1]->insert(0, RuleNode::parseRule("i{top:0", model.root()));
  EXPECT_EQ(model.root().source(), "a{ color :red }\n@media print {\n  i { top: 0px; }\n  b{}\n}\n");
  EXPECT(model.sheet() != before);
  EXPECT(model.root().rules()[0]->setPrelude("i, b"));
  EXPECT(!model.root().rules()[0]->setPrelude("i,"));
  EXPECT_EQ(model.root().rules()[0]->text(), "i, b { color: red; }");
}

TEST(every_grammar_can_be_read) {
  // They are read when they are needed first.
#define X(name, css, inherited) styled(css ":no-such-thing");
  TWB_CSS_LONGHANDS(X)
#undef X
}

TEST(svg_properties) {
  const auto value = [](std::string_view css, Prop p) { return valueOf(styled(std::string(css)), p); };
  EXPECT_EQ(value("stroke-dasharray:1 2px,30%", Prop::StrokeDasharray), "1px, 2px, 30%");
  EXPECT_EQ(value("stroke-dasharray:1,-2", Prop::StrokeDasharray), "none");
  EXPECT_EQ(value("fill:url(#a) red", Prop::Fill), "url(\"#a\") rgb(255, 0, 0)");
  EXPECT_EQ(value("fill:none", Prop::Fill), "none");
  EXPECT_EQ(value("", Prop::Fill), "rgb(0, 0, 0)");
  EXPECT_EQ(value("stroke-width:3", Prop::StrokeWidth), "3px");
}

TEST(shadow_trees_have_their_own_rules) {
  Page p("<div id='h' class='c'><b id='s' class='in'></b><u id='u'></u></div><p id='o' class='in'></p>",
         ".in { color: red } #h { width: 1px } ::part(k) { color: blue }");
  dom::DocumentFragment& root = p["h"].attachShadow({});
  dom::Element &inner = p.document.createElement("i"), &slot = p.document.createElement("slot"), &style = p.document.createElement("style");
  inner.setAttribute(Atom("class"), "in");
  root.append(style);
  root.append(inner);
  root.append(slot);
  // The parents are those of the tree that is shown.
  const auto styleOf = [&](const dom::Element& e) {
    std::vector<const dom::Element*> path;
    for (const dom::Element* at = &e; at; at = at->flatParent()) path.push_back(at);
    ComputedStyle s = p.engine.styleFor(*path.back(), nullptr);
    for (size_t i = path.size() - 1; i-- > 0;) s = p.engine.styleFor(*path[i], &s);
    return s;
  };
  EXPECT_EQ(hex(styleOf(inner).color), kBlack);
  inner.setAttribute(Atom("part"), "j k");
  EXPECT_EQ(hex(styleOf(inner).color), kBlue);
  EXPECT_EQ(hex(styleOf(p["o"]).color), kRed);
  EXPECT_EQ(styleOf(p["h"]).width.px, 1.0f);
}
