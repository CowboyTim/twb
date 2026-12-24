// Lays out real HTML and CSS and checks where things end up.

#include "layout/layout.h"

#include <cmath>

#include "dom/forms.h"
#include "html/parser.h"
#include "test.h"

using namespace twb;
using gfx::Rect;

namespace {

class Fonts final : public layout::FontProvider {
 public:
  const gfx::Font* fontFor(const css::ComputedStyle&, char32_t) override {
    static const auto font = gfx::Font::create(gfx::openSystemFont());
    return font.get();
  }
};

// "WxH.png" has that size, and anything else fails to load.
class Images final : public layout::ImageProvider {
 public:
  layout::ImageInfo imageFor(const dom::Element& img) override {
    const std::string* src = img.attribute("src");
    return src ? backgroundFor(*src) : layout::ImageInfo{0, 0, 0, true};
  }
  layout::ImageInfo backgroundFor(const std::string& url) override {
    int w = 0, h = 0;
    if (std::sscanf(url.c_str(), "%dx%d.png", &w, &h) != 2) return {0, 0, 0, true};
    return {1, static_cast<float>(w), static_cast<float>(h), false};
  }
};

class Page {
 public:
  // `css` comes on top of a reset that makes sizes predictable.
  Page(std::string_view css, std::string_view body, float width = 600, float height = 400)
      : styles_(document_, [](std::string_view u) { return std::string(u); }) {
    html::Parser parser(document_);
    parser.write("<!DOCTYPE html><style></style><body>");
    parser.write(body);
    parser.finish();
    const std::string sheet =
        "html,body{margin:0}body{font-size:16px;line-height:20px}p,ul{margin:0}" + std::string(css);
    viewport_ = {width, height, 1};
    styles_.setViewport(viewport_);
    styles_.setAuthorSheets(
        {{css::Stylesheet::parse(sheet, [](std::string_view u) { return std::string(u); }), ""}});
    layout = layout::Layout::create(document_, styles_, viewport_, fonts_, images_);
  }

  Rect at(std::string_view id) const {
    const dom::Element* e = document_.elementById(id);
    const auto r = e ? layout->boundsOf(*e) : std::nullopt;
    if (!r) test::fail(__FILE__, __LINE__) << "no box for #" << id << '\n';
    return r.value_or(Rect());
  }

  // The id of the element at a point.
  std::string hit(float x, float y, float scrollY = 0) const {
    const dom::Node* n = layout->nodeAt(x, y, 0, scrollY).node;
    while (n && !(dom::asElement(n) && !dom::asElement(n)->id().empty())) n = n->parent();
    return n ? dom::asElement(n)->id().str() : "";
  }

  std::vector<gfx::DisplayItem> paint(float scrollY = 0) {
    gfx::GlyphCache glyphs;
    return gfx::recordFrame(glyphs, [&](gfx::Canvas& c) { layout->paint(c, 0, scrollY, images_); }).items;
  }

  static float textWidth(std::string_view text, float size = 16) {
    return Fonts().fontFor({}, 'x')->shape(text, size).width;
  }

  dom::Element& element(std::string_view id) { return *document_.elementById(id); }
  void layOutAgain(const layout::Overlay& overlay = {}, float scrollY = 0) {
    layout = layout::Layout::create(document_, styles_, viewport_, fonts_, images_, overlay, scrollY);
  }

  std::unique_ptr<layout::Layout> layout;

 private:
  dom::Document document_;
  css::StyleEngine styles_;
  css::Viewport viewport_;
  Fonts fonts_;
  Images images_;
};

void expectRect(const Rect& got, const Rect& want, int line) {
  const auto near = [](float a, float b) { return std::abs(a - b) < 0.1f; };
  if (near(got.x, want.x) && near(got.y, want.y) && near(got.w, want.w) && near(got.h, want.h)) return;
  const auto print = [](std::ostream& o, const Rect& r) -> std::ostream& {
    return o << r.x << ',' << r.y << ' ' << r.w << 'x' << r.h;
  };
  std::ostream& out = test::fail(__FILE__, line);
  print(out << "expected ", want) << ", got ";
  print(out, got) << '\n';
}
#define EXPECT_RECT(got, ...) expectRect(got, Rect{__VA_ARGS__}, __LINE__)

// Whether a filled rectangle of this colour is drawn, and where.
std::optional<Rect> filled(const std::vector<gfx::DisplayItem>& items, uint32_t rgb) {
  const auto c = gfx::Color::rgb(rgb);
  for (const auto& item : items) {
    const auto* f = std::get_if<gfx::FillRect>(&item);
    if (f && f->color.r == c.r && f->color.g == c.g && f->color.b == c.b) return f->rect;
  }
  return std::nullopt;
}

}  // namespace

// ---- Blocks ----

TEST(blocks_stack_and_fill_the_width) {
  const Page p("#a{height:30px}#b{height:10px;margin:5px 20px;padding:3px;border:2px solid}",
               "<div id=a></div><div id=b></div><div id=c>x</div>");
  EXPECT_RECT(p.at("a"), 0, 0, 600, 30);
  EXPECT_RECT(p.at("b"), 20, 35, 560, 20);
  EXPECT_RECT(p.at("c"), 0, 60, 600, 20);
}

TEST(widths_obey_limits_and_auto_margins_center) {
  const Page p("#a{max-width:200px;margin:0 auto}#b{width:50%;margin-left:auto}"
               "#c{width:100px;padding:10px;box-sizing:border-box}#d{width:10px;min-width:40px}",
               "<div id=a>x</div><div id=b>x</div><div id=c>x</div><div id=d>x</div>");
  EXPECT_RECT(p.at("a"), 200, 0, 200, 20);
  EXPECT_RECT(p.at("b"), 300, 20, 300, 20);
  EXPECT_RECT(p.at("c"), 0, 40, 100, 40);
  EXPECT_RECT(p.at("d"), 0, 80, 40, 20);
}

TEST(margins_collapse) {
  const Page p("div{margin:20px 0}#in{margin:30px 0}#neg{margin-top:-5px}#empty{margin:50px 0}",
               "<div id=a>x</div><div id=out><div id=in>x</div></div><div id=neg>x</div>"
               "<div id=empty></div><div id=last>x</div>");
  EXPECT_RECT(p.at("a"), 0, 20, 600, 20);
  EXPECT_RECT(p.at("in"), 0, 70, 600, 20);
  EXPECT_RECT(p.at("out"), 0, 70, 600, 20);
  EXPECT_RECT(p.at("neg"), 0, 115, 600, 20);   // 30 - 5
  EXPECT_RECT(p.at("last"), 0, 185, 600, 20);  // through the empty one
}

TEST(padding_and_formatting_roots_stop_collapsing) {
  const Page p("#a{padding-top:1px}#b{overflow:hidden}p{margin:10px 0}",
               "<div id=a><p id=pa>x</p></div><div id=b><p id=pb>x</p></div>");
  EXPECT_RECT(p.at("pa"), 0, 11, 600, 20);
  EXPECT_RECT(p.at("b"), 0, 41, 600, 40);
  EXPECT_RECT(p.at("pb"), 0, 51, 600, 20);
}

TEST(percentage_heights_need_a_definite_parent) {
  const Page p("#a{height:100px}#b,#d{height:50%}", "<div id=a><div id=b>x</div></div><div><div id=d>x</div></div>");
  EXPECT_RECT(p.at("b"), 0, 0, 600, 50);
  EXPECT_RECT(p.at("d"), 0, 100, 600, 20);
}

TEST(blocks_inside_inlines_split_them) {
  const Page p("", "<a id=a>one<div id=d>two</div>three</a>");
  EXPECT_RECT(p.at("d"), 0, 20, 600, 20);
  EXPECT_EQ(p.layout->height(), 400.f);
  EXPECT_EQ(p.hit(5, 5), "a");
  EXPECT_EQ(p.hit(5, 45), "a");
}

// ---- Lines ----

TEST(text_wraps_between_words) {
  const float two = Page::textWidth("hello world");
  const Page p("#a{width:" + std::to_string(std::ceil(two)) + "px}",
               "<p id=a>hello  world\n <span id=s>hello</span> world <b id=b>again</b>");
  EXPECT_EQ(p.at("a").h, 60.f);
  EXPECT(std::abs(p.at("s").w - Page::textWidth("hello")) < 0.1f);
  EXPECT_EQ(std::floor(p.at("s").y / 20), 1.f);
  EXPECT_EQ(std::floor(p.at("b").y / 20), 2.f);
}

TEST(white_space_modes) {
  const Page p("p{width:50px}#pre{white-space:pre}#nowrap{white-space:nowrap}#wrap{white-space:pre-wrap}",
               "<p id=pre>one two three\nfour\n\nfive</p><p id=nowrap>one two\nthree four five</p>"
               "<p id=wrap>a\nb</p>");
  EXPECT_EQ(p.at("pre").h, 80.f);
  EXPECT_EQ(p.at("nowrap").h, 20.f);
  EXPECT_EQ(p.at("wrap").h, 40.f);
}

TEST(long_words_split_only_if_allowed) {
  const std::string word(60, 'm');
  const Page p("p{width:100px}#b{overflow-wrap:break-word}", "<p id=a>" + word + "</p><p id=b>" + word + "</p>");
  EXPECT_EQ(p.at("a").h, 20.f);
  EXPECT(p.at("b").h > 100);
  EXPECT(p.layout->width() > 600);  // the first one can be scrolled to
}

TEST(alignment_and_indent) {
  const float w = Page::textWidth("abc");
  const Page p("#r{text-align:right}#c{text-align:center}#i{text-indent:30px}",
               "<p id=r><span id=rs>abc </span></p><p id=c><span id=cs>abc</span></p><p id=i><span id=is>abc</span></p>");
  EXPECT(std::abs(p.at("rs").x - (600 - w)) < 0.1f);
  EXPECT(std::abs(p.at("cs").x - (600 - w) / 2) < 0.1f);
  EXPECT(std::abs(p.at("is").x - 30) < 0.1f);
}

TEST(justified_lines_reach_both_edges) {
  const float width = std::ceil(Page::textWidth("mm mm mm")) + 10;
  const Page p("p{text-align:justify;width:" + std::to_string(width) + "px}",
               "<p><span id=a>mm</span> mm <span id=b>mm</span> mmmmmmmm");
  EXPECT(std::abs(p.at("a").x) < 0.1f);
  EXPECT(std::abs(p.at("b").right() - width) < 0.1f);
}

TEST(images_sit_on_the_baseline) {
  const Page p("#m{vertical-align:middle}", "<p id=p>x<img id=i src=30x50.png></p><p id=q><img id=m src=10x60.png></p>");
  EXPECT_RECT(p.at("i"), Page::textWidth("x"), 0, 30, 50);
  EXPECT(p.at("p").h > 50 && p.at("p").h < 60);  // the descent goes below
  EXPECT(p.at("q").h >= 60 && p.at("q").h < 62);
}

TEST(image_sizes_keep_proportions) {
  const Page p("img{display:block}#a{width:50px}#b{max-width:100%}#c{height:10px}",
               "<img id=a src=100x40.png><img id=b src=1200x600.png><img id=c src=100x40.png>");
  EXPECT_RECT(p.at("a"), 0, 0, 50, 20);
  EXPECT_RECT(p.at("b"), 0, 20, 600, 300);
  EXPECT_RECT(p.at("c"), 0, 320, 25, 10);
}

TEST(broken_images_show_their_text) {
  const Page p("", "<p><img id=i src=none alt='a picture'></p>");
  EXPECT(std::abs(p.at("i").w - Page::textWidth("a picture")) < 0.1f);
}

TEST(inline_blocks_shrink_to_fit) {
  const Page p("#a{display:inline-block;padding:5px}", "<p id=p><span id=a>abc</span></p>");
  EXPECT(std::abs(p.at("a").w - Page::textWidth("abc") - 10) < 0.1f);
  EXPECT_EQ(p.at("a").h, 30.f);
  EXPECT_EQ(p.at("p").h, 30.f);
}

TEST(right_to_left_paragraphs) {
  const Page p("p{direction:rtl}", "<p><span id=a>\u05d0\u05d1</span> <span id=b>\u05d2\u05d3</span></p>");
  EXPECT(std::abs(p.at("a").right() - 600) < 0.1f);
  EXPECT(p.at("b").right() < p.at("a").x);
}

// ---- Floats and positioning ----

TEST(text_flows_around_floats) {
  const Page p("#f{float:left;width:100px;height:30px}#g{float:right;width:50px;height:10px}#after{clear:both}",
               "<div id=f></div><div id=g></div><p><span id=t>text</span><br>more<br><span id=u>below</span></p>"
               "<div id=after>x</div>");
  EXPECT_RECT(p.at("f"), 0, 0, 100, 30);
  EXPECT_RECT(p.at("g"), 550, 0, 50, 10);
  EXPECT_EQ(p.at("t").x, 100.f);
  EXPECT_EQ(p.at("u").x, 0.f);
  EXPECT_RECT(p.at("after"), 0, 60, 600, 20);
}

TEST(text_directly_inside_floats_and_positioned_boxes) {
  const Page p("#f{float:left}#a{position:absolute;left:50px;top:100px}",
               "<div id=f>abc <b>d</b></div><div id=a>abc</div>");
  EXPECT(std::abs(p.at("f").w - Page::textWidth("abc d")) < 0.1f);
  EXPECT_EQ(p.at("f").h, 20.f);
  EXPECT_RECT(p.at("a"), 50, 100, Page::textWidth("abc"), 20);
}

TEST(floats_wrap_and_are_contained_by_roots) {
  const Page p(".f{float:left;width:250px;height:40px}#r{overflow:hidden}",
               "<div id=r><div class=f></div><div class=f></div><div class=f id=third></div></div>");
  EXPECT_RECT(p.at("third"), 0, 40, 250, 40);
  EXPECT_RECT(p.at("r"), 0, 0, 600, 80);
}

TEST(positioned_boxes) {
  const Page p("#c{position:relative;margin:50px;height:100px}#a{position:absolute;right:10px;top:5px;width:20px;height:20px}"
               "#fill{position:absolute;top:0;bottom:0;left:0;right:0}#rel{position:relative;left:7px;top:-3px}"
               "#fix{position:fixed;bottom:0;left:0;width:30px;height:30px}",
               "<div id=c><div id=a></div><div id=fill></div><div id=rel>x</div><div id=fix></div></div>");
  EXPECT_RECT(p.at("a"), 520, 55, 20, 20);
  EXPECT_RECT(p.at("fill"), 50, 50, 500, 100);
  EXPECT_RECT(p.at("rel"), 57, 47, 500, 20);
  EXPECT_RECT(p.at("fix"), 0, 370, 30, 30);
}

// ---- Page, hit testing and painting ----

TEST(page_size_covers_what_sticks_out) {
  EXPECT_EQ(Page("", "x").layout->height(), 400.f);
  EXPECT_EQ(Page("div{height:1000px}", "<div></div>").layout->height(), 1000.f);
  EXPECT_EQ(Page("#a{height:10px}#b{height:900px}", "<div id=a><div id=b></div></div>").layout->height(), 900.f);
  EXPECT_EQ(Page("#a{height:10px;overflow:hidden}#b{height:900px}", "<div id=a><div id=b></div></div>").layout->height(), 400.f);
}

TEST(hit_testing_follows_the_drawing_order) {
  const Page p("div{width:100px;height:100px}#low{position:absolute;left:0;top:0;z-index:1}"
               "#high{position:absolute;left:50px;top:0;z-index:2}#neg{position:absolute;left:0;top:50px;z-index:-1;width:300px}"
               "#hidden{position:absolute;left:0;top:0;z-index:9;visibility:hidden}",
               "<div id=high></div><div id=low></div><div id=block></div><div id=neg></div><div id=hidden></div>");
  EXPECT_EQ(p.hit(20, 20), "low");
  EXPECT_EQ(p.hit(70, 20), "high");
  EXPECT_EQ(p.hit(200, 120), "neg");
}

TEST(clipped_and_fixed_boxes_are_hit_where_they_show) {
  const Page p("#c{overflow:hidden;height:50px}#in{height:200px}#fix{position:fixed;top:0;right:0;width:50px;height:50px}#tall{height:2000px}",
               "<div id=c><div id=in></div></div><div id=tall></div><div id=fix></div>");
  EXPECT_EQ(p.hit(10, 40), "in");
  EXPECT_EQ(p.hit(10, 60), "tall");
  EXPECT_EQ(p.hit(580, 1010, 1000), "fix");
}

TEST(paints_what_is_in_view) {
  Page p("#a{height:1000px;background:#ff0000}#b{height:1000px;background:#00ff00}", "<div id=a></div><div id=b></div>");
  EXPECT(filled(p.paint(), 0xff0000).has_value());
  EXPECT(!filled(p.paint(), 0x00ff00).has_value());
  EXPECT(!filled(p.paint(1500), 0xff0000).has_value());
  EXPECT_RECT(filled(p.paint(700), 0x00ff00).value_or(Rect()), 0, 300, 600, 1000);
}

TEST(body_background_covers_the_canvas) {
  Page p("body{background:#0000ff;height:10px}", "");
  EXPECT_RECT(filled(p.paint(), 0x0000ff).value_or(Rect()), 0, 0, 600, 400);
}

TEST(list_markers_are_outside) {
  for (const auto& item : Page("ol{margin:0;padding:0 0 0 40px}", "<ol start=9><li>x</ol>").paint()) {
    if (const auto* g = std::get_if<gfx::DrawGlyphs>(&item)) {
      EXPECT(g->glyphs.size() == 1 || g->glyphs.back().x < 40);  // "9."
    }
  }
}

TEST(survives_deep_nesting_and_odd_sizes) {
  std::string deep;
  for (int i = 0; i < 5000; ++i) deep += i % 2 ? "<div>" : "<span>";
  Page p("", deep + "x");
  p.paint();
  Page huge("div{width:1e30px;height:1e30px;border:1e10px dashed red;margin:-1e20px}", "<div>x</div>", 0, 0);
  huge.paint();
}

// ---- Flexible boxes ----

TEST(flex_items_grow_and_shrink) {
  const Page p("#f{display:flex;width:400px}#a{flex:1}#b{flex:3}#c{width:80px}"
               "#g{display:flex;width:100px}#d{width:150px;min-width:0}#e{flex:0 0 40px}"
               "#h{display:flex;width:300px;gap:10px 30px}#h>*{flex:1 1 0;padding:0 5px}",
               "<div id=f><div id=a>x</div><div id=b></div><div id=c></div></div>"
               "<div id=g><div id=d>x</div><div id=e></div></div><div id=h><i id=i></i><i id=j></i></div>");
  EXPECT_RECT(p.at("a"), 0, 0, 80, 20);
  EXPECT_RECT(p.at("b"), 80, 0, 240, 20);  // as high as the line
  EXPECT_RECT(p.at("c"), 320, 0, 80, 20);
  EXPECT_RECT(p.at("d"), 0, 20, 60, 20);
  EXPECT_RECT(p.at("e"), 60, 20, 40, 20);
  EXPECT_RECT(p.at("i"), 0, 40, 135, 0);
  EXPECT_RECT(p.at("j"), 165, 40, 135, 0);
}

TEST(flex_items_do_not_get_smaller_than_their_contents) {
  const Page p("div{display:flex}#f{width:50px}#c{overflow:hidden}",
               "<div id=f><p id=a>unbreakable</p></div><div style=width:50px><p id=c>unbreakable</p></div>");
  EXPECT(std::abs(p.at("a").w - Page::textWidth("unbreakable")) < 0.1f);
  EXPECT(p.at("c").w == 50);
}

TEST(flex_alignment) {
  const Page p("#f{display:flex;width:300px;height:100px;align-items:center;justify-content:space-between}"
               "#f>*{width:40px;height:20px}#b{align-self:flex-end}#g{display:flex;width:200px}#d{margin-left:auto}"
               "#g>*{width:20px;height:10px}#h{display:flex;flex-direction:row-reverse;width:100px}#h>*{width:20px;height:5px}",
               "<div id=f><p id=a></p><p id=b></p><p id=c></p></div><div id=g><p></p><p id=d></p></div>"
               "<div id=h><p id=e></p><p id=i style=order:-1></p></div>");
  EXPECT_RECT(p.at("a"), 0, 40, 40, 20);
  EXPECT_RECT(p.at("b"), 130, 80, 40, 20);
  EXPECT_RECT(p.at("c"), 260, 40, 40, 20);
  EXPECT_RECT(p.at("d"), 180, 100, 20, 10);
  EXPECT_RECT(p.at("i"), 80, 110, 20, 5);
  EXPECT_RECT(p.at("e"), 60, 110, 20, 5);
}

TEST(flex_columns_fill_the_height) {
  const Page p("body{display:flex;flex-direction:column;min-height:100vh}#m{flex:1}#n{height:50%}#w{width:30px;align-self:center}",
               "<div id=a>x</div><div id=m><div id=n></div></div><div id=w>y</div>");
  EXPECT_RECT(p.at("a"), 0, 0, 600, 20);
  EXPECT_RECT(p.at("m"), 0, 20, 600, 360);
  EXPECT_RECT(p.at("n"), 0, 20, 600, 180);
  EXPECT_RECT(p.at("w"), 285, 380, 30, 20);
}

TEST(flex_lines_wrap) {
  const Page p("#f{display:flex;flex-wrap:wrap;width:100px;height:100px;gap:10px 0}#f>*{width:40px;height:20px}"
               "#s{height:auto!important}#r{display:flex;flex-wrap:wrap-reverse;width:50px;align-content:flex-start}#r>*{width:50px;height:10px}",
               "<div id=f><p id=a></p><p id=b></p><p id=c></p><p id=s></p></div><div id=r><p id=d></p><p id=e></p></div>");
  EXPECT_RECT(p.at("b"), 40, 0, 40, 20);
  EXPECT_RECT(p.at("c"), 0, 55, 40, 20);
  EXPECT_RECT(p.at("s"), 40, 55, 40, 45);
  EXPECT_RECT(p.at("d"), 0, 110, 50, 10);
  EXPECT_RECT(p.at("e"), 0, 100, 50, 10);
}

TEST(text_and_contents_become_flex_items) {
  const Page p("#f{display:flex;gap:10px}#c{display:contents}span{float:right}",
               "<div id=f>ab <span id=s>cd</span> <div id=c><b id=x style='width:9px'></b>\n<b id=y style='width:9px'></b></div></div>");
  const float a = Page::textWidth("ab"), s = Page::textWidth("cd");
  EXPECT_RECT(p.at("s"), a + 10, 0, s, 20);
  EXPECT_RECT(p.at("x"), a + s + 20, 0, 9, 20);
  EXPECT_RECT(p.at("y"), a + s + 39, 0, 9, 20);
}

TEST(positioned_children_of_flex_containers) {
  const Page p("#f{display:flex;position:relative;width:200px;height:100px;justify-content:center;align-items:center}"
               "#a{position:absolute;width:40px;height:20px}#b{position:absolute;right:0;width:10px;height:10px}",
               "<div id=f><div id=a></div><div id=b></div></div>");
  EXPECT_RECT(p.at("a"), 80, 40, 40, 20);
  EXPECT_RECT(p.at("b"), 190, 45, 10, 10);
}

TEST(images_as_flex_items) {
  const Page p("#f{display:flex;width:300px}#f img{align-self:flex-start;min-width:0}#g{display:flex;height:50px}img{max-width:100%}",
               "<div id=f><img id=a src=400x200.png><p id=t style='flex:0 0 100px'></p></div><div id=g><img id=b src=20x10.png></div>");
  EXPECT_RECT(p.at("a"), 0, 0, 200, 100);
  EXPECT_RECT(p.at("b"), 0, 100, 100, 50);
}

TEST(flex_baselines_match) {
  const Page p("#f{display:flex;align-items:baseline}#a{padding-top:13px}#i{display:inline-flex}",
               "<div id=f><p id=a>x</p><p id=b>x</p></div>y<div id=i><p id=c>x</p><p>y<br>z</p></div>");
  EXPECT(p.at("b").y == 13);
  EXPECT_RECT(p.at("c"), Page::textWidth("y"), 33, Page::textWidth("x"), 40);
}

TEST(grid_tracks_share_the_room) {
  const Page p("#f{display:grid;width:370px;grid-template-columns:50px 1fr 2fr;gap:10px}"
               "#g{display:grid;width:350px;grid-template-columns:repeat(auto-fill,minmax(100px,1fr));gap:10px}"
               "#h{display:grid;width:350px;grid-template-columns:repeat(auto-fit,minmax(100px,1fr));gap:10px}",
               "<div id=f><p id=a>x<p id=b><p id=c><p id=d>x</div><div id=g><p>x<p id=e></div><div id=h><p>x<p id=i></div>");
  EXPECT_RECT(p.at("a"), 0, 0, 50, 20);
  EXPECT_RECT(p.at("b"), 60, 0, 100, 20);
  EXPECT_RECT(p.at("c"), 170, 0, 200, 20);
  EXPECT_RECT(p.at("d"), 0, 30, 50, 20);
  EXPECT_RECT(p.at("e"), 120, 50, 110, 20);
  EXPECT_RECT(p.at("i"), 180, 70, 170, 20);
}

TEST(grid_areas_name_places) {
  const Page p("#f{display:grid;height:200px;grid-template:'h h' 30px 'n m' 1fr / 100px 1fr;position:relative}"
               "#a{grid-area:h}#b{grid-area:m}#c{grid-area:n}#d{position:absolute;grid-area:m;right:0;bottom:0;width:10px;height:10px}"
               "#e{grid-column:n-start / m-end;grid-row:-2}",
               "<div id=f><p id=b><p id=a><p id=c><p id=d><p id=e></div>");
  EXPECT_RECT(p.at("a"), 0, 0, 600, 30);
  EXPECT_RECT(p.at("b"), 100, 30, 500, 170);
  EXPECT_RECT(p.at("c"), 0, 30, 100, 170);
  EXPECT_RECT(p.at("d"), 590, 190, 10, 10);
  EXPECT_RECT(p.at("e"), 0, 30, 600, 170);
}

TEST(grid_items_find_a_place) {
  const std::string items = "<p id=a><p id=b style='grid-column:span 2'><p id=c></div>";
  const std::string css = "div{display:grid;grid-template-columns:repeat(2,50px);grid-auto-rows:10px}";
  const Page sparse(css, "<div>" + items);
  EXPECT_RECT(sparse.at("b"), 0, 10, 100, 10);
  EXPECT_RECT(sparse.at("c"), 0, 20, 50, 10);
  const Page dense(css, "<div style='grid-auto-flow:dense'>" + items);
  EXPECT_RECT(dense.at("c"), 50, 0, 50, 10);
  const Page columns(css, "<div style='grid:20px 30px / auto-flow 40px'>" + items);
  EXPECT_RECT(columns.at("b"), 0, 20, 80, 30);
  EXPECT_RECT(columns.at("c"), 40, 0, 40, 20);
  // Lines before the explicit grid.
  const Page before(css, "<div style='grid-auto-columns:7px'><p id=a style='grid-area:1/1'><p id=b style='grid-area:1/-5'></div>");
  EXPECT_RECT(before.at("b"), 0, 0, 7, 10);
  EXPECT_RECT(before.at("a"), 14, 0, 50, 10);
}

TEST(grid_tracks_fit_their_items) {
  const Page p("#f{display:inline-grid;grid-template-columns:auto minmax(20px,max-content) min-content}#s{grid-column:1 / 3}"
               "#g{display:grid;width:100px;grid-template-columns:1fr 1fr}",
               "<div id=f><p id=a>one<p id=b>two two<p id=c>a longest b<p id=s>x</div><div id=g><p id=d>unbreakable<p id=e></div>");
  const float one = Page::textWidth("one"), two = Page::textWidth("two two"), longest = Page::textWidth("longest");
  EXPECT_RECT(p.at("b"), one, 0, two, 60);
  EXPECT_RECT(p.at("c"), one + two, 0, longest, 60);
  EXPECT_RECT(p.at("s"), 0, 60, one + two, 20);
  EXPECT(p.at("d").w >= Page::textWidth("unbreakable") - 0.1f);
}

TEST(grid_alignment) {
  const Page p("#f{display:grid;width:300px;height:100px;grid-template:20px 20px / 50px 50px;place-content:center space-between}"
               "#f>*{width:10px;height:10px}#b{place-self:end center}#c{margin:auto}"
               "#g{display:grid;grid-template-columns:auto auto;align-items:baseline}#d{padding-top:13px}",
               "<div id=f><p id=a><p id=b><p id=c></div><div id=g><p id=d>x<p id=e>x</div>");
  EXPECT_RECT(p.at("a"), 0, 30, 10, 10);
  EXPECT_RECT(p.at("b"), 270, 40, 10, 10);
  EXPECT_RECT(p.at("c"), 20, 55, 10, 10);
  EXPECT(p.at("e").y == 113);
}

TEST(huge_grids_do_not_explode) {
  const Page p("div{display:grid;grid-template-columns:repeat(100000,1px)}",
               "<div><p id=a style='grid-area:1/1/99999999/99999999'><p style='grid-row:span 99999999'><p style='grid-area:-99999999/9'></div>");
  EXPECT(p.at("a").w > 100);
}

TEST(nested_flex_containers_are_fast) {
  // Without keeping what was measured, every level would double the work.
  std::string body;
  for (int i = 0; i < 60; ++i) body += i % 2 ? "<div class=r>" : "<div class=c>";
  const Page p(".r{display:flex}.c{display:flex;flex-direction:column}#x{width:10px;height:10px}", body + "<p id=x></p>");
  EXPECT_RECT(p.at("x"), 0, 0, 10, 10);
}

TEST(sizes_from_contents_and_proportions) {
  const Page p("#a{width:max-content}#b{width:min-content}#c{width:fit-content;max-width:100px}#d{aspect-ratio:2/1;width:100px}"
               "#e{height:30px;aspect-ratio:3}#f{min-width:max-content;width:1px}#g{aspect-ratio:10/1;width:20px}"
               "#h{align-content:center;height:60px}",
               "<p id=a>ab cd</p><p id=b>ab cd</p><p id=c>ab</p><p id=d></p><p id=e></p><p id=f>ab cd</p><p id=g>x</p><p id=h><b id=i>x</b></p>");
  EXPECT(std::abs(p.at("a").w - Page::textWidth("ab cd")) < 0.1f);
  EXPECT(p.at("b").w < Page::textWidth("ab cd") && p.at("b").h == 40);
  EXPECT(std::abs(p.at("c").w - Page::textWidth("ab")) < 0.1f);
  EXPECT(p.at("d").h == 50);
  EXPECT(p.at("e").w == 90);
  EXPECT(std::abs(p.at("f").w - Page::textWidth("ab cd")) < 0.1f);
  EXPECT(p.at("g").h == 20);  // rather than cut off the text
  EXPECT(p.at("i").y > p.at("h").y + 19);
}

// ---- Form controls ----

// The place of the cursor leads back to the same offset, for all of them.
void expectCaretsToMatch(Page& p, std::string_view id, int line) {
  const dom::Element& e = p.element(id);
  const std::string text = dom::textOf(e);
  for (size_t i = 0; i <= text.size(); ++i) {
    if (i < text.size() && (static_cast<uint8_t>(text[i]) & 0xC0) == 0x80) continue;
    const auto caret = p.layout->caretRect(e, i);
    const auto back = caret ? p.layout->textOffsetAt(e, caret->x, caret->y + caret->h / 2) : std::nullopt;
    if (back != i) test::fail(__FILE__, line) << "offset " << i << " leads to " << (back ? std::to_string(*back) : "nothing") << '\n';
  }
}

TEST(carets_and_offsets_match) {
  Page p("textarea{width:300px;height:100px}",
         "<input id=a value='h\xC3\xA9llo w\xC3\xB6rld'><input id=b type=password value='p\xC3\xA4ss'><input id=c>"
         "<textarea id=d>\none\n\ntwo\n</textarea>");
  for (const char* id : {"a", "b", "c", "d"}) expectCaretsToMatch(p, id, __LINE__);
}

TEST(carets_move_down_with_the_lines) {
  Page p("textarea{width:300px;height:100px}", "<textarea id=d>\none\n\ntwo</textarea>");
  const auto y = [&](size_t at) { return p.layout->caretRect(p.element("d"), at)->y; };
  EXPECT(y(3) < y(4));
  EXPECT(y(4) < y(5));
  EXPECT_EQ(y(5), y(8));
  EXPECT_EQ(*p.layout->textOffsetAt(p.element("d"), 0, 1000), size_t{5});
}

TEST(controls_scroll_to_the_end_of_their_text) {
  Page p("input{width:60px}", "<input id=a value='a text that is much longer than its control'>");
  const dom::Element& e = p.element("a");
  const Rect area = *p.layout->controlArea(e);
  const size_t end = dom::textOf(e).size();
  EXPECT(p.layout->caretRect(e, end)->x > area.right());
  const auto [x, y] = p.layout->scrollControl(e, 10000, 10000);
  EXPECT(x > 0);
  EXPECT_EQ(y, 0.f);
  const Rect caret = *p.layout->caretRect(e, end);
  EXPECT(caret.x >= area.x && caret.right() <= area.right() + 0.1f);
  EXPECT_EQ(p.layout->scrollControl(e, -5, 0).first, 0.f);
}

TEST(option_lists_are_on_top) {
  Page p("p{height:300px}", "<select id=s><option id=o1>one<option id=o2>two<option id=o3>three</select><p id=p>");
  EXPECT(!p.layout->overlayRect());
  p.layOutAgain({.list = &p.element("s"), .highlighted = 1});
  const Rect list = p.layout->overlayRect().value_or(Rect());
  EXPECT(list.y >= p.at("s").bottom() - 1);
  EXPECT(list.w >= p.at("s").w - 0.1f);
  EXPECT_EQ(p.hit(list.x + 5, list.y + list.h / 2), "o2");
  EXPECT_EQ(p.hit(list.right() + 5, list.y + list.h / 2), "p");
  EXPECT_EQ(p.layout->maxListScroll(), 0.f);
}

TEST(long_option_lists_scroll_within_the_window) {
  std::string options;
  for (int i = 0; i < 100; ++i) options += "<option>" + std::to_string(i);
  Page p("", "<select id=s>" + options + "</select>");
  p.layOutAgain({.list = &p.element("s"), .highlighted = 0});
  EXPECT(p.layout->overlayRect()->h <= 400);
  EXPECT(p.layout->maxListScroll() > 0);
}

TEST(appearance_none_removes_the_mark) {
  Page p("#b{appearance:none}", "<input type=checkbox id=a checked><input type=checkbox id=b checked>");
  const size_t both = p.paint().size();
  p.element("a").setAttribute(Atom("style"), "display:none");
  p.layOutAgain();
  EXPECT(p.paint().size() < both);
}

// ---- Tables ----

TEST(cells_fill_a_table_of_a_given_width) {
  Page p("table{border-collapse:collapse}td{padding:0}",
         "<table id=t style='width:400px'><tr><td id=a>x</td><td id=b style='width:50px;min-width:150px'>y</td></table>");
  EXPECT_EQ(p.at("t").w, 400.f);
  EXPECT_EQ(p.at("a").w, 250.f);
  EXPECT_EQ(p.at("b").w, 150.f);
}

constexpr const char* kPlainTables = "table{border-spacing:0}td,th{padding:0;vertical-align:top}";

TEST(columns_share_what_is_left) {
  Page p(kPlainTables,
         "<table style='width:400px'><tr><td id=a style='width:25%'><td id=b style='width:50px'><td id=c>x<td id=d>x</table>");
  EXPECT_EQ(p.at("a").w, 100.f);
  EXPECT_EQ(p.at("b").w, 50.f);
  EXPECT_EQ(p.at("c").w, 125.f);
  EXPECT_EQ(p.at("d").x, 275.f);
}

TEST(tables_are_as_wide_as_their_contents) {
  Page p(std::string(kPlainTables) + "table{border-spacing:10px}div{width:30px;height:10px}",
         "<table id=t><tr><td><div></div><td id=b><div></div></table>"
         "<div id=n style='width:20px'><table id=u><tr><td><div style='width:200px'></div></table></div>");
  EXPECT_EQ(p.at("t").w, 90.f);
  EXPECT_EQ(p.at("t").h, 30.f);
  EXPECT_EQ(p.at("b").x, 50.f);
  EXPECT_EQ(p.at("u").w, 220.f);  // never smaller than that
}

TEST(cells_span_rows_and_columns) {
  Page p(kPlainTables,
         "<table><tr><td id=a rowspan=2 style='width:20px;height:100px'><td id=b colspan=2 style='width:90px;height:20px'>"
         "<tr><td id=c style='width:30px'><td id=d></table>");
  EXPECT_EQ(p.at("a").h, 100.f);
  EXPECT_EQ(p.at("b").w, 90.f);
  EXPECT_EQ(p.at("b").h, 20.f);
  EXPECT_EQ(p.at("c").w, 30.f);
  EXPECT_EQ(p.at("d").x, 50.f);
  EXPECT_EQ(p.at("d").w, 60.f);
  EXPECT_EQ(p.at("d").h, 80.f);
}

TEST(huge_spans_take_no_room) {
  Page p(std::string(kPlainTables) + "table{border-spacing:2px}",
         "<table id=t><tr><td colspan=1000 rowspan=0 style='width:50px;height:50px'></table>");
  EXPECT_EQ(p.at("t").w, 54.f);
  EXPECT_EQ(p.at("t").h, 54.f);
}

TEST(fixed_tables_only_look_at_the_first_row) {
  Page p(std::string(kPlainTables) + "table{table-layout:fixed;width:300px}",
         "<table id=t><tr><td id=a style='width:60px'><td id=b><tr><td><div style='width:500px'></div><td></table>");
  EXPECT_EQ(p.at("t").w, 300.f);
  EXPECT_EQ(p.at("a").w, 60.f);
  EXPECT_EQ(p.at("b").w, 240.f);
}

TEST(rows_share_the_height_of_the_table) {
  Page p(kPlainTables,
         "<table id=t style='height:200px'><tr id=a style='height:50px'><td><tr id=b><td>x<tr id=c><td>x</table>");
  EXPECT_EQ(p.at("t").h, 200.f);
  EXPECT_EQ(p.at("a").h, 50.f);
  EXPECT_EQ(p.at("b").h, 75.f);
  EXPECT_EQ(p.at("c").y, 125.f);
}

TEST(cells_align_their_contents) {
  Page p(kPlainTables,
         "<table><tr><td style='height:100px'><td style='vertical-align:middle'><p id=m>x</p>"
         "<td style='vertical-align:bottom'><p id=b>x</p><td style='vertical-align:baseline;padding-top:7px'><p id=c>x</p>"
         "<td style='vertical-align:baseline'><p id=d>x</p></table>");
  EXPECT_EQ(p.at("m").y, 40.f);
  EXPECT_EQ(p.at("b").y, 80.f);
  EXPECT_EQ(p.at("c").y, 7.f);
  EXPECT_EQ(p.at("d").y, 7.f);
}

TEST(percentages_fill_a_cell) {
  Page p(kPlainTables, "<table><tr><td style='height:100px'><td><div id=a style='height:100%'>x</div></table>");
  EXPECT_EQ(p.at("a").h, 100.f);
}

TEST(captions_are_around_the_table) {
  Page p(std::string(kPlainTables) + "caption{height:30px}",
         "<table id=t><caption id=a></caption><caption id=b style='caption-side:bottom'></caption>"
         "<tr><td id=c style='width:80px;height:50px'></table><p id=p>x");
  EXPECT_EQ(p.at("a").y, 0.f);
  EXPECT_EQ(p.at("a").w, 80.f);
  EXPECT_EQ(p.at("c").y, 30.f);
  EXPECT_EQ(p.at("b").y, 80.f);
  EXPECT_EQ(p.at("p").y, 110.f);
}

TEST(headers_and_footers_go_to_their_places) {
  Page p(std::string(kPlainTables) + "td{height:20px}",
         "<table><tfoot><tr id=f><td>x</tfoot><tbody><tr id=b><td>x</tbody><thead><tr id=h><td>x</thead></table>");
  EXPECT_EQ(p.at("h").y, 0.f);
  EXPECT_EQ(p.at("b").y, 20.f);
  EXPECT_EQ(p.at("f").y, 40.f);
}

TEST(cells_share_their_borders) {
  Page p(std::string(kPlainTables) + "table{border-collapse:collapse}td{border:4px solid red;width:50px;height:20px}",
         "<table id=t><tr><td id=a><td id=b style='border-left:10px solid blue'><tr><td><td id=d></table>");
  // Every cell has half of the borders around it, and the table the other half of the outer ones.
  EXPECT_EQ(p.at("t").w, 50 * 2 + 4 + 10 + 4.f);
  EXPECT_EQ(p.at("a").h, 24.f);
  EXPECT_EQ(p.at("b").x, p.at("a").right());
  EXPECT_EQ(p.at("d").y, 24.f + 2);
}

TEST(parts_of_tables_get_the_rest_of_one) {
  Page p(".r{display:table-row}.c{display:table-cell;width:40px}",
         "<div class=c id=a>x</div><div class=c id=b>x</div><p id=p>x</p>"
         "<div style='display:table'><div class=r><div id=c>x</div></div> <div id=d class=c>x</div></div>");
  EXPECT_EQ(p.at("b").x, 40.f);
  EXPECT_EQ(p.at("b").y, 0.f);
  EXPECT_EQ(p.at("p").y, 20.f);
  EXPECT_EQ(p.at("c").y, 40.f);
  EXPECT_EQ(p.at("d").y, 60.f);
}

TEST(tables_from_right_to_left) {
  Page p(kPlainTables, "<table dir=rtl style='width:100px;margin:0'><tr><td id=a style='width:30px'><td id=b>x</table>");
  EXPECT_EQ(p.at("a").w, 30.f);
  EXPECT_EQ(p.at("a").x, p.at("b").right());
}

TEST(collapsed_rows_and_columns_leave_no_room) {
  Page p(std::string(kPlainTables) + "td{width:50px;height:20px}",
         "<table id=t><col><col style='visibility:collapse'><col><tr><td><td><td id=c><tr style='visibility:collapse'>"
         "<td><td><td><tr><td id=d><td><td></table>");
  EXPECT_EQ(p.at("t").w, 100.f);
  EXPECT_EQ(p.at("t").h, 40.f);
  EXPECT_EQ(p.at("c").x, 50.f);
  EXPECT_EQ(p.at("d").y, 20.f);
}

TEST(nested_tables_do_not_explode) {
  std::string html;
  for (int i = 0; i < 40; ++i) html += "<table style='width:100%'><tr><td>";
  Page p("", html + "<p id=a>x");
  EXPECT(p.at("a").w > 0);
}
