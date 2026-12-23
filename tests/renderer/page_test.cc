// Drives a page as the renderer process does, with the other processes faked.

#include "renderer/page.h"

#include <deque>

#include "renderer/data_url.h"
#include "test.h"

using namespace twb;
using namespace twb::ipc;
using renderer::Page;

namespace {

class Host final : public renderer::PageHost {
 public:
  explicit Host(Viewport viewport = {400, 300, 1}) : page(*this, viewport) {}

  FetchId fetch(FetchKind kind, const std::string& url) override {
    fetches.push_back({static_cast<FetchId>(fetches.size() + 1), kind, url});
    return fetches.back().fetch;
  }
  void decodeImage(uint32_t request, std::span<const uint8_t> file) override {
    decodes.emplace_back(request, std::string(file.begin(), file.end()));
  }
  void requestFont(RequestFont r) override { fonts.push_back(std::move(r)); }
  void followLink(const std::string& url, LinkTarget target) override {
    links.push_back(url);
    lastTarget = target;
  }
  void wentToPart(const std::string& url) override { parts.push_back(url); }
  LinkTarget lastTarget = LinkTarget::Current;
  std::vector<std::string> parts;
  void setTitle(const std::string& t) override { title = t; }
  void setCursor(Cursor c) override { cursor = c; }
  void scheduleFrame() override { wantsFrame = true; }
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override {
    timers.push_back(std::move(task));
    lastDelay = delay;
  }
  std::chrono::milliseconds lastDelay{0};

  void start(const std::string& url = "https://example.com/dir/page", const std::string& type = "text/html") {
    page.onResponseStart({0, url, 200, type, "utf-8"});
  }
  void send(std::string_view text, FetchId id = 0) { page.onResponseData({id, {text.begin(), text.end()}}); }
  void end(FetchId id = 0) { page.onResponseEnd({id, ""}); }
  void load(std::string_view html) {
    start();
    send(html);
    end();
    settle();
  }
  // Answers font requests and paints until nothing changes.
  void settle() {
    for (int i = 0; i < 20; ++i) {
      for (const RequestFont& r : std::exchange(fonts, {})) {
        ++fontsServed;
        page.onFont(r.request, r.codepoint ? UniqueFd() : gfx::openSystemFont(), {});
      }
      if (!std::exchange(wantsFrame, false) && fonts.empty()) return;
      if (auto f = page.paint()) {
        for (const auto& n : f->newImages) uploads.push_back(n.id);
        atlasUpdates += f->atlasUpdates.size();
        frame = std::move(f);
        ++frames;
      }
    }
  }
  void respond(FetchId id, const std::string& type, std::string_view body, int status = 200) {
    page.onResponseStart({id, fetches.at(id - 1).url, status, type, ""});
    send(body, id);
    end(id);
  }
  void finishImage(uint32_t request, uint32_t w, uint32_t h) {
    page.onImageDecoded({request, w, h, SharedBlob::create(std::vector<uint8_t>(size_t{w} * h * 4))});
  }
  void click(float x, float y) {
    page.onPointer({PointerAction::Press, PointerButton::Left, x, y});
    page.onPointer({PointerAction::Release, PointerButton::Left, x, y});
    settle();
  }
  bool shows(uint32_t rgb) const {
    const auto c = gfx::Color::rgb(rgb);
    for (const auto& item : frame ? frame->items : std::vector<gfx::DisplayItem>()) {
      const auto* f = std::get_if<gfx::FillRect>(&item);
      if (f && f->color.r == c.r && f->color.g == c.g && f->color.b == c.b) return true;
    }
    return false;
  }
  size_t glyphs() const {
    size_t n = 0;
    for (const auto& item : frame ? frame->items : std::vector<gfx::DisplayItem>()) {
      if (const auto* g = std::get_if<gfx::DrawGlyphs>(&item)) n += g->glyphs.size();
    }
    return n;
  }

  std::vector<StartFetch> fetches;
  std::vector<std::pair<uint32_t, std::string>> decodes;
  std::vector<RequestFont> fonts;
  std::vector<std::string> links;
  std::vector<gfx::ImageId> uploads;
  std::deque<std::function<void()>> timers;
  std::optional<gfx::Frame> frame;
  std::string title;
  Cursor cursor = Cursor::Default;
  size_t atlasUpdates = 0;
  int frames = 0, fontsServed = 0;
  bool wantsFrame = false;
  Page page;
};

}  // namespace

TEST(shows_a_page_with_its_title) {
  Host h;
  h.load("<title> A  page </title><body style='background:#123456'><p>hello</p>");
  EXPECT_EQ(h.title, "A page");
  EXPECT(h.shows(0x123456));
  EXPECT_EQ(h.glyphs(), size_t{5});
  EXPECT(h.page.isComplete());
}

TEST(waits_for_fonts_before_painting) {
  Host h;
  h.start();
  h.send("<p>text");
  h.end();
  h.wantsFrame = false;
  EXPECT(!h.page.paint());
  EXPECT_EQ(h.fonts.size(), size_t{1});
  EXPECT(!h.page.isComplete());
  h.settle();
  EXPECT_EQ(h.frames, 1);
}

TEST(waits_for_stylesheets_before_painting) {
  Host h;
  h.start();
  h.send("<link rel=stylesheet href=../a.css><link rel='Alternate StyleSheet' href=no.css><p>text");
  h.end();
  h.settle();
  EXPECT_EQ(h.frames, 0);
  EXPECT_EQ(h.fetches.size(), size_t{1});
  EXPECT_EQ(h.fetches[0].url, "https://example.com/a.css");
  h.respond(1, "text/css", "@import 'b.css'; body{background:#112233}");
  h.settle();
  EXPECT_EQ(h.frames, 0);
  EXPECT_EQ(h.fetches.at(1).url, "https://example.com/b.css");
  h.respond(2, "text/css", "p{background:#445566}");
  h.settle();
  EXPECT(h.shows(0x112233));
  EXPECT(h.shows(0x445566));
}

TEST(waiting_for_a_stylesheet_does_not_delay_the_next_layout) {
  Host h;
  h.start();
  h.send("<link rel=stylesheet href=a.css><p>text<img src=a.png>");
  h.end();
  h.settle();
  EXPECT(h.lastDelay > std::chrono::seconds(1));  // until it gives up
  h.respond(1, "text/css", "p { font-family: other }");
  h.settle();  // Needs a font, and with that another layout; not at once, since it still loads.
  EXPECT_EQ(h.frames, 0);
  EXPECT(h.lastDelay < std::chrono::seconds(1));
}

TEST(does_not_use_other_types_as_stylesheets) {
  Host h;
  h.start();
  h.send("<!DOCTYPE html><link rel=stylesheet href=//other.org/secret><p>text");
  h.end();
  h.settle();
  h.respond(1, "text/html", "p{background:#445566}");
  h.settle();
  EXPECT_EQ(h.frames, 1);
  EXPECT(!h.shows(0x445566));
}

TEST(import_cycles_end) {
  Host h;
  h.start();
  h.send("<link rel=stylesheet href=/a.css><p>text");
  h.end();
  h.settle();
  h.respond(1, "text/css", "@import '/a.css'; @import '/a.css'; p{background:#445566}");
  h.settle();
  EXPECT_EQ(h.fetches.size(), size_t{1});
  EXPECT(h.shows(0x445566));
}

TEST(loads_decodes_and_uploads_images_once) {
  Host h;
  h.load("<base href=/img/><img src=a.png><img src=a.png><div style='height:5000px'></div><img src=far.png>");
  EXPECT_EQ(h.fetches.size(), size_t{2});
  EXPECT_EQ(h.fetches[0].url, "https://example.com/img/a.png");
  h.respond(1, "image/png", "FILE");
  h.respond(2, "image/png", "FAR");
  EXPECT_EQ(h.decodes.size(), size_t{2});
  EXPECT_EQ(h.decodes[0].second, "FILE");
  h.finishImage(h.decodes[0].first, 20, 10);
  h.finishImage(h.decodes[1].first, 20, 10);
  EXPECT(!h.page.isComplete());
  h.page.resize({400, 300, 1});  // also lifts the limit on how often it is laid out
  h.settle();
  EXPECT(h.page.isComplete());
  EXPECT_EQ(h.uploads.size(), size_t{1});  // the other is out of sight
  h.page.onKey({Key::End});
  h.settle();
  EXPECT_EQ(h.uploads.size(), size_t{2});
}

TEST(rejects_impossible_decoder_answers) {
  Host h;
  h.load("<img src=a.png alt=broken>");
  h.respond(1, "image/png", "FILE");
  h.page.onImageDecoded({h.decodes.at(0).first, 100, 100, SharedBlob::create(std::vector<uint8_t>(16))});
  h.page.resize({400, 300, 1});
  h.settle();
  EXPECT_EQ(h.uploads.size(), size_t{0});
  EXPECT_EQ(h.glyphs(), size_t{6});
}

TEST(survives_the_decoder) {
  Host h;
  h.load("<img src=a.png><img src=b.png>");
  h.respond(1, "image/png", "FILE");
  h.page.onDecoderGone();
  h.respond(2, "image/png", "FILE");
  h.page.resize({400, 300, 1});
  h.settle();
  EXPECT(h.page.isComplete());
}

TEST(follows_links) {
  Host h;
  h.load("<style>*{margin:0}a{display:block;height:50px}</style><a href=other?q=1#x>one</a>"
         "<a href='javascript:alert(1)'>two</a><a href='data:text/html,x'>three</a><a>four</a>");
  h.click(10, 10);
  EXPECT_EQ(h.links.size(), size_t{1});
  EXPECT_EQ(h.links.at(0), "https://example.com/dir/other?q=1#x");
  EXPECT(h.cursor == Cursor::Pointer);
  h.click(10, 60);
  h.click(10, 110);
  h.click(10, 160);
  h.click(10, 290);
  EXPECT_EQ(h.links.size(), size_t{1});
  // Released elsewhere.
  h.page.onPointer({PointerAction::Press, PointerButton::Left, 10, 10});
  h.page.onPointer({PointerAction::Release, PointerButton::Left, 10, 60});
  EXPECT_EQ(h.links.size(), size_t{1});
}

TEST(scrolls_within_limits_and_to_fragments) {
  Host h;
  h.load("<style>*{margin:0}</style><a href='#b%20c'>go</a><div style='height:1000px'></div>"
         "<p id='b c'>target</p><div style='height:1000px'></div>");
  h.page.onWheel({10, 10, 0, 100});
  EXPECT_EQ(h.page.scrollY(), 100.f);
  h.page.onWheel({10, 10, 50, -500});
  EXPECT_EQ(h.page.scrollY(), 0.f);
  EXPECT_EQ(h.page.scrollX(), 0.f);
  h.click(5, 5);
  EXPECT(h.page.scrollY() > 1000 && h.page.scrollY() < 1050);
  EXPECT(h.links.empty());
  h.page.onKey({Key::End});
  EXPECT(h.page.scrollY() > 1700);
  h.page.onKey({Key::Home});
  EXPECT_EQ(h.page.scrollY(), 0.f);
}

TEST(starts_at_the_fragment_of_its_address) {
  Host h;
  h.start("https://example.com/#here");
  h.send("<div style='height:1000px'></div><p id=here>target</p><div style='height:1000px'></div>");
  h.end();
  h.settle();
  EXPECT(h.page.scrollY() > 900);
}

TEST(hovering_restyles) {
  Host h;
  h.load("<style>*{margin:0}p:hover{background:#aa0000}</style><p>text</p>");
  EXPECT(!h.shows(0xaa0000));
  h.page.onPointer({PointerAction::Move, PointerButton::None, 5, 5});
  h.settle();
  EXPECT(h.shows(0xaa0000));
  h.page.onPointer({PointerAction::Leave, PointerButton::None, 0, 0});
  h.settle();
  EXPECT(!h.shows(0xaa0000));
}

TEST(high_density_screens) {
  Host h({800, 600, 2});
  h.load("<style>*{margin:0}a{display:block;margin-top:100px;height:20px}</style><a href=x>x</a>");
  h.click(10, 210);
  EXPECT_EQ(h.links.size(), size_t{1});
}

TEST(other_document_types) {
  {
    Host h;
    h.start("https://example.com/a.txt", "text/plain");
    h.send("<b>1 &amp; 2");
    h.end();
    h.settle();
    EXPECT_EQ(h.page.document().body()->textContent(), "<b>1 &amp; 2");
  }
  {
    Host h;
    h.start("https://example.com/a.png", "image/png");
    h.send("PNG");
    h.end();
    h.settle();
    EXPECT_EQ(h.fetches.size(), size_t{0});
    EXPECT_EQ(h.decodes.at(0).second, "PNG");
    EXPECT_EQ(h.title, "a.png");
  }
  {
    Host h;
    h.start("https://example.com/a.zip", "application/zip");
    h.send("PK");
    h.end();
    h.settle();
    EXPECT_EQ(h.title, "Cannot be shown");
  }
}

TEST(looks_for_fallback_fonts_one_at_a_time) {
  Host h;
  h.load("<p>\u4e00\u4e8c\u4e09 \u4e00");
  EXPECT_EQ(h.fontsServed, 4);  // one by name, then one per character that no font has
  EXPECT_EQ(h.frames, 1);
}

TEST(data_urls) {
  const auto parse = [](std::string_view s) { return renderer::parseDataUrl(*url::Url::parse(s)); };
  const auto text = [&](std::string_view s) {
    const auto d = parse(s);
    return d ? std::string(d->bytes.begin(), d->bytes.end()) : "INVALID";
  };
  EXPECT_EQ(text("data:,a%20b%zz"), "a b%zz");
  EXPECT_EQ(text("data:text/css;base64,aGVsbG8="), "hello");
  EXPECT_EQ(text("data:text/css;base64,aGVs%20bG8"), "hello");
  EXPECT_EQ(text("data:text/css;base64,a"), "INVALID");
  EXPECT_EQ(text("data:text/css;base64,a*=="), "INVALID");
  EXPECT_EQ(text("data:nocomma"), "INVALID");
  const auto css = parse("data:Text/CSS;charset=UTF-8;base64,");
  EXPECT_EQ(css->mimeType, "text/css");
  EXPECT_EQ(css->charset, "utf-8");
  const auto plain = parse("data:,");
  EXPECT_EQ(plain->mimeType, "text/plain");
}

TEST(links_can_ask_for_a_new_tab) {
  Host h;
  h.load("<style>body{margin:0}a{display:block;height:50px}</style><a href=/x>x</a><a href=/y target=_blank>y</a>"
         "<a href='twb:settings'>z</a>");
  h.click(10, 60);
  EXPECT(h.links.size() == 1 && h.lastTarget == LinkTarget::NewTab);
  h.click(10, 10);
  EXPECT(h.links.size() == 2 && h.lastTarget == LinkTarget::Current);
  PointerEvent m{PointerAction::Press, PointerButton::Middle, 10, 10};
  h.page.onPointer(m);
  m.action = PointerAction::Release;
  h.page.onPointer(m);
  EXPECT(h.links.size() == 3 && h.lastTarget == LinkTarget::BackgroundTab);
  h.click(10, 110);  // not from here
  EXPECT_EQ(h.links.size(), size_t{3});
}

TEST(internal_pages_link_to_each_other) {
  Host h;
  h.start("twb:history");
  h.send("<style>body{margin:0}a{display:block;height:50px}</style><a href='twb:do?what=x&amp;id=1'>x</a>");
  h.end();
  h.settle();
  h.click(10, 10);
  EXPECT(h.links.size() == 1 && h.links[0] == "twb:do?what=x&id=1");
}

TEST(tells_and_returns_to_parts_of_the_page) {
  Host h;
  h.load("<style>body{margin:0}a,div{display:block;height:50px}</style><a href='#b'>x</a>"
         "<div style='height:1000px'></div><div id=b></div><div style='height:1000px'></div>");
  h.click(10, 10);
  EXPECT(h.links.empty() && h.parts.size() == 1 && h.parts[0] == "https://example.com/dir/page#b");
  EXPECT_EQ(h.page.scrollY(), 1050.f);
  h.page.returnTo("https://example.com/dir/page", 0, 20);
  EXPECT_EQ(h.page.scrollY(), 20.f);
  h.click(10, 10);  // is somewhere new again
  EXPECT_EQ(h.parts.size(), size_t{2});
}

TEST(restores_the_scroll_position_once_there_is_room) {
  Host h;
  h.page.scrollLater(0, 700);
  h.load("<body style='margin:0'><div style='height:2000px'></div>");
  EXPECT_EQ(h.page.scrollY(), 700.f);
  h.page.onKey({Key::Home});
  EXPECT_EQ(h.page.scrollY(), 0.f);
}

TEST(sends_everything_again_to_a_new_surface) {
  Host h;
  h.load("<p>text<img src=a.png>");
  h.respond(1, "image/png", "\x89PNG\r\n\x1a\n");
  h.settle();
  EXPECT_EQ(h.decodes.size(), size_t{1});
  h.finishImage(h.decodes[0].first, 4, 4);
  h.page.resize({400, 300, 1});  // lifts the limit on how often it is laid out
  h.settle();
  const size_t uploads = h.uploads.size(), glyphs = h.glyphs();
  h.frame.reset();
  h.atlasUpdates = 0;
  h.page.surfaceLost();
  h.wantsFrame = true;
  h.settle();
  EXPECT(uploads > 0 && h.atlasUpdates > 0);
  EXPECT_EQ(h.glyphs(), glyphs);
  EXPECT_EQ(h.uploads.size(), uploads * 2);
}
