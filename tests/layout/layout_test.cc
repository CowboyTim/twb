// Lays out real HTML and CSS and checks where things end up.

#include "layout/layout.h"

#include <cmath>
#include <sstream>

#include "dom/forms.h"
#include "html/parser.h"
#include "layout/svg.h"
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
  layout::ImageInfo pictureFor(const std::shared_ptr<const layout::SvgPicture>& picture, const Rect&, int, int) override {
    pictures.push_back(picture);
    return {2, 1, 1, false};
  }
  std::vector<std::shared_ptr<const layout::SvgPicture>> pictures;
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

  css::ComputedStyle styleFor(const dom::Element& e, const css::ComputedStyle* around) const { return styles_.styleFor(e, around); }
  css::StyleEngine& styles() { return styles_; }
  Fonts& fonts() { return fonts_; }
  Images& images() { return images_; }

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

// ---- Transforms ----

TEST(transforms_move_what_is_seen) {
  Page p("div{width:100px;height:50px}",
         "<div id=a style='transform:translate(50%,10px) scale(2)'><p id=b>x</p></div>"
         "<div id=c style='transform:rotate(90deg);transform-origin:0 0'></div><p id=p>x");
  EXPECT_RECT(p.at("a"), 0, -15, 200, 100);
  EXPECT_RECT(p.at("b"), 0, -15, 200, 40);
  EXPECT_RECT(p.at("c"), -50, 50, 50, 100);
  EXPECT_EQ(p.at("p").y, 100.f);  // nothing else moves
  EXPECT_EQ(p.hit(190, 10), "b");
  EXPECT_EQ(p.hit(190, 80), "a");
  // The separate properties come first.
  Page q("div{width:100px;height:50px}", "<div id=a style='translate:100px;scale:2 1;transform:translateX(10px)'>");
  EXPECT_RECT(q.at("a"), 70, 0, 200, 50);
}

TEST(transforms_in_space) {
  Page p("div{width:100px;height:100px}#b{transform:translateZ(100px)}",
         "<div style='perspective:200px'><div id=b></div></div>"
         "<div style='transform-style:preserve-3d;transform:rotateY(180deg)'><div id=c style='backface-visibility:hidden'></div></div>"
         "<div style='transform-style:preserve-3d;position:relative'>"
         "<div id=d style='position:absolute;transform:translateZ(5px)'></div><div id=e style='position:absolute;transform:translateZ(1px)'></div></div>");
  EXPECT_RECT(p.at("b"), -50, -50, 200, 200);
  EXPECT(p.hit(50, 170) != "c");
  EXPECT_EQ(p.hit(50, 250), "d");  // it is nearer
}

TEST(transforms_hold_fixed_boxes) {
  Page p("div{width:100px;height:50px}", "<div style='margin-left:30px;transform:translateX(10px)'><div id=a style='position:fixed;top:5px;left:0'></div></div>");
  EXPECT_RECT(p.at("a"), 40, 5, 100, 50);
  EXPECT_RECT(p.layout->find(p.element("a"))->area, 30, 5, 100, 50);
}

TEST(transforms_count_for_scrolling) {
  Page p("div{width:100px;height:50px}", "<div style='transform:translate(700px,900px)'></div><div style='transform:translateX(-300px)'></div>");
  EXPECT_EQ(p.layout->width(), 800.f);
  EXPECT_EQ(p.layout->height(), 950.f);
}

// ---- What belongs together ----

TEST(opacity_reaches_boxes_that_are_placed_elsewhere) {
  Page p("#a{opacity:0}#b{position:fixed;inset:0;background:#f00}#c{position:absolute;background:#0f0;width:9px;height:9px}",
         "<div id=a><div id=b></div><div id=c></div></div>");
  EXPECT(!filled(p.paint(), 0xff0000));
  EXPECT(!filled(p.paint(), 0x00ff00));
  Page q("#a{z-index:1;position:relative}#b{position:fixed;inset:0;z-index:-1}#c{position:fixed;inset:0;z-index:0}", "<div id=a><p id=b></p></div><p id=c>");
  EXPECT_EQ(q.hit(50, 50), "b");  // its context is on top
}

TEST(groups_are_only_made_when_things_overlap) {
  const auto groups = [](std::string_view body) {
    int n = 0;
    for (const auto& item : Page("div,p{width:50px;height:50px}", body).paint()) n += std::holds_alternative<gfx::PushLayer>(item);
    return n;
  };
  EXPECT_EQ(groups("<div style='opacity:.5;background:red'>"), 0);
  EXPECT_EQ(groups("<div style='opacity:.5'>text"), 0);
  EXPECT_EQ(groups("<div style='opacity:.5;background:red'>text"), 1);
  EXPECT_EQ(groups("<div style='filter:blur(2px)'>text"), 1);
  EXPECT_EQ(groups("<div style='isolation:isolate'><p style='mix-blend-mode:multiply;background:red'>"), 2);
}

// ---- Shapes ----

TEST(round_corners_are_no_target) {
  Page p("div{width:100px;height:100px;border-radius:50%}p{height:100px}", "<div id=a style='overflow:hidden'><p id=b></p></div><div id=c style='border-radius:0;clip-path:circle(20px)'></div>");
  EXPECT_EQ(p.hit(50, 50), "b");
  EXPECT_EQ(p.hit(5, 5), "");
  EXPECT_EQ(p.hit(50, 150), "c");
  EXPECT_EQ(p.hit(5, 150), "");
  Page q("", "<div id=a><p id=b style='pointer-events:none'>x");
  EXPECT_EQ(q.hit(3, 10), "a");
}

TEST(backgrounds_are_placed_and_repeated) {
  const auto image = [](std::string_view style) {
    Page p("#a{width:100px;height:60px;background-image:url(20x10.png);" + std::string(style) + "}", "<div id=a>");
    for (const auto& item : p.paint()) {
      if (const auto* d = std::get_if<gfx::DrawImage>(&item)) return *d;
    }
    return gfx::DrawImage{};
  };
  auto d = image("");
  EXPECT_RECT(d.rect, 0, 0, 100, 60);
  EXPECT_RECT(d.tile, 0, 0, 20, 10);
  EXPECT_RECT(image("background-repeat:no-repeat;background-position:right 10px bottom").rect, 70, 50, 20, 10);
  EXPECT_RECT(image("background-repeat:repeat-x;background-position:center").rect, 0, 25, 100, 10);
  EXPECT_RECT(image("background-repeat:no-repeat;background-size:50% auto").rect, 0, 0, 50, 25);
  d = image("background-size:cover;background-position:center");
  EXPECT_RECT(d.rect, 0, 0, 100, 60);
  EXPECT_RECT(d.part, 10 / 120.f, 0, 100 / 120.f, 1);
  EXPECT_RECT(image("padding:5px;border:1px solid;background-repeat:no-repeat;background-origin:content-box").rect, 6, 6, 20, 10);
}

TEST(pictures_fit_in_their_box) {
  const auto image = [](std::string_view style) {
    Page p("img{width:100px;height:100px;display:block;" + std::string(style) + "}", "<img src=40x20.png>");
    for (const auto& item : p.paint()) {
      if (const auto* d = std::get_if<gfx::DrawImage>(&item)) return *d;
    }
    return gfx::DrawImage{};
  };
  EXPECT_RECT(image("").rect, 0, 0, 100, 100);
  EXPECT_RECT(image("object-fit:contain").rect, 0, 25, 100, 50);
  EXPECT_RECT(image("object-fit:cover").part, 0.25f, 0, 0.5f, 1);
  EXPECT_RECT(image("object-fit:none;object-position:0 100%").rect, 0, 80, 40, 20);
  EXPECT_RECT(image("object-fit:scale-down").rect, 30, 40, 40, 20);
}

TEST(long_lines_end_with_dots) {
  const auto last = [](std::string_view style, std::string_view body) {
    Page p("#a{width:100px;overflow:hidden;" + std::string(style) + "}", "<div id=a>" + std::string(body) + "</div>");
    const layout::Box* b = p.layout->find(p.element("a"))->box;
    while (b->lines.empty() && !b->blocks.empty()) b = b->blocks[0];
    return std::pair(b->lines.size(), b->lines.back().fragments.back().rect.right());
  };
  const float dots = Page::textWidth("\u2026");
  auto [lines, right] = last("white-space:nowrap;text-overflow:ellipsis", "This is far too long for it");
  EXPECT(lines == 1 && right <= 100 && right > 100 - 2 * dots);
  EXPECT(last("white-space:nowrap", "This is far too long for it").second > 100);
  std::tie(lines, right) = last("white-space:nowrap;text-overflow:ellipsis", "short");
  EXPECT(std::abs(right - Page::textWidth("short")) < 0.1f);
  std::tie(lines, right) = last("display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:2", "Text that needs quite a few lines, more than two of them");
  EXPECT(lines == 2 && right <= 100);
  Page p("#a{width:100px;overflow:hidden;display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:2}", "<div id=a>Text that needs quite a few lines, more than two of them</div>");
  EXPECT_EQ(p.at("a").h, 40.f);
}

// ---- Without a new layout ----

namespace {

// All that a layout says about its boxes, apart from their styles.
std::string describe(const layout::Box& b) {
  std::ostringstream out;
  for (const Rect& r : {Rect{b.x, b.y, b.width, b.height}, b.overflow, b.ink}) out << r.x << ',' << r.y << ',' << r.w << ',' << r.h << ' ';
  out << b.isLayer << b.isContext << b.holdsFixed << '(';
  for (const auto& child : b.children) out << describe(*child);
  out << ')';
  return out.str();
}

}  // namespace

TEST(restyling_is_the_same_as_a_new_layout) {
  const std::string css =
      "#a{width:100px;height:50px;transform:rotate(10deg)}#b{opacity:.5;overflow:hidden;height:30px}#f{position:fixed;transform:scale(2)}"
      "#p{position:relative;transform:translate(1px)}#q{position:absolute;left:20px;top:5px;width:10px;height:10px;box-shadow:red 1px 1px}"
      "#g::before{content:'x';display:block;transform:scale(1.5)}#i{position:relative;top:7px;background:red}";
  const std::string body =
      "<div id=p><div id=a>some <span id=i>text</span><div id=q></div></div></div><div id=b><div id=c style='transform:scale(1.1)'>x<div id=f>y</div></div></div><div id=g>z</div>";
  struct Case {
    const char *id, *style;
    std::vector<css::Prop> props;
    std::optional<css::PseudoElement> pseudo = {};
    bool isPossible = true;
  };
  const Case cases[] = {
      {"a", "transform:translate(900px,40px) rotate(45deg)", {css::Prop::Transform}},
      {"q", "transform:none;box-shadow:0 0 50px blue", {css::Prop::BoxShadow}},
      {"p", "transform:scale(3);opacity:.3", {css::Prop::Transform, css::Prop::Opacity}},
      {"b", "opacity:.7;background:lime", {css::Prop::Opacity, css::Prop::BackgroundColor}},
      {"c", "transform:translate(5px,900px)", {css::Prop::Transform}},
      {"f", "transform:scale(4)", {css::Prop::Transform}},
      {"i", "background-color:blue;box-shadow:0 0 9px red", {css::Prop::BackgroundColor, css::Prop::BoxShadow}},
      {"b", "opacity:1", {css::Prop::Opacity}, {}, false},      // no context of its own any more
      {"a", "transform:none", {css::Prop::Transform}, {}, false},
      {"a", "width:9px", {css::Prop::Width}, {}, false},
  };
  for (const Case& c : cases) {
    Page p(css, body);
    const std::string before = describe(*p.layout->root());
    dom::Element& e = p.element(c.id);
    e.setAttribute(Atom("style"), std::string(e.attribute("style") ? *e.attribute("style") + ";" : "") + c.style);
    const layout::Layout::Restyle change{&e, c.pseudo, c.props};
    const bool isDone = p.layout->restyle({&change, 1}, [&](const auto& r, const css::ComputedStyle* around) { return std::optional(p.styleFor(*r.element, around)); }, p.styles(), p.fonts(), p.images());
    EXPECT_EQ(isDone, c.isPossible);
    const std::string now = describe(*p.layout->root());
    if (!isDone) EXPECT_EQ(now, before);
    const size_t painted = p.paint().size();
    const float width = p.layout->width(), height = p.layout->height();
    p.layOutAgain();
    if (!isDone) continue;
    EXPECT_EQ(now, describe(*p.layout->root()));
    EXPECT_EQ(painted, p.paint().size());
    EXPECT_EQ(width, p.layout->width());
    EXPECT_EQ(height, p.layout->height());
  }
}

// ---- Scrolling ----

TEST(contents_scroll_within_their_element) {
  Page p("#s{width:100px;height:50px;overflow:auto;border:5px solid;padding-bottom:7px}#a{height:80px}#b{height:40px;width:300px}"
         "#o{position:absolute;width:10px;height:10px;top:300px;left:0}#h{overflow:hidden;height:10px}#v{overflow:clip;height:10px}",
         "<div id=s><div id=a></div><div id=b></div><i id=o></i></div><div id=h>a<br>b</div><div id=v>a<br>b</div>");
  auto& l = *p.layout;
  const auto s = l.scrollOf(p.element("s"));
  EXPECT(s.has_value());
  EXPECT_EQ(s->maxX, 200);
  EXPECT_EQ(s->maxY, 80 + 40 + 7 - 57);
  EXPECT(s->isForUsersY);
  EXPECT(l.scrollTo(p.element("s"), 30, 60));
  EXPECT_RECT(p.at("b"), -25, 25, 300, 40);
  EXPECT_RECT(p.at("o"), 0, 300, 10, 10);  // is not placed by the scroller
  EXPECT_EQ(p.hit(50, 30), "b");
  EXPECT(l.scrollTo(p.element("s"), 0, 9999));
  EXPECT_EQ(l.scrollOf(p.element("s"))->y, 70);
  EXPECT(!l.scrollTo(p.element("s"), -5, 9999));
  EXPECT(!l.scrollOf(p.element("h"))->isForUsersY);
  EXPECT(!l.scrollOf(p.element("v")));
  EXPECT_EQ(l.scrollersAround(p.element("b")).size(), 1u);
  EXPECT_EQ(l.scrollersAround(p.element("o")).size(), 0u);
  EXPECT(l.thumbAt(100, 50, 0, 0).has_value());
  EXPECT(!l.thumbAt(50, 20, 0, 0).has_value());
}

TEST(contents_scroll_to_the_left_if_text_does) {
  Page p("#s{width:100px;height:50px;overflow:auto;direction:rtl}#a{width:300px;height:10px}", "<div id=s><div id=a></div></div>");
  const auto s = p.layout->scrollOf(p.element("s"));
  EXPECT_EQ(s->minX, -200);
  EXPECT_EQ(s->maxX, 0);
  EXPECT_RECT(p.at("a"), -200, 0, 300, 10);
}

TEST(sticky_boxes_stay_in_view_and_in_their_container) {
  Page p("#c{margin-top:100px;height:300px}#a{position:sticky;top:10px;height:20px}#e{height:900px}"
         "#s{height:100px;overflow:auto}#t{height:200px}#b{position:sticky;bottom:0;height:20px}",
         "<div id=c><div id=a></div></div><div id=s><div id=t></div><div id=b></div></div><div id=e></div>");
  auto& l = *p.layout;
  l.scrollPage(0, 0);
  EXPECT_RECT(p.at("a"), 0, 100, 600, 20);
  EXPECT_RECT(p.at("b"), 0, 480, 600, 20);
  l.scrollPage(0, 200);
  EXPECT_RECT(p.at("a"), 0, 210, 600, 20);
  EXPECT_EQ(p.hit(5, 215), "a");
  l.scrollPage(0, 390);
  EXPECT_RECT(p.at("a"), 0, 380, 600, 20);
  l.scrollPage(0, 0);
  EXPECT_RECT(p.at("a"), 0, 100, 600, 20);
  l.scrollTo(p.element("s"), 0, 999);
  EXPECT_EQ(l.scrollOf(p.element("s"))->y, 120);
  EXPECT_RECT(p.at("b"), 0, 480, 600, 20);
}

TEST(overflow_of_the_body_is_for_the_page) {
  EXPECT(!Page("body{overflow:hidden}", "x").layout->pageScrolls().second);
  EXPECT(Page("body{overflow-x:hidden}", "x").layout->pageScrolls().second);
  const Page both("html{overflow:auto}body{overflow:auto;height:50px}#a{height:90px}", "<div id=a></div>");
  EXPECT_EQ(both.layout->height(), 400);  // <body> scrolls by itself
}

// ---- SVG ----

namespace {

// The first picture in a page, drawn at its own size.
gfx::Bitmap drawn(Page& p) {
  p.paint();
  const auto& pictures = p.images().pictures;
  if (pictures.empty()) return {1, 1};
  const auto& s = *pictures[0];
  return layout::paintSvg(s, {0, 0, s.width, s.height}, static_cast<int>(s.width), static_cast<int>(s.height));
}
uint32_t pixel(const gfx::Bitmap& b, int x, int y) {
  if (x >= b.width() || y >= b.height()) return 0;
  const gfx::Pixel p = b.row(y)[x];
  return static_cast<uint32_t>(p.a << 24 | p.r << 16 | p.g << 8 | p.b);
}

}  // namespace

TEST(svg_sizes) {
  const Page p("svg{display:block}#e{height:30px}#f{width:50%}",
               "<svg id=a width=100 height=50></svg><svg id=b viewBox='0 0 4 2'></svg><svg id=c width=80 viewBox='0 0 4 2'></svg>"
               "<svg id=d></svg><svg id=e viewBox='0 0 4 2'></svg><svg id=f height=10></svg>");
  EXPECT_RECT(p.at("a"), 0, 0, 100, 50);
  EXPECT_RECT(p.at("b"), 0, 50, 600, 300);
  EXPECT_RECT(p.at("c"), 0, 350, 80, 40);
  EXPECT_RECT(p.at("d"), 0, 390, 300, 150);
  EXPECT_RECT(p.at("e"), 0, 540, 60, 30);
  EXPECT_RECT(p.at("f"), 0, 570, 300, 10);
}

TEST(svg_shapes_can_be_found) {
  Page p("svg{display:block;margin:10px}#c{pointer-events:none}",
         "<svg id=s width=200 height=100 viewBox='0 0 100 50'><rect id=a x=10 y=10 width=20 height=10 />"
         "<g id=g transform='translate(40 0)'><circle id=b cx=10 cy=10 r=5 /></g><rect id=c x=70 width=9 height=9 />"
         "<path id=d d='M70 30h20' fill=none stroke=red stroke-width=4 /></svg>");
  EXPECT_RECT(p.at("a"), 30, 30, 40, 20);
  EXPECT_RECT(p.at("b"), 100, 20, 20, 20);
  EXPECT_RECT(p.at("g"), 100, 20, 20, 20);
  EXPECT_EQ(p.hit(35, 35), "a");
  EXPECT_EQ(p.hit(110, 30), "b");
  EXPECT_EQ(p.hit(101, 21), "s");  // the corner of the circle's box
  EXPECT_EQ(p.hit(155, 15), "s");
  EXPECT_EQ(p.hit(170, 72), "d");
}

TEST(svg_is_drawn) {
  Page p("svg{display:block}.x{fill:#00f}",
         "<svg width=100 height=100><defs><linearGradient id=g><stop stop-color='#f00'/><stop offset=.5 stop-color='#f00'/>"
         "<stop offset=.5 stop-color='#0f0'/></linearGradient><clipPath id=k><rect width=5 height=99 /></clipPath></defs>"
         "<rect width=20 height=20 fill='url(#g)'/><rect class=x fill=red x=20 width=20 height=20 />"
         "<g clip-path='url(#k)'><rect y=20 width=20 height=20 /></g><use href='#u' x=50 fill='#ff0'/>"
         "<g display=none><rect y=50 width=99 height=9 /></g><symbol><rect id=u y=60 width=10 height=10 /></symbol></svg>");
  const gfx::Bitmap b = drawn(p);
  EXPECT_EQ(b.width(), 100);
  EXPECT_EQ(pixel(b, 5, 5), 0xffff0000u);
  EXPECT_EQ(pixel(b, 15, 5), 0xff00ff00u);
  EXPECT_EQ(pixel(b, 25, 5), 0xff0000ffu);
  EXPECT_EQ(pixel(b, 2, 25), 0xff000000u);
  EXPECT_EQ(pixel(b, 10, 25), 0u);
  EXPECT_EQ(pixel(b, 55, 65), 0xffffff00u);
  EXPECT_EQ(pixel(b, 5, 55), 0u);
}

TEST(boxes_clipped_to_shapes) {
  // What is left of a box, as a picture of it.
  const std::string sheet = "div{width:100px;height:100px;background:red}#t{clip-path:polygon(0 0,100% 0,0 100%)}#p{clip-path:path(evenodd,'M0 0H60V60H0zM20 20H40V40H20z')}"
                            "#c{clip-path:url(#k)}#o{clip-path:url(#u)}#m{-webkit-mask-image:url(#n);mask-image:url(#n)}#x{clip-path:url(#no)}";
  const std::string svg = "<svg width=0 height=0 style='position:absolute'><clipPath id=k clipPathUnits=objectBoundingBox><rect x=.5 width=.5 height=1 /></clipPath>"
                          "<clipPath id=u><circle cx=50 cy=50 r=20 /></clipPath><mask id=n><rect width=30 height=100 fill='#fff'/><rect x=30 width=30 height=100 /></mask></svg>";
  const auto of = [&](const std::string& id) {
    Page p(sheet, "<div id=" + id + "></div>" + svg);
    return drawn(p);
  };
  const gfx::Bitmap t = of("t");
  EXPECT_EQ(pixel(t, 20, 20), 0xffffffffu);
  EXPECT_EQ(pixel(t, 80, 80), 0u);
  const gfx::Bitmap p = of("p");
  EXPECT_EQ(pixel(p, 10, 10), 0xffffffffu);
  EXPECT_EQ(pixel(p, 30, 30), 0u);
  EXPECT_EQ(pixel(p, 70, 10), 0u);
  const gfx::Bitmap c = of("c");
  EXPECT_EQ(pixel(c, 20, 50), 0u);
  EXPECT_EQ(pixel(c, 80, 50), 0xffffffffu);
  const gfx::Bitmap o = of("o");
  EXPECT_EQ(pixel(o, 50, 50), 0xffffffffu);
  EXPECT_EQ(pixel(o, 5, 5), 0u);
  const gfx::Bitmap m = of("m");
  EXPECT_EQ(pixel(m, 10, 50), 0xffffffffu);
  EXPECT_EQ(pixel(m, 45, 50), 0u);
  EXPECT_EQ(pixel(m, 80, 50), 0u);
  Page none(sheet, "<div id=x></div>" + svg);
  none.paint();
  EXPECT(none.images().pictures.empty());

  // They are drawn, and pointed at, as what is left.
  Page all(sheet, "<div id=t></div><div id=o></div>" + svg);
  int masks = 0;
  for (const auto& item : all.paint()) masks += std::holds_alternative<gfx::BeginMask>(item);
  EXPECT_EQ(masks, 2);
  EXPECT_EQ(all.hit(20, 20), "t");
  EXPECT_EQ(all.hit(80, 80), "");
  EXPECT_EQ(all.hit(50, 150), "o");
  EXPECT_EQ(all.hit(5, 105), "");
}

TEST(svg_filters) {
  const auto of = [](const std::string& steps, const std::string& attributes = "") {
    Page p("svg{display:block}", "<svg width=60 height=60><filter id=f color-interpolation-filters=sRGB x=0 y=0 width=60 height=60 filterUnits=userSpaceOnUse " + attributes + ">" + steps +
                                     "</filter><rect x=20 y=20 width=20 height=20 fill='#f00' filter='url(#f)'/></svg>");
    return drawn(p);
  };
  EXPECT_EQ(pixel(of("<feOffset dx=10 dy=0 />"), 45, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feOffset dx=10 dy=0 />"), 25, 30), 0u);
  EXPECT_EQ(pixel(of("<feOffset dx=.5 dy=0 />", "primitiveUnits=objectBoundingBox"), 45, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#0f0' x=0 width=10 />"), 5, 50), 0xff00ff00u);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#0f0' x=0 width=10 />"), 30, 30), 0u);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#00f' result=b /><feMerge><feMergeNode in=b /><feMergeNode in=SourceGraphic /></feMerge>"), 30, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#00f'/><feComposite in2=SourceGraphic operator=in />"), 30, 30), 0xff0000ffu);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#00f'/><feComposite in2=SourceAlpha operator=out />"), 30, 30), 0u);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#00f'/><feComposite in2=SourceGraphic operator=arithmetic k2=1 k3=1 />"), 30, 30), 0xffff00ffu);
  EXPECT_EQ(pixel(of("<feFlood flood-color='#0ff'/><feBlend in2=SourceGraphic mode=multiply />"), 30, 30), 0xff000000u);
  EXPECT_EQ(pixel(of("<feColorMatrix values='0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 1 0'/>"), 30, 30), 0xff00ff00u);
  EXPECT_EQ(pixel(of("<feComponentTransfer><feFuncR type=table tableValues='1 0'/><feFuncB type=linear intercept=1 /></feComponentTransfer>"), 30, 30), 0xff0000ffu);
  EXPECT_EQ(pixel(of("<feMorphology operator=dilate radius=5 />"), 17, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feMorphology radius=5 />"), 23, 30), 0u);
  EXPECT_EQ(pixel(of("<feMorphology radius=5 />"), 30, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feOffset x=20 y=20 width=10 height=10 /><feTile/>"), 55, 5), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feConvolveMatrix order=3 kernelMatrix='0 0 0 1 0 0 0 0 0' />"), 19, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feConvolveMatrix order=3 kernelMatrix='0 0 0 1 0 0 0 0 0' />"), 39, 30), 0u);
  EXPECT_EQ(pixel(of("<feConvolveMatrix order='3 1' kernelMatrix='0 0 1' targetX=0 />"), 20, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feConvolveMatrix order='3 1' kernelMatrix='1 0 0' targetX=0 />"), 18, 30), 0xffff0000u);
  EXPECT_EQ(pixel(of("<feConvolveMatrix order='3 1' kernelMatrix='1 0 0' targetX=0 />"), 38, 30), 0u);
  EXPECT(pixel(of("<feGaussianBlur stdDeviation=4 />"), 16, 30) != 0u);
  EXPECT_EQ(pixel(of("<feDropShadow dx=10 dy=10 stdDeviation=0 flood-color='#00f'/>"), 45, 45), 0xff0000ffu);
  EXPECT(pixel(of("<feTurbulence baseFrequency=.1 />"), 7, 7) != pixel(of("<feTurbulence baseFrequency=.1 seed=5 />"), 7, 7));
  EXPECT_EQ(pixel(of(""), 30, 30), 0u);

  // On other boxes, as far as the GPU can do it.
  const auto filters = [](const std::string& steps) {
    std::string out;
    for (const auto& item : Page("div{width:50px;height:50px;background:red;filter:url(#f)}", "<div></div><svg width=0 height=0><filter id=f>" + steps + "</filter></svg>").paint()) {
      const auto* l = std::get_if<gfx::PushLayer>(&item);
      for (size_t i = 0; l && i < l->filters.size(); ++i) out += std::to_string(static_cast<int>(l->filters[i].kind));
    }
    return out;
  };
  EXPECT_EQ(filters("<feColorMatrix type=saturate values=0 /><feGaussianBlur stdDeviation=3 />"), "01");
  EXPECT_EQ(filters("<feGaussianBlur in=SourceAlpha stdDeviation=3 />"), "");
}

TEST(svg_that_refers_to_itself) {
  // Neither of these may run forever.
  Page p("", "<svg width=50 height=50><g id=a><use href='#b'/></g><g id=b><use href='#a'/><rect width=5 height=5 /></g>"
             "<pattern id=p width=5 height=5 patternUnits=userSpaceOnUse><rect width=5 height=5 fill='url(#p)'/></pattern>"
             "<rect x=20 width=20 height=20 fill='url(#p)'/><clipPath id=c clip-path='url(#c)'><rect width=9 height=9 /></clipPath>"
             "<rect y=20 width=20 height=20 clip-path='url(#c)'/><mask id=m mask='url(#m)'><rect width=9 height=9 fill='#fff'/></mask>"
             "<rect y=40 width=20 height=20 mask='url(#m)'/><linearGradient id=l href='#l'/><rect fill='url(#l)' width=9 height=9 /></svg>");
  EXPECT_EQ(drawn(p).width(), 50);
}

// ---- Generated content ----

namespace {

// All text of a page, in order.
void collectText(const layout::Box& b, std::string& out) {
  out += b.text;
  if (b.hasMarker) out += "[" + (b.markerImage.empty() ? b.marker : b.markerImage) + "]";
  if (!b.image.empty()) out += "<" + b.image + ">";
  for (const auto& child : b.children) collectText(*child, out);
}
std::string textOf(std::string_view css, std::string_view body) {
  const Page p(css, body);
  std::string out;
  collectText(*p.layout->root(), out);
  return out;
}

}  // namespace

TEST(counters) {
  EXPECT_EQ(textOf("body{counter-reset:h}h2{counter-increment:h;counter-reset:s}h2::before{content:counter(h)'. '}"
                   "h3{counter-increment:s 2}h3::before{content:counter(h)'.'counter(s,lower-roman)' '}",
                   "<h2>a</h2><h3>b</h3><h3>c</h3><h2>d</h2><h3>e</h3>"),
            "1. a1.ii b1.iv c2. d2.ii e");
  EXPECT_EQ(textOf("ol{counter-reset:i;list-style:none}li{counter-increment:i}li::before{content:counters(i,'.')' '}",
                   "<ol><li>a<ol><li>b</li><li>c</li></ol></li><li>d</li></ol>"),
            "1 a1.1 b1.2 c2 d");
  EXPECT_EQ(textOf("b::before{content:counter(none-such)}i{display:none;counter-increment:x}u::before{counter-increment:x;content:counter(x)}",
                   "<b></b><i></i><u></u><u></u>"),
            "011");
  EXPECT_EQ(textOf("li{list-style:none}li::before{content:counter(list-item)}", "<ol start=4><li></li><li></li></ol>"), "45");
}

TEST(images_in_generated_content) {
  EXPECT_EQ(textOf("p::before{content:'a' url(9x9.png) 'b'}", "<p>c</p>"), "a<9x9.png>bc");
  EXPECT_EQ(textOf("p::before{content:url(missing)}", "<p>c</p>"), "c");
  EXPECT_EQ(textOf("ul{list-style-image:url(8x9.png)}", "<ul><li>c</li></ul>"), "[8x9.png]c");
  EXPECT_EQ(textOf("ul{list-style:url(missing) square}", "<ul><li>c</li></ul>"), "[]c");
  EXPECT_EQ(textOf("ul{list-style:url(8x9.png) inside}", "<ul><li>c</li></ul>"), "<8x9.png>\u00a0c");
  const Page p("p::before{content:url(30x40.png)}p{line-height:0}", "<p id=p></p>");
  EXPECT_EQ(p.at("p").h, 40);
}
