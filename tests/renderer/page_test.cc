// Drives a page as the renderer process does, with the other processes faked.

#include "html/serialize.h"
#include "renderer/page.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>

#include "bindings/canvas.h"
#include "dom/forms.h"
#include "ipc/serialize.h"
#include "renderer/cache_router.h"
#include "renderer/data_url.h"
#include "renderer/remote_ports.h"
#include "test.h"

using namespace twb;
using namespace twb::ipc;
using renderer::Page;

namespace {

class Host : public renderer::PageHost {
 public:
  explicit Host(Viewport viewport = {400, 300, 1}, bool javascript = false)
      : page(*this, viewport, {.javascript = javascript}) {}

  FetchId fetch(StartFetch request) override {
    request.fetch = static_cast<FetchId>(fetches.size() + 1);
    fetches.push_back(std::move(request));
    return fetches.back().fetch;
  }
  void cancelFetch(FetchId) override {}
  // What the page asks of the router, and the states that it is given for its documents.
  struct Routed {
    DocumentId client = 0;
    ServiceFetchHead head;
    FetchKind kind = FetchKind::Image;
    std::string url;
    DocumentId frame = 0;
  };
  FetchId fetchFor(DocumentId client, std::function<ServiceFetchHead(const StartFetch&)> head, StartFetch request) override {
    routed.push_back({client, head(request), request.kind, request.url, request.frame});
    return fetch(std::move(request));
  }
  void setControlled(DocumentId client, Controlled how) override { controlled.emplace_back(client, how); }
  std::vector<Routed> routed;
  std::vector<std::pair<DocumentId, Controlled>> controlled;
  void addPolicy(const std::string& text, DocumentId) override { policies.push_back(text); }
  void addDocument(const AddDocument& m) override { documents.push_back(m); }
  void removeDocument(DocumentId d) override { removed.push_back(d); }
  std::vector<AddDocument> documents;
  std::vector<DocumentId> removed;
  std::vector<std::string> policies;
  void nextFrame(uint32_t request) override { framesAsked.push_back(request); }
  void closeImage(uint32_t request) override { closed.push_back(request); }
  std::vector<uint32_t> framesAsked, closed;
  void decodeImage(uint32_t request, std::span<const uint8_t> file) override {
    decodes.emplace_back(request, std::string(file.begin(), file.end()));
  }
  void requestFont(RequestFont r) override { fonts.push_back(std::move(r)); }
  bool waitForFont() override {
    if (fonts.empty()) return false;
    const RequestFont r = std::move(fonts.front());
    fonts.erase(fonts.begin());
    serve(r);
    return true;
  }
  void serve(const RequestFont& r) {
    ++fontsServed;
    page.onFont(r.request, r.codepoint ? UniqueFd() : gfx::openSystemFont(), {});
  }
  void followLink(FollowLink link) override {
    links.push_back(link.url);
    lastPolicy = link.referrerPolicy;
    lastTarget = link.target;
    if (link.isDownload) saved.push_back("link " + link.fileName);
    posted.clear();
    if (!link.post.empty()) {
      if (const auto body = link.post[0].take()) posted = *body->all(100'000);
    }
  }
  std::string posted;
  void askForFiles(ipc::AskForFiles m) override { asked.push_back(std::move(m)); }
  void askClipboard(ipc::AskClipboard m) override { clipboardAsks.push_back(m); }
  std::vector<ipc::AskClipboard> clipboardAsks;
  std::vector<ipc::AskForFiles> asked;
  // Answers the questions in order, if the test has prepared any. Otherwise the user does not accept.
  ipc::UserAnswered askUser(ipc::AskUser m) override {
    questions.push_back(m);
    if (answers.empty()) return {m.request, false};
    ipc::UserAnswered a = std::move(answers.front());
    answers.pop_front();
    a.request = m.request;
    return a;
  }
  std::vector<ipc::AskUser> questions;
  std::deque<ipc::UserAnswered> answers;
  void saveBytes(const std::string& name, const std::string& type, std::string_view bytes) override {
    saved.push_back(name + "|" + type + "|" + std::string(bytes));
  }
  std::vector<std::string> saved;
  void wentToPart(WentToPart m) override { parts.push_back(m.url); }
  void goInHistory(int offset) override { log("go " + std::to_string(offset)); }
  void setTextInput(bool isOn, const gfx::Rect&) override { takesText = isOn; }
  void setClipboard(const std::string& text) override { clipboard = text; }
  void console(const std::string& level, const std::string& text) override { log(level == "log" ? text : level + ": " + text); }
  std::string cookies(const std::string&, DocumentId d) override { return cookieDocument = d, cookie; }
  void setCookie(const std::string&, const std::string& c, DocumentId) override { cookie = c; }
  void broadcast(const std::string& name, const std::string&) override { broadcasts.push_back(name); }
  std::vector<std::string> broadcasts;
  DocumentId cookieDocument = 0;
  bindings::StorageArea* storage(bool) override { return nullptr; }
  void log(const std::string& line) { console_ += (console_.empty() ? "" : "|") + line; }
  // What the scripts have written since the last call.
  std::string said() { return std::exchange(console_, ""); }
  std::string console_, clipboard, cookie;
  bool takesText = false;
  LinkTarget lastTarget = LinkTarget::Current;
  url::ReferrerPolicy lastPolicy = url::ReferrerPolicy::Default;
  std::vector<std::string> parts;
  void setTitle(const std::string& t) override { title = t; }
  void setCursor(Cursor c) override { cursor = c; }
  void scheduleFrame() override { wantsFrame = true; }
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override {
    timers.push_back(std::move(task));
    lastDelay = delay;
  }
  std::chrono::milliseconds lastDelay{0};
  bindings::Poster poster() override {
    return [p = std::shared_ptr<Posted>(posted_)](std::function<void()> task) {
      const std::lock_guard lock(p->mutex);
      if (!p->isClosed) p->tasks.push_back(std::move(task));
    };
  }
  void runPosted() {
    for (;;) {
      std::function<void()> task;
      {
        const std::lock_guard lock(posted_->mutex);
        if (posted_->tasks.empty()) return;
        task = std::move(posted_->tasks.front());
        posted_->tasks.pop_front();
      }
      task();
    }
  }
  // Until the scripts have written so many lines, or for long enough.
  std::string hear(size_t lines) {
    for (int i = 0; i < 2000; ++i) {
      runPosted();
      settle();
      if (!console_.empty() && static_cast<size_t>(std::count(console_.begin(), console_.end(), '|')) + 1 >= lines) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return said();
  }
  // Until a worker asks for the next thing.
  bool waitForFetches(size_t count) {
    for (int i = 0; i < 2000 && fetches.size() < count; ++i) {
      runPosted();
      settle();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return fetches.size() >= count;
  }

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
      for (const RequestFont& r : std::exchange(fonts, {})) serve(r);
      for (const auto& task : std::exchange(timers, {})) {
        task();
      }
      if (!std::exchange(wantsFrame, false) && fonts.empty() && timers.empty()) return;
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
  void key(Key k, bool shift = false, bool ctrl = false, char character = 0) {
    KeyPressed m{.key = k, .character = static_cast<uint32_t>(character), .ctrl = ctrl, .shift = shift};
    page.onKey(m);
    m.isUp = true;
    page.onKey(m);
    settle();
  }
  void type(const std::string& text) {
    for (const char c : text) {
      page.onKey({.character = static_cast<uint32_t>(c)});
      page.onText(std::string(1, c));
    }
    settle();
  }
  dom::Element& element(std::string_view id) const { return *page.document().elementById(id); }
  std::string value(std::string_view id) const { return dom::valueOf(element(id)); }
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
  // What other threads want to have done on this one.
  struct Posted {
    std::mutex mutex;
    std::deque<std::function<void()>> tasks;
    bool isClosed = false;
  };
  // Goes after the page. What is left refers to the queue itself.
  struct Queue : std::shared_ptr<Posted> {
    Queue() : std::shared_ptr<Posted>(std::make_shared<Posted>()) {}
    ~Queue() {
      std::deque<std::function<void()>> left;
      const std::lock_guard lock((*this)->mutex);
      (*this)->isClosed = true;
      std::swap(left, (*this)->tasks);
    }
  } posted_;
  renderer::RemotePorts& remotePorts() override { return ports; }
  void toBrowser(ipc::RendererToBrowser m) override { toBrowserMessages.push_back(std::move(m)); }
  std::vector<ipc::RendererToBrowser> toBrowserMessages;
  renderer::RemotePorts ports{poster(), [this](ipc::RendererToBrowser m) { toBrowser(std::move(m)); }};
  renderer::CacheRouter caches{[this](ipc::RendererToBrowser m) { toBrowser(std::move(m)); }};
  renderer::CacheRouter& cacheRouter() override { return caches; }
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

TEST(links_that_download) {
  Host h({400, 300, 1}, true);
  h.load("<style>*{margin:0}a{display:block;height:20px}</style><a download='a b.txt' href=x>own</a><a download href='https://other.org/x'>other</a>"
         "<a download=d.txt href='data:text/plain,hello'>data</a><a id=b download=b.json>blob</a>"
         "<iframe sandbox=allow-scripts srcdoc=\"<a id=c download href='data:,no'>x</a><script>c.click()</script>\"></iframe>"
         "<script>b.href = URL.createObjectURL(new Blob(['{}'], { type: 'application/json' }));"
         "b.click(); URL.revokeObjectURL(b.href)</script>");
  EXPECT_EQ(h.saved.size(), size_t{1});
  EXPECT_EQ(h.saved.at(0), "b.json|application/json|{}");
  EXPECT(h.said().find("forbids downloads") != std::string::npos);
  EXPECT(h.links.empty());
  h.click(10, 10);
  EXPECT_EQ(h.saved.at(1), "link a b.txt");
  EXPECT_EQ(h.links.at(0), "https://example.com/dir/x");
  h.click(10, 30);
  EXPECT_EQ(h.links.at(1), "https://other.org/x");
  h.click(10, 50);
  EXPECT_EQ(h.saved.size(), size_t{3});
  EXPECT_EQ(h.saved.at(2), "d.txt|text/plain|hello");
}

TEST(files_that_the_user_chooses) {
  Host h({400, 300, 1}, true);
  h.load("<style>*{margin:0}input,div{display:block;height:20px}</style><div onclick='made.click()'>made</div>"
         "<form action=/up method=post enctype=multipart/form-data><input type=file id=i name=f multiple accept=' image/*, .TXT,'></form>"
         "<script>const made = document.createElement('input'); made.type = 'file';"
         "for (const e of [i, made]) for (const t of ['input', 'change', 'cancel']) e.addEventListener(t, () => console.log((e.id || 'made') + ' ' + t));"
         "const first = i.files; i.click(); try { i.showPicker() } catch (e) { console.log(e.name) }"
         "console.log(first.length, i.files === first, i.value === '')</script>");
  // Nobody has touched the page yet.
  EXPECT(h.asked.empty());
  EXPECT(h.said().find("NotAllowedError|0 true true") != std::string::npos);
  h.click(10, 30);
  EXPECT_EQ(h.asked.size(), size_t{1});
  EXPECT(h.asked[0].isMultiple && h.asked[0].accept == (std::vector<std::string>{"image/*", ".TXT"}));

  char path[] = "/tmp/twb-chosen-XXXXXX";
  const UniqueFd fd(::mkstemp(path));
  EXPECT_EQ(::write(fd.get(), "hello", 5), ssize_t{5});
  const auto give = [&](uint32_t request, const char* name) {
    h.page.onFile({request, name, "text/plain", UniqueFd(::open(path, O_RDONLY | O_CLOEXEC)), 1234});
  };
  give(h.asked[0].request, "a.txt");
  give(h.asked[0].request, "b.txt");
  EXPECT_EQ(h.said(), "");
  h.page.onFilesGiven({h.asked[0].request, false});
  EXPECT_EQ(h.said(), "i input|i change");
  const auto run = [&](const std::string& script) {
    h.page.context()->runUrl("javascript:" + script + ";undefined");
    h.settle();
    return h.said();
  };
  EXPECT_EQ(run("var l = i.files, f = l[0]; console.log(first.length, l.length, l === i.files, l.item(1).name, f.name, f.type, f.size, f.lastModified, i.value);"
                "f.text().then(t => console.log(t)); f.slice(1, 3).text().then(t => console.log(t)); new File([f, '!'], 'x').text().then(t => console.log(t));"
                "new Response(f).text().then(t => console.log(t)); structuredClone(f).text().then(t => console.log(t));"
                "new FormData(i.form).getAll('f')[1].text().then(t => console.log(t))"),
            "0 2 true b.txt a.txt text/plain 5 1234 C:\\fakepath\\a.txt|hello|el|hello!|hello|hello|hello");
  // The list that a script has stays as it was.
  EXPECT_EQ(run("i.value = ''; console.log(i.files.length, l.length); i.files = l; console.log(i.files === l, i.value); i.form.submit()"),
            "0 2|true C:\\fakepath\\a.txt");
  EXPECT_EQ(h.links.back(), "https://example.com/up");
  EXPECT(h.posted.find("filename=\"b.txt\"\r\nContent-Type: text/plain\r\n\r\nhello\r\n") != std::string::npos);

  // One that is in no document, with only one file.
  h.click(10, 10);
  EXPECT_EQ(h.asked.size(), size_t{2});
  EXPECT(!h.asked[1].isMultiple && h.asked[1].accept.empty());
  h.page.onFilesGiven({h.asked[1].request, true});
  EXPECT_EQ(h.said(), "made cancel");
  h.click(10, 10);
  give(h.asked[2].request, "c.txt");
  give(h.asked[2].request, "d.txt");
  h.page.onFilesGiven({h.asked[2].request, false});
  EXPECT_EQ(h.said(), "made input|made change");
  // It is not what it was, so nobody gets to see half of the one and half of the other.
  EXPECT_EQ(::write(fd.get(), " more", 5), ssize_t{5});
  EXPECT_EQ(run("console.log(made.files.length); made.files[0].text().catch(e => console.log(e.name));"
                "const r = new FileReader(); r.onerror = () => console.log(r.error.name, r.result, r.readyState); r.readAsText(made.files[0])"),
            "1|NotReadableError|NotReadableError null 2");
  ::unlink(path);
}

TEST(the_button_of_a_file_control) {
  Host h({400, 300, 1}, true);
  h.load("<style>*{margin:0}#a::file-selector-button{color:rgb(1,2,3);height:70px}#b::-webkit-file-upload-button{height:90px}"
         "#c::file-selector-button{height:90px}</style><input type=file id=a><input type=file id=b><input id=c>"
         "<script>console.log(getComputedStyle(a, '::file-selector-button').color, a.offsetHeight >= 70, b.offsetHeight >= 90, c.offsetHeight < 50)</script>");
  EXPECT_EQ(h.said(), "rgb(1, 2, 3) true true true");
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

TEST(frames_for_scripts_wait_for_the_layout) {
  // With fonts that are late, and with a stylesheet that is.
  for (const bool isSheet : {false, true}) {
    Host h({400, 300, 1}, true);
    h.start();
    h.send("<!DOCTYPE html><script>new IntersectionObserver(e => console.log('seen', e.length)).observe(document.documentElement);"
           "requestAnimationFrame(() => requestAnimationFrame(() => setTimeout(() => console.log('two frames'))))</script>" +
           std::string(isSheet ? "<link rel=stylesheet href=a.css>" : "") + "<p>Hello</p>");
    h.end();
    for (int i = 0; i < 6; ++i) {
      for (const auto& task : std::exchange(h.timers, {})) task();
      h.page.paint();
    }
    EXPECT_EQ(h.said(), "");
    if (isSheet) h.respond(1, "text/css", "p { color: red }");
    h.settle();
    EXPECT_EQ(h.said(), "seen 1|two frames");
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

// ---- Forms, without scripts ----

namespace {
// Places the elements with these ids below each other: the first at y = 0, the next at 40.
std::string placed(std::initializer_list<const char*> ids) {
  std::string css = "<!DOCTYPE html><style>body{margin:0}";
  int y = 0;
  for (const char* id : ids) {
    css += "#" + std::string(id) + "{position:absolute;box-sizing:border-box;margin:0;left:0;width:200px;height:30px;top:" + std::to_string(y) + "px}";
    y += 40;
  }
  return css + "</style>";
}
}  // namespace

TEST(typing_and_sending_a_form) {
  Host h;
  h.load(placed({"u", "p", "b"}) + "<form action=/login method=post><input id=u name=user><input id=p name=pass type=password><button id=b name=go value=1>Go</button></form>");
  EXPECT(!h.takesText);
  h.click(100, 15);
  EXPECT(h.takesText);
  h.type("tim & co");
  h.key(Key::Tab);
  h.type("s\xC3\xA9");
  EXPECT_EQ(h.value("u"), "tim & co");
  h.click(100, 95);
  EXPECT_EQ(h.links.size(), size_t{1});
  EXPECT_EQ(h.links[0], "https://example.com/login");
  EXPECT_EQ(h.posted, "user=tim+%26+co&pass=s%C3%A9&go=1");
  EXPECT(!h.takesText);
}

TEST(enter_sends_a_form_and_get_puts_it_in_the_address) {
  Host h;
  h.load(placed({"q"}) + "<form action='/find?old=1#x'><input id=q name=q><input type=hidden name=h value=2></form>");
  h.click(10, 15);
  h.type("a b");
  h.key(Key::Enter);
  EXPECT_EQ(h.links.size(), size_t{1});
  if (!h.links.empty()) EXPECT_EQ(h.links[0], "https://example.com/find?q=a+b&h=2#x");
}

TEST(invalid_forms_are_not_sent) {
  Host h;
  h.load(placed({"m", "b"}) + "<form><input id=m type=email required><button id=b>Go</button></form>");
  h.click(10, 55);
  EXPECT(h.links.empty());
  EXPECT(h.takesText);  // the field has the focus now
  const size_t withMessage = h.glyphs();
  h.type("x");
  EXPECT(h.glyphs() < withMessage);
  h.type("@y.z");
  h.click(10, 55);
  EXPECT_EQ(h.links.size(), size_t{1});
}

TEST(editing_keys) {
  Host h;
  h.load(placed({"a"}) + "<input id=a>");
  h.click(10, 15);
  h.type("one two three");
  h.key(Key::Backspace, false, true);
  EXPECT_EQ(h.value("a"), "one two ");
  h.key(Key::Home);
  h.key(Key::Right, true, true);
  h.key(Key::Character, false, true, 'c');
  EXPECT_EQ(h.clipboard, "one ");
  h.key(Key::Character, false, true, 'x');
  EXPECT_EQ(h.value("a"), "two ");
  h.key(Key::End);
  h.page.onPaste("pasted\n");
  EXPECT_EQ(h.value("a"), "two pasted");
  h.key(Key::Character, false, true, 'a');
  h.key(Key::Delete);
  EXPECT_EQ(h.value("a"), "");
}

TEST(selecting_text) {
  Host h;
  h.load("<style>body { margin: 0; font: 16px/20px sans-serif } p { margin: 0 } .no { user-select: none }</style>"
         "<p id=a>one <b>two</b>  three\n<p class=no>not this<p id=b>four five<p><a href=x>link</a>");
  const auto drag = [&](float x, float y, float toX, float toY, uint8_t clicks = 1, bool shift = false) {
    h.page.onPointer({.action = PointerAction::Press, .button = PointerButton::Left, .x = x, .y = y, .shift = shift, .clicks = clicks});
    h.page.onPointer({.action = PointerAction::Move, .button = PointerButton::Left, .x = toX, .y = toY});
    h.page.onPointer({.action = PointerAction::Release, .button = PointerButton::Left, .x = toX, .y = toY});
    h.settle();
  };
  const auto copied = [&] {
    h.clipboard = "-";
    h.key(Key::Character, false, true, 'c');
    return h.clipboard;
  };
  drag(1, 10, 390, 45);
  EXPECT(h.shows(0x0075FF));
  EXPECT_EQ(copied(), "one two three\n\nfour five");
  drag(1, 10, 1, 10);
  EXPECT(!h.shows(0x0075FF));
  EXPECT_EQ(copied(), "-");
  // Words, paragraphs, and more with the keyboard.
  drag(5, 50, 5, 50, 2);
  EXPECT_EQ(copied(), "four");
  h.key(Key::Right, true, true);
  h.key(Key::Right, true);
  EXPECT_EQ(copied(), "four f");
  h.key(Key::End, true);
  EXPECT_EQ(copied(), "four five");
  h.key(Key::Up, true);
  drag(5, 10, 5, 10, 3);
  EXPECT_EQ(copied(), "one two three");
  drag(200, 50, 200, 50, 1, true);
  EXPECT_EQ(copied(), "one two three\n\nfour five");
  h.key(Key::Character, false, true, 'a');
  EXPECT_EQ(copied(), "one two three\n\nfour five\n\nlink");
  // This one is followed instead.
  drag(5, 70, 15, 70);
  EXPECT_EQ(h.links.size(), 1u);
}

TEST(editing_a_part_of_the_page) {
  Host h({400, 300, 1}, true);
  h.load("<!DOCTYPE html><style>body { margin: 0; font: 16px/20px sans-serif } div { height: 200px; caret-color: #ff0001 }</style>"
         "<div id=a contenteditable></div><script>const log = []; for (const t of ['beforeinput', 'input', 'paste', 'copy', 'cut']) "
         "a.addEventListener(t, e => log.push(t + ':' + (e.inputType || '') + ':' + (e.data || ''))); </script>");
  const auto text = [&] { return html::serialize(h.element("a"), false); };
  h.click(50, 100);
  EXPECT(h.shows(0xFF0001));
  h.type("one");
  EXPECT_EQ(text(), "one");
  h.key(Key::Enter);
  EXPECT_EQ(text(), "<div>one</div><div><br></div>");
  EXPECT(h.shows(0xFF0001));
  h.type("two");
  EXPECT_EQ(text(), "<div>one</div><div>two</div>");
  h.key(Key::Up);
  h.key(Key::Home);
  h.type("0");
  h.key(Key::Right, true, true);
  h.key(Key::Character, false, true, 'b');
  EXPECT_EQ(text(), "<div>0<b>one</b></div><div>two</div>");
  h.key(Key::Character, false, true, 'z');
  EXPECT_EQ(text(), "<div>0one</div><div>two</div>");
  h.key(Key::Character, true, true, 'z');
  EXPECT_EQ(text(), "<div>0<b>one</b></div><div>two</div>");
  h.key(Key::Character, false, true, 'z');
  // The start of a paragraph goes to the end of the one before.
  h.key(Key::Down);
  h.key(Key::Home);
  h.key(Key::Backspace);
  EXPECT_EQ(text(), "<div>0onetwo</div>");
  h.key(Key::Character, false, true, 'a');
  h.key(Key::Character, false, true, 'x');
  EXPECT_EQ(h.clipboard, "0onetwo");
  h.page.onPaste("pasted");
  h.settle();
  EXPECT(text().find("pasted") != std::string::npos);
  h.key(Key::Backspace, false, true);
  EXPECT(text().find("pasted") == std::string::npos);
  // What has the focus somewhere else is left alone.
  h.page.onKey({.key = Key::Tab});
  h.settle();
}

TEST(an_empty_editor_has_a_line) {
  Host h({400, 300, 1}, true);
  h.load("<!DOCTYPE html><style>div { font: 16px/20px sans-serif } b { float: left; height: 5px }</style><div id=a contenteditable></div>"
         "<div id=b></div><div id=c contenteditable><b></b></div><div id=d contenteditable>x</div>"
         "<script>console.log([a, b, c, d].map(e => e.offsetHeight).join())</script>");
  EXPECT_EQ(h.said(), "20,0,20,20");
}

TEST(taking_back_what_was_typed) {
  Host h;
  h.load("<!DOCTYPE html><style>body{margin:0}input{width:300px;height:50px}</style><input id=a value=old>");
  h.click(50, 25);
  h.key(Key::End);
  h.type("er");
  h.key(Key::Backspace);
  EXPECT_EQ(h.value("a"), "olde");
  h.key(Key::Character, false, true, 'z');
  EXPECT_EQ(h.value("a"), "older");
  h.key(Key::Character, false, true, 'z');
  EXPECT_EQ(h.value("a"), "old");
  h.key(Key::Character, false, true, 'z');
  EXPECT_EQ(h.value("a"), "old");
  h.key(Key::Character, false, true, 'y');
  EXPECT_EQ(h.value("a"), "older");
}

TEST(lines_in_a_textarea) {
  Host h;
  h.load("<!DOCTYPE html><style>body{margin:0}textarea{width:300px;height:100px}</style><textarea id=a></textarea>");
  h.click(50, 50);
  h.type("first");
  h.key(Key::Enter);
  h.type("x");
  h.key(Key::Enter);
  h.type("third");
  EXPECT_EQ(h.value("a"), "first\nx\nthird");
  h.key(Key::Up);
  h.key(Key::Up);  // back to where it began, although the line between is short
  h.type("!");
  EXPECT_EQ(h.value("a").substr(0, 6).find('!') != std::string::npos, true);
  h.key(Key::Home);
  h.type("0");
  h.key(Key::Down);
  h.key(Key::End);
  h.type("2");
  EXPECT(h.value("a").starts_with("0"));
  EXPECT(h.value("a").find("\nx2\n") != std::string::npos);
}

TEST(checkboxes_radios_and_labels) {
  Host h;
  h.load(placed({"c", "l", "r1", "r2", "off"}) +
         "<input type=checkbox id=c><label id=l for=c>label</label><input type=radio name=r id=r1><input type=radio name=r id=r2>"
         "<input type=checkbox id=off disabled>");
  h.click(100, 15);
  EXPECT(dom::isChecked(h.element("c")));
  h.click(5, 50);
  EXPECT(!dom::isChecked(h.element("c")));
  h.key(Key::Space);
  EXPECT(dom::isChecked(h.element("c")));
  h.click(100, 95);
  h.key(Key::Down);
  EXPECT(dom::isChecked(h.element("r2")) && !dom::isChecked(h.element("r1")));
  h.click(100, 175);
  EXPECT(!dom::isChecked(h.element("off")));
}

TEST(choosing_from_a_list) {
  Host h;
  h.load(placed({"s"}) + "<select id=s><option>one<option disabled>two<option>three<option>four</select>");
  h.click(100, 15);
  h.key(Key::Down);  // over the one that is disabled
  EXPECT_EQ(h.value("s"), "one");
  h.key(Key::Enter);
  EXPECT_EQ(h.value("s"), "three");
  h.type("f");
  EXPECT_EQ(h.value("s"), "four");
  h.key(Key::Space);
  h.key(Key::Home);
  h.key(Key::Escape);
  EXPECT_EQ(h.value("s"), "four");
  h.click(100, 15);
  h.click(20, 40);  // the first line of the list
  EXPECT_EQ(h.value("s"), "one");
}

TEST(tab_goes_through_the_controls) {
  Host h;
  h.load("<!DOCTYPE html><a href=x id=a>a</a><input id=b><input type=hidden><input id=c disabled><input id=d tabindex=1>"
         "<div style='display:none'><input id=e></div><p id=f tabindex=-1>f</p>");
  const auto focused = [&] {
    std::string at;
    for (const char* id : {"a", "b", "c", "d", "e", "f"}) {
      const dom::Element& e = h.element(id);
      if (dom::isTextControl(e) && h.takesText && e.controlState() && e.controlState()->hasValue) at = id;
    }
    return at;
  };
  h.key(Key::Tab);
  h.type("1");
  EXPECT_EQ(focused(), "d");
  h.key(Key::Tab);
  EXPECT(!h.takesText);  // the link
  h.key(Key::Enter);
  EXPECT_EQ(h.links.size(), size_t{1});
  h.key(Key::Tab);
  h.type("2");
  EXPECT_EQ(h.value("b"), "2");
  h.key(Key::Tab);  // from the start again
  h.key(Key::Tab, true);
  h.type("3");
  EXPECT_EQ(h.value("b"), "3");  // all of it was selected
}

TEST(details_and_ranges) {
  Host h;
  h.load(placed({"s", "r"}) + "<details id=d><summary id=s>more</summary>text</details><input type=range id=r>");
  h.click(10, 15);
  EXPECT(h.element("d").hasAttribute("open"));
  h.click(199, 55);
  EXPECT_EQ(h.value("r"), "100");
  h.key(Key::Left);
  EXPECT_EQ(h.value("r"), "99");
}

// ---- Scripts ----

namespace {
struct ScriptHost : Host {
  ScriptHost() : Host({400, 300, 1}, true) {}
};
}  // namespace

TEST(no_scripts_unless_they_are_allowed) {
  Host h;
  h.load("<script>document.title = 'x'</script><noscript>shown</noscript>");
  EXPECT_EQ(h.title, "");
  EXPECT_EQ(h.glyphs(), size_t{5});
  ScriptHost internal;
  internal.start("twb:settings");
  internal.send("<script>console.log('no')</script>");
  internal.end();
  internal.settle();
  EXPECT_EQ(internal.said(), "");
}

TEST(scripts_get_sizes_in_the_right_font) {
  ScriptHost h;
  h.start();
  h.send("<span id=a>some text</span><script>console.log(a.offsetWidth > 20)</script>");
  EXPECT_EQ(h.said(), "true");
}

TEST(scripts_run_while_the_page_loads) {
  ScriptHost h;
  h.start();
  h.send("<title>a</title><script src=a.js></script><p id=p>text</p><script>console.log('inline', p.textContent)</script>"
         "<script>addEventListener('load', () => console.log('load', document.readyState))"
         ";document.addEventListener('DOMContentLoaded', () => console.log('ready'))</script>");
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "");
  EXPECT(!h.page.isComplete());
  EXPECT_EQ(h.fetches.size(), size_t{1});
  EXPECT(h.fetches[0].kind == FetchKind::Script);
  h.respond(1, "text/javascript", "console.log('external', !document.getElementById('p')); document.title = 'b'");
  h.settle();
  EXPECT_EQ(h.said(), "external true|inline text|ready|load complete");
  EXPECT_EQ(h.title, "b");
  EXPECT(h.page.isComplete());
}

TEST(scripts_wait_for_stylesheets) {
  ScriptHost h;
  h.start();
  h.send("<link rel=stylesheet href=a.css><p id=p>x<script>console.log(getComputedStyle(p).color, p.offsetTop > 0)</script>");
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "");
  h.respond(1, "text/css", "p{color:#010203;margin-top:50px}");
  h.settle();
  EXPECT_EQ(h.said(), "rgb(1, 2, 3) true");
}

TEST(events_come_and_can_be_stopped) {
  ScriptHost h;
  h.load(placed({"a", "c", "b"}) + "<input id=a><input type=checkbox id=c><a id=b href=/next>link</a><script>"
         "for (const t of ['focus','keydown','beforeinput','input','change','blur']) a.addEventListener(t, e => console.log(t, e.data ?? e.key ?? ''));"
         "a.addEventListener('keydown', e => { if (e.key == 'x') e.preventDefault() });"
         "c.onclick = e => { console.log('click', c.checked, e.isTrusted, e.clientX); if (c.hasAttribute('stop')) e.preventDefault() };"
         "c.onchange = () => console.log('changed', c.checked);"
         "b.onclick = e => e.preventDefault()</script>");
  h.click(10, 15);
  h.type("ax");
  EXPECT_EQ(h.said(), "focus |keydown a|beforeinput a|input a|keydown x");
  EXPECT_EQ(h.value("a"), "a");
  h.click(100, 55);
  EXPECT_EQ(h.said(), "change |blur |click true true 100|changed true");
  h.element("c").setAttribute(Atom("stop"), "");
  h.click(100, 55);
  EXPECT_EQ(h.said(), "click false true 100");
  EXPECT(dom::isChecked(h.element("c")));
  h.click(10, 95);
  EXPECT(h.links.empty());
}

TEST(forms_with_scripts) {
  ScriptHost h;
  h.load(placed({"n", "b"}) + "<form id=f action=/x><input id=n name=n required pattern='[a-c]+'><button id=b>Go</button></form>"
         "<script>f.onsubmit = e => { console.log('submit', e.submitter.id); if (n.value == 'a') e.preventDefault() };"
         "n.oninvalid = () => console.log('invalid')</script>");
  h.click(10, 55);
  EXPECT_EQ(h.said(), "invalid");
  h.type("a");
  h.key(Key::Enter);
  EXPECT_EQ(h.said(), "submit b");
  EXPECT(h.links.empty());
  h.type("z");
  h.key(Key::Enter);
  EXPECT_EQ(h.said(), "invalid");
  h.key(Key::Backspace);
  h.type("b");
  h.key(Key::Enter);
  EXPECT_EQ(h.said(), "submit b");
  EXPECT_EQ(h.links.size(), size_t{1});
  if (!h.links.empty()) EXPECT_EQ(h.links[0], "https://example.com/x?n=ab");
}

TEST(addresses_change_without_loading) {
  ScriptHost h;
  h.load(placed({"l"}) + "<a id=l href='#part'>x</a><script>addEventListener('hashchange', e => console.log('hash', location.hash));"
         "addEventListener('popstate', e => console.log('pop', JSON.stringify(e.state)));"
         "addEventListener('load', () => history.pushState({n: 1}, '', '/other'))</script>");
  EXPECT_EQ(h.parts.size(), size_t{1});
  EXPECT_EQ(h.parts[0], "https://example.com/other");
  h.click(5, 15);
  EXPECT_EQ(h.parts.size(), size_t{2});
  EXPECT_EQ(h.parts.back(), "https://example.com/other#part");
  EXPECT_EQ(h.said(), "pop null|hash #part");
  EXPECT(h.links.empty());
}

TEST(images_tell_when_they_are_there) {
  ScriptHost h;
  h.load("<img src=a.png onload='console.log(\"a\", this.naturalWidth)'><script>"
         "const i = new Image; i.onload = () => console.log('b', i.width, i.complete); i.src = 'b.png'; console.log(i.complete);"
         "new Image().src = 'c.png'; const e = new Image; e.onerror = () => console.log('no'); e.src = 'd.png';"
         "onload = () => console.log('load')</script>");
  EXPECT_EQ(h.said(), "false");
  EXPECT_EQ(h.fetches.size(), size_t{4});
  for (FetchId id = 1; id <= 4; ++id) {
    const bool isBad = h.fetches[id - 1].url.ends_with("d.png");
    h.respond(id, "image/png", isBad ? "" : "file");
  }
  h.settle();
  for (size_t i = 0; i < h.decodes.size(); ++i) h.finishImage(h.decodes[i].first, 7, 5);
  h.settle();
  const std::string said = h.said();
  EXPECT(said.find("a 7") != std::string::npos);
  EXPECT(said.find("b 7 true") != std::string::npos);
  EXPECT(said.find("no") != std::string::npos);
  EXPECT(said.ends_with("load"));
}

TEST(documents_can_be_written_again) {
  ScriptHost h;
  h.load("<p>old<script>onload = () => { document.open(); document.write('<p id=n>new</p><script>console.log(n.textContent)<\\/script>'); document.close() }</script>");
  EXPECT_EQ(h.said(), "new");
  EXPECT_EQ(h.page.document().body()->textContent().substr(0, 3), "new");
  EXPECT(h.page.isComplete());
}

std::string textOutsideScripts(const dom::Document& d) {
  std::string out;
  for (const dom::Node* n = d.body()->firstChild(); n; n = n->nextSibling()) {
    const dom::Element* e = dom::asElement(n);
    if (e && !e->isHtml("script")) out += e->textContent();
  }
  return out;
}

TEST(written_scripts_run_in_their_place) {
  ScriptHost h;
  h.load("<body><script>document.write('<!-'); document.write('-x--><i>1</i><script>document.write(\"<b>2<\\/b>\")<\\/script><i>3</i>');"
         "document.write('<i>4</i>')</script><i>5</i>");
  EXPECT_EQ(textOutsideScripts(h.page.document()), "12345");
}

TEST(what_is_written_waits_for_a_script_from_elsewhere) {
  ScriptHost h;
  h.start();
  h.send("<body><script>document.write('<script src=a.js><\\/script><i>2</i>'); document.write('<i>3</i>')</script><i>4</i>");
  h.settle();
  EXPECT_EQ(textOutsideScripts(h.page.document()), "");
  h.respond(1, "text/javascript", "document.write('<i>1</i>')");
  h.settle();
  EXPECT_EQ(textOutsideScripts(h.page.document()), "1234");
}

TEST(removed_nodes_are_freed) {
  ScriptHost h;
  h.load("<div id=d></div><script>let n = 0; function step() { d.innerHTML = '<p>x</p>'.repeat(1000); if (++n < 20) requestAnimationFrame(step); else console.log('done') } step()</script>");
  for (int i = 0; i < 400 && h.console_.empty(); ++i) {
    h.wantsFrame = true;
    h.settle();
  }
  EXPECT_EQ(h.said(), "done");
  EXPECT(h.page.document().nodeCount() < 15000);
}

TEST(attributes_say_how_to_load) {
  using url::ReferrerPolicy;
  Host h({400, 300, 1}, true);
  h.load("<!DOCTYPE html><meta name=referrer content=origin>"
         "<link rel=stylesheet href=/a.css><link rel=stylesheet href=/b.css crossorigin>"
         "<link rel=stylesheet href=/c.css crossorigin=use-credentials referrerpolicy=no-referrer>"
         "<script async src=/a.js></script><script async src=/b.js crossorigin></script><script async type=module src=/c.js></script>"
         "<img src=/a.png><img src=/b.png crossorigin=anonymous referrerpolicy=unsafe-url>");
  const auto is = [&](const std::string& path, RequestMode mode, Credentials credentials, ReferrerPolicy policy = ReferrerPolicy::Origin) {
    for (const StartFetch& f : h.fetches) {
      if (f.url == "https://example.com" + path) return f.mode == mode && f.credentials == credentials && f.referrerPolicy == policy;
    }
    return false;
  };
  EXPECT(is("/a.css", RequestMode::NoCors, Credentials::Include));
  EXPECT(is("/b.css", RequestMode::Cors, Credentials::SameOrigin));
  EXPECT(is("/c.css", RequestMode::Cors, Credentials::Include, ReferrerPolicy::NoReferrer));
  EXPECT(is("/a.js", RequestMode::NoCors, Credentials::Include));
  EXPECT(is("/b.js", RequestMode::Cors, Credentials::SameOrigin));
  EXPECT(is("/c.js", RequestMode::Cors, Credentials::SameOrigin));
  // Images are looked for once the stylesheets are there.
  for (size_t i = 0; i < h.fetches.size(); ++i) {
    if (h.fetches[i].kind == FetchKind::Stylesheet) h.respond(h.fetches[i].fetch, "text/css", "");
  }
  h.settle();
  EXPECT_EQ(h.fetches.size(), size_t{8});  // each of them once
  EXPECT(is("/a.png", RequestMode::NoCors, Credentials::Include));
  EXPECT(is("/b.png", RequestMode::Cors, Credentials::SameOrigin, ReferrerPolicy::UnsafeUrl));
}

TEST(links_say_what_the_next_page_learns) {
  using url::ReferrerPolicy;
  const auto policyOf = [](const std::string& link) {
    Host h;
    h.load("<!DOCTYPE html><style>*{margin:0}a{display:block;height:50px}</style><a href=/next " + link + ">Next</a>");
    h.click(5, 5);
    EXPECT_EQ(h.links.size(), size_t{1});
    return h.lastPolicy;
  };
  EXPECT(policyOf("rel='nofollow noreferrer'") == ReferrerPolicy::NoReferrer);
  EXPECT(policyOf("referrerpolicy=origin") == ReferrerPolicy::Origin);
}

namespace {

// A page with a policy, and scripts.
struct Guarded {
  explicit Guarded(const std::string& policy, bool javascript = true, bool isReportOnly = false) : h({400, 300, 1}, javascript) {
    ResponseStart m{0, "https://example.com/dir/page", 200, "text/html", "utf-8"};
    m.headers.push_back({isReportOnly ? "Content-Security-Policy-Report-Only" : "Content-Security-Policy", policy});
    h.page.onResponseStart(m);
  }
  void body(std::string_view html) {
    h.send(html);
    h.end();
    h.settle();
  }
  bool asksFor(const std::string& url) const {
    return std::any_of(h.fetches.begin(), h.fetches.end(), [&](const StartFetch& f) { return f.url == url; });
  }
  Host h;
};
const std::string kNoise = "<script nonce=n>addEventListener('securitypolicyviolation', e => console.log(e.effectiveDirective, e.blockedURI))</script>";

}  // namespace

TEST(policies_stop_code_in_the_page) {
  Guarded g("script-src 'nonce-n'");
  g.body("<!DOCTYPE html><body onload='console.log(1)'>"
         "<script nonce=n>console.log('ok'); addEventListener('securitypolicyviolation', e => console.log(e.effectiveDirective, e.blockedURI, e.target === document.querySelector('#a')))</script>"
         "<script>console.log(2)</script><script nonce=m>console.log(3)</script>"
         "<div id=a onclick='console.log(4)'></div><a id=l href='javascript:console.log(5)'>x</a>"
         "<script nonce=n>document.getElementById('a').click(); document.getElementById('l').click();"
         "document.body.innerHTML += '<img src=data:, onerror=console.log(6)>';"
         "try { eval('console.log(7)') } catch (e) { console.log(e.name) }"
         "try { new Function('console.log(8)') } catch (e) { console.log(e.name) }"
         "setTimeout('console.log(9)'); location = 'javascript:console.log(10)';"
         "const s = document.createElement('script'); s.text = 'console.log(11)'; document.head.append(s)</script>"
         "<svg><script>console.log(12)</script></svg>");
  const std::string said = g.h.said();
  for (int i = 1; i <= 12; ++i) {
    EXPECT(("|" + said + "|").find("|" + std::to_string(i) + "|") == std::string::npos);
  }
  EXPECT(said.find("ok") != std::string::npos);
  EXPECT(said.find("script-src-attr inline true") != std::string::npos);
  EXPECT(said.find("script-src-elem inline false") != std::string::npos);
  EXPECT(said.find("EvalError|") != std::string::npos);
  EXPECT(said.find("script-src eval false") != std::string::npos);
}

TEST(policies_allow_what_they_name) {
  Guarded g("script-src 'nonce-n' 'strict-dynamic' https://ignored.example 'unsafe-eval'; img-src 'self'; connect-src 'none'; base-uri 'none'");
  g.body("<!DOCTYPE html><base href=https://evil.example/>" + kNoise +
         "<script nonce=n>eval('console.log(\"eval\")');"
         "const s = document.createElement('script'); s.src = 'https://any.example/a.js'; document.head.append(s);"
         "document.write('<script src=https://any.example/b.js><\\/script>');"
         "fetch('https://example.com/data').catch(e => console.log('fetch', e.name));"
         "new Image().src = 'https://other.example/i.png'; new Image().src = '/i.png'; new Image().src = 'data:image/png,x'</script>"
         "<script src=https://ignored.example/c.js></script>");
  EXPECT(g.asksFor("https://any.example/a.js"));
  EXPECT(!g.asksFor("https://any.example/b.js"));
  EXPECT(!g.asksFor("https://ignored.example/c.js"));
  EXPECT(!g.asksFor("https://example.com/data"));
  EXPECT(!g.asksFor("https://other.example/i.png"));
  EXPECT(g.asksFor("https://example.com/i.png"));
  const std::string said = g.h.said();
  for (const char* line : {"base-uri https://evil.example/", "|eval|", "script-src-elem https://any.example/b.js", "connect-src https://example.com/data",
                           "fetch TypeError", "img-src https://other.example/i.png", "img-src data"}) {
    EXPECT(said.find(line) != std::string::npos);
  }
}

TEST(policies_hold_for_styles) {
  for (const bool javascript : {true, false}) {
    const std::string page =
        "<!DOCTYPE html><style nonce=n>*{margin:0}div{height:20px}</style><style>#a{background:#ff0000}</style>"
        "<div id=a></div><div id=b style='background:#00ff00'></div><div id=c></div>"
        "<link rel=stylesheet href='data:text/css,%23c{background:%230000ff}'><link rel=stylesheet href=/s.css nonce=n>"
        "<script nonce=n>b.style.color = 'red'; c.style.background = '#123456'; console.log(b.style.cssText)</script>";
    Guarded g("style-src 'nonce-n'; script-src 'nonce-n'", javascript);
    g.body(page);
    EXPECT(g.asksFor("https://example.com/s.css"));
    for (size_t i = 0; i < g.h.fetches.size(); ++i) g.h.respond(g.h.fetches[i].fetch, "text/css", "body{background:#abcdef}");
    g.h.settle();
    EXPECT(g.h.shows(0xabcdef));
    EXPECT(!g.h.shows(0xff0000));
    EXPECT(!g.h.shows(0x00ff00));
    EXPECT(!g.h.shows(0x0000ff));
    EXPECT_EQ(g.h.shows(0x123456), javascript);
    EXPECT_EQ(g.h.said().find("color: red;") != std::string::npos, javascript);
  }
}

TEST(policies_in_the_page_itself) {
  Host h({400, 300, 1}, true);
  h.load("<!DOCTYPE html><head><script>console.log('before')</script>"
         "<meta http-equiv=Content-Security-Policy content=\"script-src 'nonce-n'\"><script>console.log('after')</script>"
         "<script nonce=n>document.querySelector('meta').remove();"
         "document.head.insertAdjacentHTML('beforeend', '<meta http-equiv=content-security-policy content=\"img-src x.example\">');"
         "new Image().src = '/i.png'</script><script>console.log('still')</script>"
         "<body><meta http-equiv=content-security-policy content=\"connect-src 'none'\"><script nonce=n>fetch('/data')</script>");
  const std::string said = h.said();
  EXPECT(said.starts_with("before|"));
  EXPECT(said.find("after") == std::string::npos && said.find("still") == std::string::npos);
  EXPECT_EQ(h.policies.size(), size_t{2});  // the one in the body does not count
  EXPECT_EQ(h.fetches.size(), size_t{1});
  EXPECT_EQ(h.fetches[0].url, "https://example.com/data");
}

TEST(policies_that_only_report) {
  Guarded g("script-src 'none'; report-uri /tell", true, true);
  g.body("<!DOCTYPE html><title>T</title><script>console.log('runs')</script>");
  EXPECT(g.h.said().find("runs") != std::string::npos);
  EXPECT_EQ(g.h.fetches.size(), size_t{1});
  const StartFetch& f = g.h.fetches[0];
  EXPECT(f.kind == FetchKind::Report);
  EXPECT_EQ(f.url, "https://example.com/tell");
  const std::string body = *RequestBody(std::move(g.h.fetches[0].body[0])).take()->all(10000);
  EXPECT_EQ(body,
            "{\"csp-report\":{\"document-uri\":\"https://example.com/dir/page\",\"referrer\":\"\",\"violated-directive\":\"script-src-elem\","
            "\"effective-directive\":\"script-src-elem\",\"original-policy\":\"script-src 'none'; report-uri /tell\",\"disposition\":\"report\","
            "\"blocked-uri\":\"inline\",\"status-code\":200,\"script-sample\":\"\"}}");
}

TEST(policies_for_where_forms_lead) {
  for (const char* policy : {"form-action 'self'", "form-action https://other.example"}) {
    Guarded g(policy, false);
    g.body("<!DOCTYPE html><style>*{margin:0}input{width:100px;height:50px}</style>"
           "<form action=https://other.example/x><input type=submit></form>");
    g.h.click(5, 5);
    EXPECT_EQ(g.h.links.size(), std::string(policy).ends_with("'self'") ? size_t{0} : size_t{1});
  }
}

TEST(nonces_are_not_shown) {
  Guarded g("script-src 'nonce-n'; img-src *");
  g.body("<!DOCTYPE html><style>script[nonce=n]{display:block;background:url(/leak.png)}</style>"
         "<script nonce=n id=s>console.log('[' + s.getAttribute('nonce') + ']', s.nonce, s.cloneNode().nonce);"
         "s.nonce = 'x'; console.log(s.nonce, s.matches('[nonce=x]'))</script>");
  EXPECT_EQ(g.h.said(), "[] n n|x false");
  EXPECT(!g.asksFor("https://example.com/leak.png"));
  // One that swallowed another tag.
  Guarded m("script-src 'nonce-n'");
  m.body("<!DOCTYPE html><script src=data:text/javascript,console.log(1) x=\"<script\" nonce=n></script>");
  EXPECT(m.h.said().find("|1") == std::string::npos);
}

TEST(integrity_of_scripts_and_sheets) {
  // What the files below hash to.
  const std::string script = "console.log('right')", sheet = "body{background:#abcdef}";
  const auto hash = [](const std::string& s) {
    // Base64 of it; the policy module checks the same against known values.
    const std::string raw = sha2(Sha2::Sha384, s);
    constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out = "sha384-";
    for (size_t i = 0; i < raw.size(); i += 3) {
      const uint32_t bits = static_cast<uint32_t>(static_cast<uint8_t>(raw[i])) << 16 | static_cast<uint32_t>(static_cast<uint8_t>(raw[i + 1])) << 8 |
                            static_cast<uint8_t>(raw[i + 2]);
      for (int shift = 18; shift >= 0; shift -= 6) out += kDigits[bits >> shift & 63];
    }
    return out;
  };
  Host h({400, 300, 1}, true);
  h.start();
  h.send("<!DOCTYPE html><link rel=stylesheet href=/a.css integrity='" + hash(sheet) + "'><link rel=stylesheet href=/b.css integrity='" + hash("x") +
         "'><script async src=/a.js integrity='" + hash(script) + "' onload=console.log('loaded')></script>"
         "<script async src=/b.js integrity='" + hash("x") + "' onerror=console.log('refused')></script>"
         "<script async type=module src=/c.js integrity='" + hash("x") + "' onerror=console.log('module')></script>"
         "<script>fetch('/d', {integrity: '" + hash("x") + "'}).catch(e => console.log('fetch')); fetch('/e', {integrity: '" + hash("e") +
         "'}).then(r => r.text()).then(t => console.log(t))</script>");
  h.end();
  for (size_t i = 0; i < h.fetches.size(); ++i) {
    const std::string path = h.fetches[i].url.substr(19);
    h.respond(h.fetches[i].fetch, path.ends_with("css") ? "text/css" : "text/javascript",
              path == "/b.css" ? "body{background:#ff0000}" : path.ends_with("css") ? sheet : path.ends_with("js") ? script : path == "/e" ? "e" : "y");
  }
  h.settle();
  EXPECT(h.shows(0xabcdef) && !h.shows(0xff0000));
  const std::string said = h.said();
  for (const char* line : {"right|loaded", "refused", "module", "fetch", "|e"}) EXPECT(said.find(line) != std::string::npos);
  EXPECT_EQ(said.find("right"), said.rfind("right"));  // once
}

// ---- Frames ----

namespace {

// A document that the page has asked for, in a frame.
FetchId frameFetch(const Host& h, const std::string& url) {
  for (const StartFetch& f : h.fetches) {
    if (f.kind == FetchKind::Document && f.url == url) return f.fetch;
  }
  return 0;
}

struct WithScripts : Host {
  WithScripts() : Host({400, 300, 1}, true) {}
};

}  // namespace

TEST(frames_without_scripts) {
  Host h;
  h.load("<!DOCTYPE html><style>body{margin:0}iframe{border:0;display:block}</style>"
         "<iframe src=in width=100 height=80></iframe><iframe srcdoc='<body style=\"background:#123456\">' width=100 height=50></iframe>");
  EXPECT(!h.page.isComplete());
  const FetchId id = frameFetch(h, "https://example.com/dir/in");
  EXPECT(id != 0);
  EXPECT(h.shows(0x123456));
  h.respond(id, "text/html", "<!DOCTYPE html><style>body{margin:0}div{height:300px;background:#00ff00}#e{background:#ff0000}</style>"
                             "<div></div><div id=e></div><a href=/next>x</a>");
  h.settle();
  EXPECT(h.shows(0x00ff00));
  EXPECT(!h.shows(0xff0000));
  EXPECT(h.page.isComplete());
  // Scrolls by itself, and then what is around it.
  h.page.onPointer({PointerAction::Move, PointerButton::Left, 10, 10});
  h.page.onWheel({10, 10, 0, 400});
  h.settle();
  EXPECT(h.shows(0xff0000));
  EXPECT(!h.shows(0x00ff00));
  EXPECT_EQ(h.page.scrollY(), 0.f);
}

TEST(links_and_forms_in_frames) {
  Host h;
  h.load("<!DOCTYPE html><style>body{margin:0}iframe{border:0;display:block;width:200px;height:100px}</style>"
         "<div style='height:50px'></div><iframe src=in></iframe><iframe name=other src=two></iframe>");
  const std::string link = "<!DOCTYPE html><style>body{margin:0}a,input{display:block;height:20px;width:100px;margin:0;border:0;padding:0}</style>";
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
            link + "<a href=self>a</a><a href=there target=other>b</a><a href=top target=_top>c</a><a href=tab target=_blank>d</a><input id=t>");
  h.settle();
  h.click(10, 55);
  EXPECT(frameFetch(h, "https://example.com/dir/self") != 0);
  EXPECT(h.links.empty());
  h.click(10, 75);
  EXPECT(frameFetch(h, "https://example.com/dir/there") != 0);
  h.click(10, 95);
  EXPECT_EQ(h.links.size(), 1u);
  EXPECT_EQ(h.links.back(), "https://example.com/dir/top");
  EXPECT(h.lastTarget == LinkTarget::Current);
  h.click(10, 115);
  EXPECT_EQ(h.links.back(), "https://example.com/dir/tab");
  EXPECT(h.lastTarget == LinkTarget::NewTab);
  // The keyboard goes to where the click was.
  h.click(10, 135);
  EXPECT(h.takesText);
  const size_t before = h.glyphs();
  h.type("hello");
  EXPECT_EQ(h.glyphs(), before + 5);
  h.click(10, 10);
  EXPECT(!h.takesText);
}

TEST(tab_key_through_frames) {
  WithScripts h;
  h.load("<!DOCTYPE html><input id=a><iframe srcdoc='<input id=x><input id=y>'></iframe><input id=b><script>"
         "const at = () => { const e = document.activeElement; return e.contentDocument ? e.contentDocument.activeElement.id : e.id }</script>");
  std::string seen;
  for (int i = 0; i < 5; ++i) {
    h.key(Key::Tab);
    h.page.context()->runUrl("javascript:console.log(at())");
    seen += h.said();
  }
  EXPECT_EQ(seen, "axyba");
  for (int i = 0; i < 3; ++i) {
    h.key(Key::Tab, true);
    h.page.context()->runUrl("javascript:console.log(at())");
    seen += h.said();
  }
  EXPECT_EQ(seen, "axybabyx");
}

TEST(frames_and_scripts) {
  WithScripts h;
  h.load("<!DOCTYPE html><iframe id=f src=in onload=\"console.log('frame', this.contentDocument.body.firstChild.textContent)\"></iframe>"
         "<script>onload = () => console.log('page'); console.log(f.contentDocument.URL, frames.length)</script>");
  EXPECT_EQ(h.said(), "about:blank 1");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
            "<p>in</p><script>console.log(parent.document.URL, document.referrer, location.href)</script>");
  h.settle();
  EXPECT_EQ(h.said(), "https://example.com/dir/page https://example.com/dir/page https://example.com/dir/in|frame in|page");
  h.page.context()->runUrl("javascript:f.contentWindow.location = 'more'; void 0");
  h.settle();
  h.respond(frameFetch(h, "https://example.com/dir/more"), "text/plain", "some <text>");
  h.settle();
  EXPECT_EQ(h.said(), "frame some <text>");
  h.page.context()->runUrl("javascript:const w = f.contentWindow, d = f.contentDocument; f.remove(); console.log(w.closed, w.parent, d.body.textContent, length)");
  h.settle();
  EXPECT_EQ(h.said(), "true null some <text> 0");
  EXPECT(!h.removed.empty());
}

TEST(frames_made_by_scripts) {
  WithScripts h;
  h.load("<!DOCTYPE html><body><script>const e = document.createElement('iframe'); e.onload = () => console.log('loaded', e.contentDocument.URL);"
         "document.body.append(e); console.log(e.contentDocument.body.innerHTML === '', e.contentWindow.innerWidth);"
         "e.contentDocument.body.innerHTML = '<b>x</b>'</script>");
  EXPECT_EQ(h.said(), "true 300|loaded about:blank");
  h.page.context()->runUrl("javascript:e.contentDocument.open(); e.contentDocument.write('<script>parent.console.log(1 + 1)<\\/script>'); e.contentDocument.close()");
  h.settle();
  EXPECT_EQ(h.said(), "2|loaded about:blank");
  h.page.context()->runUrl("javascript:e.srcdoc = '<p id=q>'; e.srcdoc = '<p id=r>'; void 0");
  h.settle();
  EXPECT_EQ(h.said(), "loaded about:srcdoc");
  h.page.context()->runUrl("javascript:e.removeAttribute('srcdoc'); e.src = URL.createObjectURL(new Blob(['<i>blob</i>'], {type: 'text/html'})); e.onload = () => console.log(e.contentDocument.body.innerHTML); void 0");
  h.settle();
  EXPECT_EQ(h.said(), "<i>blob</i>");
  h.page.context()->runUrl("javascript:e.src = 'javascript:parent.console.log(document.URL.slice(0, 5), 7)'; void 0");
  h.settle();
  EXPECT(h.said().starts_with("blob: 7"));
}

TEST(sandboxed_frames) {
  WithScripts h;
  h.load("<!DOCTYPE html><script>onmessage = e => console.log(e.origin, e.data)</script>"
         "<iframe id=none sandbox srcdoc='<script>parent.postMessage(1, \"*\")</script>'></iframe>"
         "<iframe id=run sandbox=allow-scripts srcdoc='<script>let r = [origin]; for (const f of [() => parent.document, () => localStorage, () => document.cookie])"
         " try { f(); r.push(1) } catch (e) { r.push(e.name) } parent.postMessage(r.join(), \"*\")</script>'></iframe>"
         "<iframe id=same sandbox=allow-same-origin srcdoc='<p>seen</p><script>parent.postMessage(2, \"*\")</script>'></iframe>"
         "<iframe id=data src=\"data:text/html,<script>parent.postMessage(origin, '*')</script>\"></iframe>");
  EXPECT_EQ(h.said(), "null null,SecurityError,SecurityError,SecurityError|null null");
  h.page.context()->runUrl("javascript:console.log(run.contentDocument, none.contentDocument, data.contentDocument, same.contentDocument.body.textContent.slice(0, 4))");
  EXPECT_EQ(h.said(), "null null null seen");
  bool isOpaque = false;
  for (const AddDocument& d : h.documents) isOpaque |= d.isOpaque;
  EXPECT(isOpaque);
}

TEST(what_sandboxed_frames_must_not_do) {
  for (const bool isAllowed : {false, true}) {
    Host h;
    h.load(std::string("<!DOCTYPE html><style>body{margin:0}iframe{border:0;display:block;width:200px;height:200px}</style><iframe sandbox='") +
           (isAllowed ? "allow-forms allow-popups allow-popups-to-escape-sandbox allow-top-navigation" : "") + "' src=in></iframe>");
    EXPECT(h.fetches.back().isOpaque);
    h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
              "<!DOCTYPE html><style>body{margin:0}a,button{display:block;height:20px;width:100px;margin:0}</style>"
              "<a href=top target=_top>c</a><a href=tab target=_blank>d</a><form action=send><button>x</button></form>");
    h.settle();
    h.click(10, 10);
    h.click(10, 30);
    EXPECT_EQ(h.links.size(), isAllowed ? 2u : 0u);
    EXPECT_EQ(h.lastPolicy == url::ReferrerPolicy::NoReferrer, isAllowed);
    h.click(10, 50);
    EXPECT_EQ(frameFetch(h, "https://example.com/dir/send?") != 0, isAllowed);
  }
}

TEST(pages_with_a_sandbox_in_their_policy) {
  WithScripts h;
  h.page.onResponseStart({0, "https://example.com/", 200, "text/html", "utf-8", "", {{"Content-Security-Policy", "sandbox allow-scripts"}}});
  h.send("<script>try { localStorage } catch (e) { console.log(origin, e.name) }</script>");
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "null SecurityError");
}

TEST(frames_and_policies) {
  WithScripts h;
  h.page.onResponseStart({0, "https://example.com/", 200, "text/html", "utf-8", "",
                          {{"Content-Security-Policy", "frame-src 'self'; script-src 'nonce-a'"}}});
  h.send("<!DOCTYPE html><script nonce=a>document.addEventListener('securitypolicyviolation', e => console.log(e.violatedDirective, e.blockedURI))</script>"
         "<iframe src='data:text/html,x'></iframe><iframe src=ok></iframe>"
         "<iframe srcdoc='<script>parent.console.log(1)</script><script nonce=a>parent.console.log(2)</script>'></iframe>");
  h.end();
  h.settle();
  EXPECT(frameFetch(h, "https://example.com/ok") != 0);
  const std::string said = h.said();
  EXPECT(said.find("frame-src data") != std::string::npos);
  // What is written into the page is as limited as the page.
  EXPECT(said.find("|2") != std::string::npos);
  EXPECT(said.find("|1") == std::string::npos);
}

TEST(frames_of_other_sites_are_not_loaded) {
  WithScripts h;
  h.load("<!DOCTYPE html><iframe id=f src='https://other.test/x' onload='console.log(f.contentDocument)'></iframe>");
  EXPECT(h.fetches.empty());
  EXPECT_EQ(h.said(), "null");
  EXPECT(h.glyphs() > 20);
  EXPECT(h.page.isComplete());
}

TEST(frames_within_themselves) {
  Host h;
  h.load("<iframe src=page></iframe>");
  for (size_t i = 0; i < h.fetches.size() && i < 50; ++i) {
    h.respond(static_cast<FetchId>(i + 1), "text/html", "<iframe src=page></iframe><iframe src=page></iframe>");
    h.settle();
  }
  EXPECT(h.fetches.size() < 5);
  EXPECT(h.page.isComplete());
}

TEST(frames_that_vanish_while_they_run) {
  WithScripts h;
  h.load("<!DOCTYPE html><body><script>function gone() { f.remove(); console.log('gone') }</script>"
         "<iframe id=f srcdoc='<iframe srcdoc=\"<script>parent.parent.gone(); console.log(String(parent), 5)</script>\"></iframe>'></iframe>");
  EXPECT(h.said().starts_with("gone"));
  h.page.context()->runUrl("javascript:for (let i = 0; i < 600; ++i) document.body.append(document.createElement('iframe')); console.log(length)");
  EXPECT_EQ(h.said(), "500");
  h.page.context()->runUrl("javascript:document.body.textContent = ''; console.log(length)");
  h.settle();
  EXPECT_EQ(h.said(), "0");
}

TEST(images_in_frames) {
  Host h;
  h.load("<!DOCTYPE html><iframe src=in></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html", "<img src=a.png>");
  h.settle();
  EXPECT_EQ(h.fetches.back().url, "https://example.com/dir/a.png");
  EXPECT(h.fetches.back().document != 0);
  h.respond(h.fetches.back().fetch, "image/png", "png");
  h.settle();
  h.finishImage(h.decodes.back().first, 4, 4);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));  // while loading, layouts are apart
  h.settle();
  EXPECT_EQ(h.uploads.size(), 1u);
}

TEST(text_from_javascript_urls) {
  WithScripts h;
  h.load("<!DOCTYPE html><iframe id=f src=\"javascript:'<b>' + 1 + '</b>'\"></iframe><iframe id=g src='javascript:void 0'></iframe>");
  h.page.context()->runUrl("javascript:console.log(f.contentDocument.body.innerHTML, g.contentDocument.body.innerHTML === '')");
  h.settle();
  EXPECT_EQ(h.said(), "<b>1</b> true");
  // Going back is for the whole page, which a frame must not take away.
  h.page.context()->runUrl("javascript:f.contentWindow.history.back(); void 0");
  h.settle();
  EXPECT(!h.said().starts_with("go"));
  h.page.context()->runUrl("javascript:f.contentWindow.location.reload(); void 0");
  h.settle();
  EXPECT(h.page.isComplete());
}

TEST(document_open_while_a_frame_loads) {
  // The event of a frame must not follow from its own handler for ever.
  WithScripts h;
  h.load("<!DOCTYPE html><script>let n = 0; function fill(f) { const d = f.contentDocument; d.open(); d.write('<p>' + ++n); d.close() }</script>"
         "<iframe id=f src=about:blank onload=fill(this)></iframe>");
  h.settle();
  h.page.context()->runUrl("javascript:console.log(n, f.contentDocument.body.innerHTML)");
  EXPECT_EQ(h.said(), "1 <p>1</p>");
  EXPECT(h.page.isComplete());
}

TEST(nothing_loads_within_templates) {
  WithScripts h;
  h.load("<!DOCTYPE html><template id=t><img src=a.png onerror=console.log(1)></template>"
         "<script>t.content.append(Object.assign(document.createElement('div'), {innerHTML: '<img src=b.png>'}))</script>");
  h.settle();
  EXPECT(h.fetches.empty());
  EXPECT_EQ(h.said(), "");
  h.page.context()->runUrl("javascript:document.body.append(t.content)");
  h.settle();
  EXPECT_EQ(h.fetches.size(), 2u);
}

TEST(blob_urls) {
  const std::string body =
      "document.addEventListener('securitypolicyviolation', e => console.log(e.violatedDirective, e.blockedURI, e.sourceFile));"
      "const add = (tag, text) => { const e = document.createElement(tag); e.src = URL.createObjectURL(new Blob([text])); document.head.append(e) };"
      "add('script', 'console.log(\"ran\")'); add('img', 'picture')</script>";
  WithScripts open;
  open.load("<!DOCTYPE html><script>" + body);
  open.settle();
  EXPECT_EQ(open.said(), "ran");
  EXPECT_EQ(open.decodes.size(), 1u);

  WithScripts closed;
  closed.page.onResponseStart({0, "https://example.com/", 200, "text/html", "utf-8", "",
                               {{"Content-Security-Policy", "script-src 'self' 'nonce-a'; img-src 'self'"}}});
  closed.send("<!DOCTYPE html><script nonce=a>" + body);
  closed.end();
  closed.settle();
  const std::string said = closed.said();
  EXPECT(said.find("script-src-elem blob") != std::string::npos);
  EXPECT(said.find("img-src blob") != std::string::npos);
  EXPECT(said.find("ran") == std::string::npos);
  EXPECT(closed.decodes.empty());
}

TEST(a_forbidden_base) {
  WithScripts h;
  h.page.onResponseStart({0, "https://example.com/dir/", 200, "text/html", "utf-8", "", {{"Content-Security-Policy", "base-uri 'self'"}}});
  h.send("<!DOCTYPE html><base href=https://evil.test/><base href=/other/><script>console.log(document.baseURI)</script><script src=a.js></script>");
  h.end();
  h.settle();
  EXPECT(h.said().find("https://example.com/dir/") != std::string::npos);
  EXPECT_EQ(h.fetches.back().url, "https://example.com/dir/a.js");
}

TEST(scripts_that_swallowed_markup) {
  // Someone left a tag open, so that the nonce of the next script became theirs.
  Guarded g("script-src 'nonce-n'");
  g.body("<!DOCTYPE html><script x='<script' nonce=n>console.log(1)</script><script <link nonce=n>console.log(2)</script>"
         "<script a=1 nonce=n a=2>console.log(3)</script><p a a></p><script a=1 nonce=n>console.log(4)</script>");
  const std::string said = g.h.said();
  for (const char* no : {"1", "2", "3"}) EXPECT(("|" + said + "|").find("|" + std::string(no) + "|") == std::string::npos);
  EXPECT(("|" + said + "|").find("|4|") != std::string::npos);
}

TEST(sending_a_form_twice) {
  WithScripts h;
  h.load("<!DOCTYPE html><iframe name=a></iframe><iframe name=b></iframe><form id=f target=a action=x><input name=n value=1><input id=s type=submit></form>");
  h.page.context()->runUrl("javascript:f.onclick = () => { f.submit(); f.target = 'b' }; s.click(); void 0");
  h.settle();
  EXPECT_EQ(h.fetches.size(), 1u);
  EXPECT_EQ(h.fetches.back().url, "https://example.com/dir/x?n=1");
}

// ---- Fonts of pages ----

namespace {

// H is half as wide as the text is high, and has a hundred units on its left.
std::string fontFile(const char* name) {
  std::ifstream in(std::string(TWB_FONT_DIR "/") + name, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string widthOf(WithScripts& h, const std::string& id) {
  h.page.context()->runUrl("javascript:console.log(document.getElementById('" + id + "').getBoundingClientRect().width); void 0");
  h.settle();
  return h.said();
}

}  // namespace

TEST(fonts_of_the_page) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>@font-face{font-family:Own;src:url(own.xyz) format('new'),url(own.woff2) format('woff2')}"
         "@font-face{font-family:Unused;src:url(unused.ttf)} span{font:100px Own}</style><span id=s>HH</span>"
         "<script>onload=()=>console.log('load'); document.fonts.ready.then(()=>console.log('ready '+document.fonts.status))</script>");
  EXPECT_EQ(h.fetches.size(), 1u);
  EXPECT_EQ(h.fetches.at(0).url, "https://example.com/dir/own.woff2");
  EXPECT(h.fetches.at(0).kind == FetchKind::Font);
  EXPECT(h.glyphs() == 2);  // with another font in the meantime
  EXPECT_EQ(h.said(), "");
  EXPECT(widthOf(h, "s") != "100");
  h.respond(1, "font/woff2", fontFile("variable.woff2"));
  h.settle();
  EXPECT_EQ(h.said(), "ready loaded|load");
  EXPECT_EQ(widthOf(h, "s"), "100");
}

TEST(fonts_that_do_not_load) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>@font-face{font-family:Own;src:url(a.ttf),url(b.ttf),url(c.ttf)} span{font:100px Own}</style><span id=s>HH</span>"
         "<script>document.fonts.onloadingerror=e=>console.log('error '+e.fontfaces.length); onload=()=>console.log('load')</script>");
  h.respond(1, "text/html", "missing", 404);
  h.settle();
  h.respond(2, "font/ttf", "this is no font at all");
  h.settle();
  EXPECT_EQ(h.fetches.size(), 3u);
  h.page.onResponseEnd({3, "refused"});
  h.settle();
  EXPECT_EQ(h.fetches.size(), 3u);
  const std::string said = h.said();
  EXPECT(said == "load|error 1" || said == "error 1|load");
}

TEST(fonts_for_some_characters) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>@font-face{font-family:Own;src:url(a.ttf);unicode-range:U+41-5A}"
         "@font-face{font-family:Own;src:url(b.ttf);unicode-range:u+4??} span{font:100px Own}</style><span id=s>abc</span>");
  EXPECT_EQ(h.fetches.size(), 0u);
  h.page.context()->runUrl("javascript:document.getElementById('s').textContent = 'aHa'; void 0");
  h.settle();
  EXPECT_EQ(h.fetches.size(), 1u);
  EXPECT_EQ(h.fetches.at(0).url, "https://example.com/dir/a.ttf");
}

TEST(fonts_within_urls_and_by_scripts) {
  WithScripts h;
  const std::string file = fontFile("variable.ttf");
  std::string escaped, bytes;
  for (const char c : file) {
    char buffer[8];
    std::snprintf(buffer, sizeof buffer, "%%%02x", static_cast<unsigned char>(c));
    escaped += buffer;
    bytes += std::to_string(static_cast<unsigned char>(c)) + ",";
  }
  h.load("<!DOCTYPE html><style>@font-face{font-family:Own;font-weight:100 900;src:url(data:font/ttf," + escaped + ")} span{font:100px Own}"
         "#b{font-weight:900} #c{font-family:Made}</style><span id=a>H</span><span id=b>H</span><span id=c>HH</span>"
         "<script>const f = new FontFace('Made', new Uint8Array([" + bytes + "]), {sizeAdjust: '200%'}); document.fonts.add(f);"
         "f.loaded.then(x => console.log(x === f, f.status, document.fonts.size, document.fonts.check('10px Made', 'H')));"
         "new FontFace('Bad', new ArrayBuffer(9)).loaded.catch(e => console.log(e.name)); </script>");
  EXPECT_EQ(h.fetches.size(), 0u);
  EXPECT_EQ(h.said(), "true loaded 2 true|SyntaxError");
  EXPECT_EQ(widthOf(h, "a"), "50");
  EXPECT_EQ(widthOf(h, "b"), "70");
  EXPECT_EQ(widthOf(h, "c"), "200");
}

TEST(policies_for_fonts) {
  WithScripts h;
  h.load("<!DOCTYPE html><meta http-equiv=content-security-policy content=\"font-src 'self'\">"
         "<style>@font-face{font-family:Own;src:url(https://other.org/a.ttf),url(b.ttf)} span{font:100px Own}</style><span>H</span>");
  EXPECT_EQ(h.fetches.size(), 1u);
  EXPECT_EQ(h.fetches.at(0).url, "https://example.com/dir/b.ttf");
}

TEST(descriptors_of_fonts) {
  WithScripts h;
  h.load("<!DOCTYPE html><script>const show = (d) => { try { const f = new FontFace('a', 'url(x)', d);"
         "f.loaded.catch(() => 0); console.log(f.status == 'error' ? 'error' : Object.keys(d).map(k => f[k]).join(' ')) } catch (e) { console.log(e.name) } };"
         "show({weight: '100 bold', style: 'oblique 10deg', unicodeRange: 'u+4??,U+0-0'}); show({weight: '0'}); show({ascentOverride: '-1%'});"
         "show({display: 'swap', lineGapOverride: '50%'}); show({unicodeRange: 'U+110000'})</script>");
  EXPECT_EQ(h.said(), "100 bold oblique 10deg U+400-4FF, U+0|error|error|swap 50%|error");
}

TEST(transitions_and_animations) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>#a{width:100px;transition:width 1000s -500s linear} @keyframes k{to{opacity:0}}"
         "#b{opacity:.5} .run{animation:k 1000s -500s linear} .short{animation:k 1ms}</style><div id=a></div><div id=b></div>"
         "<script>const css = (e, p) => getComputedStyle(e)[p];"
         "css(a, 'width'); a.style.width = '200px'; console.log(css(a, 'width').slice(0, 3), a.getAnimations()[0].transitionProperty);"
         "for (const t of ['transitionrun', 'transitioncancel']) a.addEventListener(t, e => console.log(t, e.propertyName));"
         "for (const t of ['animationstart', 'animationend']) b.addEventListener(t, e => console.log(t, e.animationName));"
         "b.className = 'run'; console.log(css(b, 'opacity').slice(0, 4))</script>");
  EXPECT_EQ(h.said(), "150 width|0.25|transitionrun width|animationstart k");
  h.element("a").setAttribute(Atom("style"), "display:none");
  std::this_thread::sleep_for(std::chrono::milliseconds(60));  // no layouts in quick succession
  h.settle();
  EXPECT_EQ(h.said(), "transitioncancel width");
}

// Scripts may do anything while they are told about animations.
TEST(scripts_in_the_middle_of_animations) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>@keyframes k{to{opacity:0}} div{animation:k 1ms}</style><div id=a></div><div id=b></div><div id=c></div>"
         "<script>const one = a, all = [a, b, c].flatMap(e => e.getAnimations());"
         "for (const x of all) { x.ready.then(() => { one.remove(); c.animate({opacity: [0, 1]}, 1); b.append(c); console.log('ready') });"
         "x.finished.then(() => console.log('finished'), e => console.log(e.name)) }"
         "one.animate([{color: 'red'}, {color: 'blue'}], {duration: 1}).onfinish = () => { document.body.innerHTML = ''; console.log('gone') }</script>");
  for (int i = 0; i < 5; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    h.wantsFrame = true;
    h.settle();
  }
  EXPECT_EQ(h.said(), "ready|ready|ready|AbortError|AbortError|finished|gone");
}

TEST(wheels_and_scripts_scroll_elements) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>body{margin:0;height:2000px}#s{height:100px;overflow:auto}#s div{height:150px}</style><div id=s><div></div><p id=p>x</p></div>"
         "<script>s.onscroll = () => console.log('s', s.scrollTop); document.onscroll = () => console.log('page', scrollY)</script>");
  bindings::Client& client = h.page.context()->client();
  h.page.onPointer({PointerAction::Move, PointerButton::None, 10, 10});
  h.page.onWheel({10, 10, 0, 30});
  h.settle();
  EXPECT_EQ(h.said(), "s 30");
  h.page.onWheel({10, 10, 0, 900});
  h.settle();
  EXPECT(h.said().starts_with("s "));
  h.page.onWheel({10, 10, 0, 40});  // at its end, so the page moves
  h.settle();
  EXPECT_EQ(h.said(), "page 40");
  // Where it was is kept by the next layout.
  const float at = client.scrollPosition(h.element("s")).second;
  EXPECT(at > 0);
  h.element("p").setAttribute(Atom("style"), "color:red");
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  h.settle();
  EXPECT_EQ(client.scrollPosition(h.element("s")).second, at);
  client.scrollTo(h.element("s"), 0, 0);
  client.scrollIntoView(h.element("p"), bindings::ScrollTo::Nearest, bindings::ScrollTo::Nearest);
  EXPECT(client.scrollPosition(h.element("s")).second > 0);
}

TEST(scripts_draw_on_canvases) {
  WithScripts h;
  h.load("<!DOCTYPE html><canvas id=c width=20 height=10></canvas><script>"
         "const x = c.getContext('2d'), at = (px, py) => x.getImageData(px, py, 1, 1).data.join();"
         "x.fillStyle = 'red'; x.fillRect(0, 0, 10, 10); console.log(at(3, 3), at(12, 3));"
         "x.filter = 'invert(1)'; x.fillRect(10, 0, 10, 10); x.filter = 'none'; console.log(at(15, 5));"
         "const d = structuredClone(x.getImageData(0, 0, 2, 1)); console.log(d instanceof ImageData, d.data[0], d.width);"
         "x.globalCompositeOperation = 'destination-out'; x.fillRect(0, 0, 1, 1); console.log(at(0, 0), at(9, 9));"
         "const o = new OffscreenCanvas(4, 4); o.getContext('2d').fillRect(0, 0, 4, 4);"
         "x.globalCompositeOperation = 'source-over'; x.drawImage(o, 8, 0); console.log(at(8, 0), at(12, 0));"
         "x.font = '1px serif'; x.font = 'nonsense'; console.log(x.font, c.toDataURL().slice(0, 22));"
         "c.width = 5; console.log(at(0, 0), x.font)</script>");
  EXPECT_EQ(h.said(), "255,0,0,255 0,0,0,0|0,255,255,255|true 255 2|0,0,0,0 255,0,0,255|0,0,0,255 0,255,255,255|"
                      "1px serif data:image/png;base64,|0,0,0,0 10px sans-serif");
}
TEST(old_names_of_animation_events) {
  WithScripts h;
  h.load("<!DOCTYPE html><style>@keyframes k{to{opacity:0}} div{animation:k 1000s}</style><div id=a></div><div id=b></div><script>"
         "a.addEventListener('webkitAnimationStart', e => console.log(e.type)); b.onanimationstart = e => console.log(e.type);"
         "b.onwebkitanimationstart = () => console.log('not both')</script>");
  h.settle();
  EXPECT_EQ(h.said(), "webkitAnimationStart|animationstart");
}
TEST(scripts_change_stylesheets) {
  WithScripts h;
  h.load("<!DOCTYPE html><style id=s>p{color:red}</style><link id=l rel=stylesheet href='data:text/css,p{width:7px}' onload='console.log(1, sheet.cssRules.length)'>"
         "<p id=p>x</p><script>const color = () => getComputedStyle(p).color, sheet = document.styleSheets[0];"
         "console.log(document.styleSheets.length, sheet === s.sheet, sheet.cssRules[0] === sheet.cssRules[0], color())</script>");
  EXPECT_EQ(h.said(), "2 true true rgb(255, 0, 0)|1 1");
  const auto run = [&](const std::string& code) {
    h.page.context()->runUrl("javascript:void(()=>{" + code + "})()");
    return h.said();
  };
  EXPECT_EQ(run("sheet.insertRule('p{color:lime}', 1); console.log(color())"), "rgb(0, 255, 0)");
  EXPECT_EQ(run("sheet.cssRules[1].style.color = 'blue'; console.log(color(), sheet.cssRules[1].cssText)"), "rgb(0, 0, 255) p { color: blue; }");
  EXPECT_EQ(run("sheet.disabled = true; console.log(color())"), "rgb(0, 0, 0)");
  EXPECT_EQ(run("const c = new CSSStyleSheet; c.replaceSync('p{color:teal}'); document.adoptedStyleSheets.push(c); console.log(color())"), "rgb(0, 128, 128)");
  EXPECT_EQ(run("s.textContent = 'p{top:0}'; console.log(s.sheet !== sheet, sheet.ownerNode, s.sheet.cssRules.length)"), "true null 1");
}

TEST(svg_files_are_images) {
  ScriptHost h;
  h.load("<!DOCTYPE html><style>body{margin:0}img{display:block}#b{height:50px}</style><img id=a src=a.svg><img id=b src=b.svg><img id=c src=c.svg>"
         "<script>onload = () => { for (const i of document.images) { const r = i.getBoundingClientRect(); console.log(i.naturalWidth, i.naturalHeight, r.width, r.height); } }</script>");
  EXPECT_EQ(h.fetches.size(), size_t{3});
  h.respond(1, "image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg' width='40' height='30'><rect width='40' height='30' fill='#123456'/></svg>");
  h.respond(2, "image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 4 2'><script>console.log('never')</script></svg>");
  h.respond(3, "image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg'>");  // not closed
  h.settle();
  EXPECT_EQ(h.decodes.size(), size_t{0});
  EXPECT_EQ(h.said(), "40 30 40 30|300 150 100 50|0 0 0 0");
}

TEST(documents_that_are_svg) {
  ScriptHost h;
  h.start("https://example.com/a.svg", "image/svg+xml");
  h.send("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'><rect id='r' width='5' height='10'/>"
         "<script>const b = document.getElementById('r').getBoundingClientRect(); console.log(b.width > 50, b.height &gt; 50, document.contentType)</script></svg>");
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "true true image/svg+xml");
}

TEST(places_of_svg_elements) {
  ScriptHost h;
  h.load("<!DOCTYPE html><style>body{margin:0}svg{display:block;margin:10px 0 0 20px}</style>"
         "<svg id=s width=200 height=100 viewBox='0 0 100 50'><g id=g transform='translate(5 5)'><rect id=r x=1 y=2 width=10 height=20 stroke=red /></g>"
         "<path id=p d='M0 0H30V40' fill=none /></svg><span id=i style='display:inline-block;width:20px;height:10px;transform:scale(2)'></span>"
         "<script>onload = () => { for (const e of document.querySelectorAll('[id]')) globalThis[e.id] = e;"
         "const box = (b) => [b.x, b.y, b.width, b.height].join(), matrix = (m) => [m.a, m.b, m.c, m.d, m.e, m.f].join();"
         "console.log(box(r.getBBox())); console.log(box(g.getBBox())); console.log(matrix(r.getCTM())); console.log(matrix(r.getScreenCTM()));"
         "console.log(p.getTotalLength(), p.getPointAtLength(35).y, p.isPointInFill(new DOMPoint(29, 5)));"
         "console.log(document.elementFromPoint(20 + 2 * 7, 10 + 2 * 9).id, document.elementFromPoint(20 + 2 * 29, 10 + 2 * 5).id);"
         "console.log(i.getBoundingClientRect().width) }</script>");
  h.settle();
  EXPECT_EQ(h.said(), "1,2,10,20|1,2,10,20|2,0,0,2,10,10|2,0,0,2,30,20|70 5 true|r s|40");
}

TEST(links_in_svg) {
  Host h;
  h.load("<style>*{margin:0}svg{display:block}</style><svg width=100 height=100><a href=one><rect width=100 height=50 /></a>"
         "<a xlink:href='#two' target=_blank><rect y=50 width=50 height=50 /></a><a><rect x=50 y=50 width=50 height=50 /></a></svg>");
  h.click(10, 10);
  EXPECT_EQ(h.links.size(), size_t{1});
  EXPECT_EQ(h.links.at(0), "https://example.com/dir/one");
  EXPECT(h.cursor == Cursor::Pointer);
  h.click(70, 70);
  EXPECT_EQ(h.links.size(), size_t{1});
  h.click(10, 70);
  EXPECT(h.links.size() == 2 && h.lastTarget == LinkTarget::NewTab);
}

TEST(icons_from_another_file) {
  ScriptHost h;
  h.load("<!DOCTYPE html><style>body{margin:0}svg{display:block;color:#123456}</style><svg id=a width=20 height=20><use href='icons.svg#one'/></svg>"
         "<svg width=20 height=20><use xlink:href='icons.svg#two'/></svg><svg width=20 height=20><use href='https://other.org/icons.svg#one'/><use href='data:image/svg+xml,x#y'/></svg>"
         "<script>onload = () => { const u = document.querySelectorAll('use'); const b = u[0].getBBox(); console.log(b.x, b.width, u[1].getBBox().height);"
         "console.log(document.elementFromPoint(5, 5) === u[0], document.elementFromPoint(18, 18).id) }</script>");
  EXPECT_EQ(h.fetches.size(), size_t{2});  // the network process refuses the other origin
  EXPECT(h.fetches[0].mode == RequestMode::SameOrigin && h.fetches[1].mode == RequestMode::SameOrigin);
  h.respond(1, "image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg'><style>.g{fill:url(#g)}</style><linearGradient id='g'><stop stop-color='red'/></linearGradient>"
            "<symbol id='one' viewBox='0 0 10 10'><path class='g' d='M1 1H8V8H1z'/></symbol><rect id='r' width='3' height='7'/><g id='two'><use href='#r'/></g>"
            "<script>console.log('never')</script></svg>");
  h.respond(2, "image/svg+xml", "<svg/>");
  h.settle();
  EXPECT_EQ(h.said(), "2 14 7|true a");
}

TEST(noscript_and_names_that_scripts_take) {
  ScriptHost h;
  h.load("<style>noscript,noscript *{display:block!important}#a{color:red}@media(scripting){#a{color:lime}}@media(scripting:none){#a{color:blue}}</style>"
         "<noscript id=n>text</noscript><p id=a></p><script id=DATA type=text/plain>1</script>"
         "<script>'use strict'; console.log(typeof DATA, n.getBoundingClientRect().height, getComputedStyle(a).color); window.DATA = 2; console.log(DATA, delete window.DATA, typeof DATA)</script>");
  h.settle();
  EXPECT_EQ(h.said(), "object 0 rgb(0, 255, 0)|2 true object");
}

TEST(watching_what_can_be_seen) {
  ScriptHost h;
  const auto wait = [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    h.settle();
  };
  h.load("<style>body{margin:0}</style><div id=a style='height:100px'></div><div style='height:5000px'></div><div id=b style='height:100px'></div>"
         "<div id=s style='height:50px;overflow:hidden'><div id=in style='height:100px'></div></div>"
         "<script>const o = new IntersectionObserver((all, me) => { for (const e of all) console.log(e.target.id, e.isIntersecting, e.intersectionRatio, me === o) },"
         " {threshold: [0.5, 0], rootMargin: '10px 5%'});"
         "console.log(o.rootMargin, o.thresholds.join(), o.root);"
         "o.observe(a); o.observe(b);"
         "const p = new IntersectionObserver(all => console.log('in s', all[0].isIntersecting, all[0].intersectionRect.height, all[0].rootBounds.height), {root: s});"
         "p.observe(document.getElementById('in'));"
         "try { new IntersectionObserver(() => {}, {rootMargin: '1em'}) } catch (e) { console.log(e.name) }"
         "try { new IntersectionObserver(() => {}, {threshold: 2}) } catch (e) { console.log(e.name) }</script>");
  wait();
  EXPECT_EQ(h.said(), "10px 5% 10px 5% 0,0.5 null|SyntaxError|RangeError|a true 1 true|b false 0 true|in s true 50 50");
  h.page.onKey({Key::End});
  wait();
  wait();
  EXPECT_EQ(h.said(), "a false 0 true|b true 1 true");
}

TEST(watching_sizes) {
  ScriptHost h;
  const auto wait = [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    h.settle();
  };
  h.load("<div id=a style='width:100px;height:20px;padding:5px;border:1px solid'></div><div id=b style='width:10px;height:10px'></div>"
         "<script>const o = new ResizeObserver(all => { for (const e of all) { const r = e.contentRect, x = e.borderBoxSize[0];"
         " console.log(e.target.id, r.x, r.width, r.height, x.inlineSize, x.blockSize); } b.style.width = a.offsetWidth + 'px'; });"
         "o.observe(a); o.observe(b);"
         "onkeydown = e => { if (e.key === 'End') o.disconnect(); a.style.width = e.key === 'End' ? '70px' : '50px' }</script>");
  wait();
  wait();
  // What a handler changes at the same depth comes with a later frame.
  EXPECT_EQ(h.said(), "a 5 100 20 112 32|b 0 10 10 10 10|b 0 112 10 112 10");
  h.page.onKey({Key::Home});
  wait();
  wait();
  EXPECT_EQ(h.said(), "a 5 50 20 62 32|b 0 62 10 62 10");
  h.page.onKey({Key::End});
  wait();
  EXPECT(h.said().find("got late") == std::string::npos);
}

TEST(images_that_move) {
  Host h;
  const auto frame = [&](uint32_t index, uint32_t plays) {
    h.page.onImageDecoded({h.decodes[0].first, 9, 9, SharedBlob::create(std::vector<uint8_t>(9 * 9 * 4)), index, 20, plays});
  };
  const auto wait = [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    h.settle();
  };
  h.load("<img src=a.gif><div style='height:5000px'>");
  h.respond(1, "image/gif", "GIF");
  frame(0, 2);
  h.page.resize({400, 300, 1});
  h.settle();
  EXPECT_EQ(h.uploads.size(), size_t{1});
  EXPECT_EQ(h.framesAsked.size(), size_t{1});
  // They take turns, and one is asked for once the last was shown.
  frame(1, 2);
  wait();
  EXPECT_EQ(h.uploads.size(), size_t{2});
  EXPECT_EQ(h.framesAsked.size(), size_t{2});
  frame(0, 2);  // for the second time
  wait();
  EXPECT_EQ(h.uploads.size(), size_t{3});
  // Out of sight it stands still.
  frame(1, 2);
  h.page.onKey({Key::End});
  wait();
  const size_t asked = h.framesAsked.size();
  wait();
  EXPECT_EQ(h.framesAsked.size(), asked);
  h.page.onKey({Key::Home});
  wait();
  EXPECT_EQ(h.uploads.size(), size_t{4});
  EXPECT_EQ(h.closed.size(), size_t{0});
  frame(0, 2);  // It has been shown twice now.
  wait();
  EXPECT_EQ(h.uploads.size(), size_t{4});
  EXPECT_EQ(h.closed.size(), size_t{1});
}

TEST(shadow_trees_are_shown) {
  ScriptHost h;
  const auto wait = [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    h.settle();
  };
  h.load("<style>p { height: 90px } b { display: block; height: 7px }</style><body style='margin: 0'><div id=h><template shadowrootmode=open><style>p { height: 20px; margin: 0 }"
         ":host { display: block; width: 50px } ::slotted(b) { height: 30px !important }</style><p id=p></p><slot></slot></template><b id=b></b></div>"
         "<script>const r = h.shadowRoot; console.log(h.offsetHeight, h.offsetWidth, r.getElementById('p').offsetHeight, b.offsetTop, getComputedStyle(b).height)</script>");
  wait();
  EXPECT_EQ(h.said(), "50 50 20 20 30px");
}

TEST(styles_of_a_frame_are_its_own) {
  ScriptHost h;
  h.load("<iframe id=f srcdoc='<style>p{width:7px}</style><p>'></iframe><script>onload = () => { const p = f.contentDocument.querySelector('p'); console.log(getComputedStyle(p).width) }</script>");
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  h.settle();
  EXPECT_EQ(h.said(), "7px");
}

// ---- Workers ----

namespace {
// A page that has started a worker with this script, from a file.
void startWorker(Host& h, const std::string& page, const std::string& script, const std::string& type = "text/javascript") {
  h.load("<script>" + page + "</script>");
  if (h.waitForFetches(1)) h.respond(static_cast<FetchId>(h.fetches.size()), type, script);
}
// The same without a file, for several lines.
std::string blobWorker(const std::string& script) {
  return "var w = new Worker(URL.createObjectURL(new Blob([`" + script + "`]))); w.onmessage = e => console.log(e.data); w.onerror = e => console.log('error ' + e.message);";
}
}  // namespace

TEST(worker_answers) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js#x', {name: 'me'}); w.onmessage = e => console.log(JSON.stringify(e.data)); w.postMessage({a: [1, 2]});",
              "onmessage = e => postMessage({got: e.data, name, at: location.href, w: typeof window, d: typeof document, self: self === globalThis,"
              " kind: self.constructor.name, is: self instanceof WorkerGlobalScope, s: isSecureContext, o: origin});");
  EXPECT_EQ(h.fetches.at(0).url, "https://example.com/dir/w.js");
  EXPECT(h.fetches.at(0).kind == FetchKind::Worker && h.fetches.at(0).frame == 1);
  EXPECT_EQ(h.hear(1), R"({"got":{"a":[1,2]},"name":"me","at":"https://example.com/dir/w.js#x","w":"undefined","d":"undefined","self":true,)"
                       R"("kind":"DedicatedWorkerGlobalScope","is":true,"s":true,"o":"https://example.com"})");
}

TEST(worker_needs_a_script) {
  {
    Host h({400, 300, 1}, true);
    startWorker(h, "var w = new Worker('w.js'); w.onerror = e => console.log(e.type, e.constructor.name);", "postMessage(1)", "text/html");
    EXPECT(h.hear(2).ends_with("error Event"));
    EXPECT(h.removed == std::vector<DocumentId>{1});
  }
  Host h({400, 300, 1}, true);
  h.load("<script>for (const u of ['https://other.example/w.js', 'https://:x']) { try { new Worker(u).onerror = () => console.log('error'); } catch (e) { console.log(e.name) } }"
         "try { new Worker('x', {type: 'x'}) } catch (e) { console.log(e.name) }</script>");
  EXPECT_EQ(h.hear(3), "SyntaxError|TypeError|error");
  EXPECT(h.fetches.empty());
}

TEST(worker_errors_come_to_the_page) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js'); w.onerror = e => { console.log(e.message, e.filename, e.lineno); e.preventDefault() }; w.postMessage(1); w.postMessage(2);",
              "onerror = m => m.includes('quiet');\nonmessage = e => {\n if (e.data == 1) throw Error('quiet');\n throw Error('loud') };");
  EXPECT_EQ(h.hear(2), "Uncaught Error: loud https://example.com/dir/w.js 4|error: Uncaught Error: loud\n    at onmessage (https://example.com/dir/w.js:4:8)");
}

TEST(worker_can_be_ended) {
  Host h({400, 300, 1}, true);
  h.load("<script>" + blobWorker("postMessage('there'); for (;;);") + "</script>");
  EXPECT_EQ(h.hear(1), "there");
  h.page.context()->runUrl("javascript:w.terminate(); w.postMessage(1);" + blobWorker("onmessage = () => { postMessage('a'); close(); postMessage('b'); setTimeout(() => postMessage('c')) }") + "w.postMessage(1); w.postMessage(2); void 0");
  EXPECT_EQ(h.hear(2), "a|b");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(h.hear(0), "");
}

// Also while it does something that never ends, or waits.
TEST(worker_goes_with_the_page) {
  for (const char* script : {"postMessage(1); for (;;);", "postMessage(1); (function f() { Promise.resolve().then(f) })();", "postMessage(1); importScripts('https://example.com/x.js')",
                             "new Worker(URL.createObjectURL(new Blob(['postMessage(1); for (;;);']))).onmessage = e => postMessage(1)"}) {
    Host h({400, 300, 1}, true);
    h.load("<script>" + blobWorker(script) + "</script>");
    EXPECT_EQ(h.hear(1), "1");
  }
}

TEST(worker_imports_scripts) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js'); w.onmessage = e => console.log(e.data);",
              "try { importScripts('a.js', 'https://cdn.example/b.js'); postMessage(a + b); importScripts('c.js') } catch (e) { postMessage(e.name) }");
  EXPECT(h.waitForFetches(2));
  EXPECT_EQ(h.fetches.at(1).url, "https://example.com/dir/a.js");
  EXPECT(h.fetches.at(1).document == 1 && h.fetches.at(1).kind == FetchKind::Script);
  h.respond(2, "text/javascript", "var a = 1;");
  EXPECT(h.waitForFetches(3));
  h.respond(3, "text/javascript", "var b = 2;");
  EXPECT_EQ(h.hear(1), "3");
  EXPECT(h.waitForFetches(4));
  h.respond(4, "text/html", "");
  EXPECT_EQ(h.hear(1), "NetworkError");
}

TEST(worker_module) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js', {type: 'module'}); w.onmessage = e => console.log(e.data); w.postMessage(1);",
              "import {a} from './a.js'; onmessage = e => postMessage(a + e.data + import.meta.url); try { importScripts() } catch (e) { postMessage(e.name) }");
  EXPECT(h.waitForFetches(2));
  EXPECT(h.fetches.at(1).kind == FetchKind::Module);
  h.respond(2, "text/javascript", "export const a = 1;");
  EXPECT_EQ(h.hear(2), "TypeError|2https://example.com/dir/w.js");
}

TEST(worker_loads_things) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js'); w.onmessage = e => console.log(e.data);",
              "fetch('data').then(r => r.json()).then(j => { postMessage(j.a); const x = new XMLHttpRequest; x.open('GET', 'sync', false); x.send();"
              " postMessage(x.status + x.responseText); return new FileReaderSync().readAsText(new Blob(['blob'])) }).then(postMessage)");
  EXPECT(h.waitForFetches(2));
  h.respond(2, "application/json", R"({"a": 5})");
  EXPECT(h.waitForFetches(3));
  EXPECT_EQ(h.fetches.at(2).url, "https://example.com/dir/sync");
  h.respond(3, "text/plain", "text");
  EXPECT_EQ(h.hear(3), "5|200text|blob");
}

TEST(worker_channels_and_broadcasts) {
  Host h({400, 300, 1}, true);
  h.load("<script>const b = new BroadcastChannel('b'), m = new MessageChannel; b.onmessage = e => { console.log(e.data); b.postMessage('back') };" +
         blobWorker("const b = new BroadcastChannel('b'); b.onmessage = e => postMessage('worker heard ' + e.data);"
                    "onmessage = e => { e.data.postMessage(['by port', e.ports.length]); b.postMessage('to all') }") +
         "m.port1.onmessage = e => console.log(e.data.join()); w.postMessage(m.port2, [m.port2]);</script>");
  const std::string said = h.hear(3);
  EXPECT(said.find("by port,1") != std::string::npos);
  EXPECT(said.find("to all") != std::string::npos);
  EXPECT(said.find("worker heard back") != std::string::npos);
  EXPECT_EQ(h.broadcasts.size(), 2u);
}

TEST(worker_in_worker) {
  Host h({400, 300, 1}, true);
  h.load("<script>" + blobWorker("const w = new Worker(URL.createObjectURL(new Blob(['onmessage = e => { postMessage(e.data + 1); close() }'])));"
                                 "w.onmessage = e => postMessage(e.data + 1); w.postMessage(1);") + "</script>");
  EXPECT_EQ(h.hear(1), "3");
  EXPECT_EQ(h.documents.size(), 2u);
  EXPECT(h.documents.at(1).creator == h.documents.at(0).document);
}

TEST(worker_of_a_data_url_is_a_stranger) {
  Host h({400, 300, 1}, true);
  h.load("<script>const w = new Worker('data:text/javascript,postMessage(origin)'); w.onmessage = e => console.log(e.data, e.origin === '');</script>");
  EXPECT_EQ(h.hear(1), "null true");
  EXPECT(h.documents.at(0).isOpaque);
}

TEST(worker_has_the_policy_of_its_file) {
  Host h({400, 300, 1}, true);
  h.load("<script>var w = new Worker('w.js'); w.onmessage = e => console.log(e.data);</script>");
  h.page.onResponseStart({.fetch = 1, .url = h.fetches.at(0).url, .status = 200, .mimeType = "text/javascript", .charset = "",
                          .headers = {{"Content-Security-Policy", "connect-src 'none'; script-src 'self'"}}});
  h.send("addEventListener('securitypolicyviolation', e => postMessage(e.effectiveDirective)); try { eval('1') } catch (e) { postMessage(e.name) }"
         "fetch('x').catch(e => postMessage(e.name))", 1);
  h.end(1);
  const std::string said = h.hear(6);
  EXPECT(said.find("|EvalError") != std::string::npos || said.starts_with("EvalError"));
  EXPECT(said.find("connect-src") != std::string::npos);
  EXPECT(said.find("TypeError") != std::string::npos);
  EXPECT_EQ(h.fetches.size(), 1u);
}

TEST(worker_may_be_forbidden) {
  Host h({400, 300, 1}, true);
  h.load("<meta http-equiv=content-security-policy content=\"worker-src 'none'\"><script>new Worker('w.js').onerror = () => console.log('no')</script>");
  EXPECT(h.hear(3).ends_with("no"));
  EXPECT(h.fetches.empty());
}

TEST(worker_draws) {
  Host h({400, 300, 1}, true);
  h.load("<canvas id=c width=4 height=4></canvas><script>const o = c.transferControlToOffscreen();" +
         blobWorker("onmessage = e => { const x = e.data.getContext('2d'); x.fillStyle = '#f00'; x.fillRect(0, 0, 4, 4); postMessage(e.data.width);"
                    "requestAnimationFrame(() => { const i = new OffscreenCanvas(2, 2); i.getContext('2d').fillRect(0, 0, 2, 2); postMessage(i.transferToImageBitmap()) }) }") +
         "w.onmessage = e => console.log(e.data.width || e.data); w.postMessage(o, [o]);</script>");
  EXPECT_EQ(h.hear(2), "4|2");
  h.runPosted();
  h.settle();
  h.page.context()->runUrl("javascript:const t = new OffscreenCanvas(4, 4).getContext('2d'); t.drawImage(c, 0, 0); console.log(t.getImageData(1, 1, 1, 1).data.join())");
  EXPECT_EQ(h.hear(1), "255,0,0,255");
}

// Threads that come and go while others talk to them; for ThreadSanitizer more than for the answers.
TEST(worker_crowd) {
  Host h({400, 300, 1}, true);
  h.load("<script>let left = 40, n = 0; const b = new BroadcastChannel('x'); b.onmessage = () => ++n;"
         "const url = URL.createObjectURL(new Blob([`const b = new BroadcastChannel('x'); b.postMessage(1);"
         "  const u = URL.createObjectURL(new Blob(['postMessage(1)'])), w = new Worker(u);"
         "  onmessage = e => { e.data[0].postMessage([new Date(2020, 1).toLocaleDateString('en'), /a(b)/.exec('ab')[1], crypto.randomUUID().length].join(), []); if (e.data[1] % 3 == 1) close(); else if (e.data[1] % 3 == 2) for (;;); };`]));"
         "function next() { if (left-- <= 0) return left == -5 && console.log('done'); const i = left, c = new MessageChannel, w = new Worker(url); c.port1.onmessage = e => {"
         "  if (e.data != '2/1/2020,b,36') console.log(e.data); if (i % 2) w.terminate(); c.port1.close(); next() }; w.postMessage([c.port2, i], [c.port2]) }"
         "for (let i = 0; i < 5; ++i) next();</script>");
  EXPECT_EQ(h.hear(1), "done");
}

TEST(dialogs_ask_the_user_and_take_the_answer) {
  Host h({400, 300, 1}, true);
  h.answers = {{.isAccepted = true}, {.isAccepted = false}, {.isAccepted = true, .text = "typed"}};
  h.load("<script>console.log(alert('a\\r\\nb'), confirm('c'), prompt('d', 'e'), prompt('f'))</script>");
  EXPECT_EQ(h.said(), "undefined false typed null");
  EXPECT_EQ(h.questions.size(), size_t{4});
  if (h.questions.size() != 4) return;
  EXPECT(h.questions[0].kind == QuestionKind::Alert && h.questions[0].text == "a\nb");
  EXPECT(h.questions[2].kind == QuestionKind::Prompt && h.questions[2].text == "d" && h.questions[2].initial == "e");
  EXPECT(h.questions[1].kind == QuestionKind::Confirm && h.questions[1].text == "c");
}

TEST(frames_that_may_not_ask_are_answered_without_asking) {
  Host h({400, 300, 1}, true);
  h.answers = {{.isAccepted = true}};
  h.load("<iframe src=s sandbox=allow-scripts></iframe><iframe src='https://other.example.com/o'></iframe>"
         "<iframe srcdoc=\"<script>parent.console.log(confirm('same'))</script>\"></iframe>");
  const FetchId sandboxed = frameFetch(h, "https://example.com/dir/s");
  const FetchId other = frameFetch(h, "https://other.example.com/o");
  EXPECT(sandboxed != 0 && other != 0);
  // Those frames may not reach the page, so they log by themselves.
  h.respond(sandboxed, "text/html", "<script>console.log(alert('sandboxed'), confirm('sandboxed'))</script>");
  h.respond(other, "text/html", "<script>console.log(prompt('other'))</script>");
  h.settle();
  // Only the frame that shares the origin of the page is asked.
  EXPECT_EQ(h.questions.size(), size_t{1});
  if (h.questions.empty()) return;
  EXPECT(h.questions[0].text == "same");
  const std::string logs = h.said();
  EXPECT(logs.find("info: A dialog is not shown in this frame: sandboxed") != std::string::npos);
  EXPECT(logs.find("info: A dialog is not shown in this frame: other") != std::string::npos);
  EXPECT(logs.find("true") != std::string::npos);
}

TEST(leaving_asks_only_when_an_objection_meets_a_used_page) {
  Host h({400, 300, 1}, true);
  h.load("<script>onbeforeunload = e => { console.log('bu', e.type, e.cancelable, e.returnValue === ''); return 'stay?' }</script>");
  // Nobody has touched the page, so it may be left without a question.
  EXPECT(h.page.askToLeave());
  EXPECT_EQ(h.said(), "bu beforeunload true true");
  EXPECT(h.questions.empty());
  // The user has used it: now the question comes, and a refusal keeps the page.
  h.click(10, 10);
  h.answers = {{.isAccepted = false}};
  EXPECT(!h.page.askToLeave());
  EXPECT_EQ(h.said(), "bu beforeunload true true");
  EXPECT_EQ(h.questions.size(), size_t{1});
  if (h.questions.empty()) return;
  EXPECT(h.questions[0].kind == QuestionKind::Leave && h.questions[0].text.empty());
  h.answers = {{.isAccepted = true}};
  EXPECT(h.page.askToLeave());
  EXPECT_EQ(h.questions.size(), size_t{2});
}

TEST(leaving_by_preventdefault_and_returnvalue) {
  Host h({400, 300, 1}, true);
  h.load("<script>addEventListener('beforeunload', e => { e.returnValue = 'x'; console.log('first') });"
         "addEventListener('beforeunload', e => { e.preventDefault(); console.log(e.defaultPrevented) });"
         "const e = document.createEvent('BeforeUnloadEvent'); console.log(e.returnValue === '', e instanceof Event, e.cancelable)</script>");
  EXPECT_EQ(h.said(), "true true false");
  h.click(10, 10);
  h.answers = {{.isAccepted = true}};
  EXPECT(h.page.askToLeave());
  EXPECT_EQ(h.said(), "first|true");
  EXPECT_EQ(h.questions.size(), size_t{1});
  // Without an objection, the page is left and nobody is asked.
  Host quiet({400, 300, 1}, true);
  quiet.load("<script>addEventListener('beforeunload', e => console.log('no'))</script>");
  quiet.click(10, 10);
  EXPECT(quiet.page.askToLeave());
  EXPECT_EQ(quiet.said(), "no");
  EXPECT(quiet.questions.empty());
}

TEST(frames_objecting_together_ask_once) {
  Host h({400, 300, 1}, true);
  h.load("<iframe srcdoc=\"<script>onbeforeunload = () => { parent.console.log('one'); return 'x' }</script>\"></iframe>"
         "<iframe srcdoc=\"<script>onbeforeunload = () => { parent.console.log('two'); return 'y' }</script>\"></iframe>");
  EXPECT_EQ(h.said(), "");
  h.click(10, 10);
  h.answers = {{.isAccepted = false}};
  EXPECT(!h.page.askToLeave());
  EXPECT_EQ(h.said(), "one|two");
  EXPECT_EQ(h.questions.size(), size_t{1});
}

TEST(leaving_ignores_dialogs_and_navigation_of_its_handlers) {
  Host h({400, 300, 1}, true);
  h.load("<script>onbeforeunload = () => { alert('no'); console.log(confirm('still')); location.href = 'https://example.com/next'; return 'stay' }</script>");
  h.said();
  h.click(10, 10);
  h.answers = {{.isAccepted = true}};
  EXPECT(h.page.askToLeave());
  EXPECT(h.links.empty());
  // Only the question of the user about leaving: the dialogs of the handler are not shown.
  EXPECT_EQ(h.questions.size(), size_t{1});
  if (h.questions.empty()) return;
  EXPECT(h.questions[0].kind == QuestionKind::Leave);
  EXPECT_EQ(h.said(), "info: A dialog is not shown while the page is left: no|info: A dialog is not shown while the page is left: still|false");
}

TEST(unload_fires_its_events_in_page_and_frames_and_only_once) {
  Host h({400, 300, 1}, true);
  h.load("<script>addEventListener('pagehide', e => console.log('pagehide', e.persisted, document.hidden));"
         "document.addEventListener('visibilitychange', () => console.log('visibility', document.visibilityState, document.hidden));"
         "addEventListener('unload', () => console.log('unload'))</script>"
         "<iframe srcdoc=\"<script>addEventListener('pagehide', () => parent.console.log('frame pagehide'));"
         "addEventListener('unload', () => parent.console.log('frame unload'))</script>\"></iframe>");
  h.said();
  h.page.unload();
  EXPECT_EQ(h.said(), "pagehide false false|visibility hidden true|unload|frame pagehide|frame unload");
  h.page.unload();
  EXPECT_EQ(h.said(), "");
  // The user may press Stop, and then the page goes on: it shows itself again, and may navigate.
  h.page.setVisible(true);
  EXPECT_EQ(h.said(), "visibility visible false");
  h.page.context()->runUrl("javascript:location.href = 'https://example.com/late'; undefined");
  EXPECT_EQ(h.links.size(), size_t{1});
  EXPECT(!h.links.empty() && h.links[0] == "https://example.com/late");
}

TEST(a_frame_of_another_origin_that_objects_leads_to_the_question) {
  Host h({400, 300, 1}, true);
  h.load("<iframe src='https://other.example.com/o'></iframe>");
  const FetchId other = frameFetch(h, "https://other.example.com/o");
  EXPECT(other != 0);
  h.respond(other, "text/html", "<script>onbeforeunload = () => 'x'</script>");
  h.settle();
  // Not used yet: no question.
  EXPECT(h.page.askToLeave());
  EXPECT(h.questions.empty());
  h.click(10, 10);
  h.answers = {{.isAccepted = false}};
  EXPECT(!h.page.askToLeave());
  EXPECT_EQ(h.questions.size(), size_t{1});
  if (h.questions.empty()) return;
  EXPECT(h.questions[0].kind == QuestionKind::Leave && h.questions[0].text.empty());
}

TEST(leaving_sends_nothing_out) {
  Host h({400, 300, 1}, true);
  h.load("<form action=/send method=post><input name=a value=1></form><a id=d href=/file download=f.txt>file</a>"
         "<input id=p type=file><script>"
         "addEventListener('pagehide', () => { document.forms[0].submit(); document.getElementById('d').click();"
         "  window.open('/win'); document.getElementById('p').click(); console.log('pagehide') });"
         "addEventListener('unload', () => { document.forms[0].requestSubmit(); console.log('unload') })</script>");
  h.said();
  h.click(10, 10);
  h.said();
  h.page.unload();
  h.runPosted();
  h.settle();
  EXPECT_EQ(h.said(), "pagehide|unload");
  EXPECT(h.links.empty());
  EXPECT(h.asked.empty());
  EXPECT(h.saved.empty());
  EXPECT(h.posted.empty());
}

TEST(a_frame_removed_by_its_own_handler_while_it_is_navigated) {
  Host h({400, 300, 1}, true);
  h.load("<iframe id=f src=in></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
            "<script>addEventListener('pagehide', () => { parent.console.log('hide');"
            " parent.document.getElementById('f').remove() })</script>");
  h.settle();
  h.said();
  h.page.context()->runUrl("javascript:f.src = 'data:text/html,next'; undefined");
  h.settle();
  EXPECT_EQ(h.said(), "hide");
  EXPECT(h.page.document().elementById("f") == nullptr);
  h.page.context()->runUrl("javascript:console.log('alive')");
  EXPECT_EQ(h.said(), "alive");
}

TEST(a_frame_removed_by_its_parent_while_the_parent_is_left) {
  Host h({400, 300, 1}, true);
  h.load("<script>addEventListener('unload', () => document.getElementById('f').remove())</script>"
         "<iframe id=f srcdoc=\"<script>addEventListener('unload', () => parent.console.log('child gone'))</script>\"></iframe>");
  h.said();
  h.page.unload();
  EXPECT_EQ(h.said(), "child gone");
  EXPECT(h.page.document().elementById("f") == nullptr);
}

TEST(a_frame_put_back_by_its_own_handler_while_it_is_removed) {
  Host h({400, 300, 1}, true);
  h.load("<script>var kept = null; function keep(e) { kept = e }</script>"
         "<iframe id=f srcdoc=\"<script>addEventListener('pagehide', () => { parent.console.log('hide');"
         " if (!parent.placed) { parent.placed = true; parent.document.body.append(parent.kept) } })</script>\"></iframe>"
         "<script>keep(document.getElementById('f'))</script>");
  h.said();
  h.page.context()->runUrl("javascript:f.remove(); undefined");
  h.settle();
  EXPECT_EQ(h.said(), "hide");
  EXPECT(h.page.document().elementById("f") != nullptr);
  h.page.context()->runUrl("javascript:console.log('alive')");
  EXPECT_EQ(h.said(), "alive");
}

TEST(unload_sends_what_it_started_before_it_ends) {
  Host h({400, 300, 1}, true);
  h.load("<script>addEventListener('unload', () => { fetch('/beacon'); location.href = '/next' })</script>");
  h.page.unload();
  EXPECT(h.links.empty());
  bool sent = false;
  for (const StartFetch& f : h.fetches) sent |= f.url == "https://example.com/beacon";
  EXPECT(sent);
}

TEST(pages_without_scripts_answer_at_once) {
  Host h;
  h.load("<p>text");
  EXPECT(h.page.askToLeave());
  h.page.unload();
  h.page.unload();
  EXPECT(h.questions.empty());
}

TEST(frames_that_are_replaced_or_removed_are_left) {
  Host h({400, 300, 1}, true);
  h.load("<iframe id=f src=in></iframe><iframe id=g srcdoc=\"<script>onbeforeunload = () => { parent.console.log('before'); return 'x' };"
         "addEventListener('pagehide', () => parent.console.log('hide'));"
         "addEventListener('unload', () => parent.console.log('gone'))</script>\"></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
            "<script>onbeforeunload = () => { parent.console.log('before in'); return 'x' };"
            "addEventListener('unload', () => parent.console.log('replaced'))</script>");
  h.settle();
  h.said();
  // The user has not used the page: the replaced one is left without a question, and its own frames too.
  h.page.context()->runUrl("javascript:f.src = 'data:text/html,next'; undefined");
  h.settle();
  EXPECT_EQ(h.said(), "before in|replaced");
  EXPECT(h.questions.empty());
  // A removed <iframe> gets no beforeunload, only its end.
  h.page.context()->runUrl("javascript:g.remove(); undefined");
  EXPECT_EQ(h.said(), "hide|gone");
  EXPECT(h.questions.empty());
}

TEST(frames_kept_when_the_user_says_so) {
  Host h({400, 300, 1}, true);
  h.load("<iframe id=f src=in></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
            "<script>onbeforeunload = () => { parent.console.log('before'); return 'x' };"
            "addEventListener('unload', () => parent.console.log('gone'))</script>");
  h.settle();
  h.said();
  h.type("x");
  h.answers = {{.isAccepted = false}};
  h.page.context()->runUrl("javascript:f.src = 'data:text/html,next'; undefined");
  h.settle();
  EXPECT_EQ(h.said(), "before");
  EXPECT_EQ(h.questions.size(), size_t{1});
  if (h.questions.empty()) return;
  EXPECT(h.questions[0].kind == QuestionKind::Leave);
  // Still there: the frame has not been replaced, nor left.
  h.answers = {{.isAccepted = true}};
  h.page.context()->runUrl("javascript:f.src = 'data:text/html,later'; undefined");
  h.settle();
  EXPECT_EQ(h.said(), "before|gone");
}

TEST(visibility_follows_the_tab_in_all_frames) {
  Host h({400, 300, 1}, true);
  h.load("<script>document.addEventListener('visibilitychange', () => console.log('visible', document.hidden, document.visibilityState));"
         "console.log(document.hidden, document.visibilityState)</script>"
         "<iframe srcdoc=\"<script>document.addEventListener('visibilitychange', () => parent.console.log('frame', document.hidden))</script>\"></iframe>");
  EXPECT_EQ(h.said(), "false visible");
  h.page.setVisible(false);
  EXPECT_EQ(h.said(), "visible true hidden|frame true");
  h.page.setVisible(false);
  EXPECT_EQ(h.said(), "");
  h.page.setVisible(true);
  EXPECT_EQ(h.said(), "visible false visible|frame false");
}

// ---- Fonts of workers ----

namespace {
// The bytes of a font file, as they are written in a script.
std::string workerFontBytes(const char* name) {
  std::string bytes;
  for (const char c : fontFile(name)) bytes += std::to_string(static_cast<unsigned char>(c)) + ",";
  return bytes;
}
}  // namespace

TEST(worker_fonts_from_a_buffer) {
  Host h({400, 300, 1}, true);
  h.load("<script>" + blobWorker("const f = new FontFace('Made', new Uint8Array([" + workerFontBytes("variable.ttf") + "]), {sizeAdjust: '200%'});"
                                 "const c = new OffscreenCanvas(10, 10).getContext('2d'); const before = c.measureText('HH').width;"
                                 "self.fonts.add(f); f.loaded.then(x => { c.font = '100px Made'; postMessage([x === f, f.status, self.fonts.size,"
                                 " self.fonts.check('10px Made', 'H'), before, c.measureText('HH').width].join(' ')) });") +
         "</script>");
  EXPECT_EQ(h.hear(1), "true loaded 1 true 0 200");
}

TEST(worker_fonts_from_an_address) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js'); w.onmessage = e => console.log(e.data);",
              "const f = new FontFace('Net', 'url(font.ttf)'); self.fonts.onloading = e => postMessage('loading ' + e.fontfaces.length);"
              "self.fonts.onloadingdone = e => postMessage('done ' + e.fontfaces.length + ' ' + self.fonts.status);"
              "const c = new OffscreenCanvas(10, 10).getContext('2d'); self.fonts.add(f);"
              "f.load().then(x => { c.font = '100px Net'; postMessage([x === f, f.status, c.measureText('HH').width].join(' ')) });");
  EXPECT(h.waitForFetches(2));
  EXPECT_EQ(h.fetches.at(1).url, "https://example.com/dir/font.ttf");
  EXPECT(h.fetches.at(1).kind == FetchKind::Font);
  h.respond(2, "font/ttf", fontFile("variable.ttf"));
  EXPECT_EQ(h.hear(3), "loading 1|done 1 loaded|true loaded 100");
}

TEST(worker_fonts_that_are_broken) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js'); w.onmessage = e => console.log(e.data);",
              "new FontFace('Bad', new ArrayBuffer(9)).loaded.catch(e => postMessage(e.name));"
              "const f = new FontFace('Junk', 'url(junk.ttf)'); self.fonts.onloadingerror = e => postMessage('error ' + e.fontfaces.length); self.fonts.add(f);"
              "f.loaded.catch(e => postMessage(e.name + ' ' + f.status)); f.load();");
  EXPECT(h.waitForFetches(2));
  h.respond(2, "font/ttf", "this is no font at all");
  EXPECT_EQ(h.hear(3), "SyntaxError|error 1|NetworkError error");
}

TEST(worker_fonts_follow_the_policies) {
  // A worker from a blob has the policies of the page.
  Host h({400, 300, 1}, true);
  h.load("<meta http-equiv=content-security-policy content=\"font-src 'self'\"><script>" +
         blobWorker("const f = new FontFace('Far', 'url(https://other.org/far.ttf)'); f.loaded.catch(e => postMessage(e.name)); f.load();") + "</script>");
  EXPECT(h.hear(2).ends_with("NetworkError"));
  EXPECT(h.fetches.empty());
}

TEST(worker_ended_while_a_font_loads) {
  Host h({400, 300, 1}, true);
  startWorker(h, "var w = new Worker('w.js'); w.onmessage = e => console.log(e.data);",
              "new FontFace('Slow', 'url(slow.ttf)').load(); postMessage('started');");
  EXPECT_EQ(h.hear(1), "started");
  EXPECT(h.waitForFetches(2));
  EXPECT(h.fetches.at(1).kind == FetchKind::Font);
  h.page.context()->runUrl("javascript:w.terminate(); void 0");
  h.settle();
  h.respond(2, "font/ttf", fontFile("variable.ttf"));
  h.settle();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  h.runPosted();
  EXPECT(h.said().find("got late") == std::string::npos);
}

// ---- The Async Clipboard API ----

TEST(clipboard_reads_are_asked_after_a_click_only) {
  Host h({400, 300, 1}, true);
  h.load("<button id=b style='display:block;height:40px'>b</button><script>"
         "navigator.clipboard.readText().then(t => console.log('early', t), e => console.log('early', e.name));"
         "b.onclick = () => navigator.clipboard.readText().then(t => console.log('read', t), e => console.log('read', e.name));"
         "</script>");
  EXPECT_EQ(h.said(), "early NotAllowedError");
  EXPECT(h.clipboardAsks.empty());
  h.click(10, 10);
  EXPECT_EQ(h.clipboardAsks.size(), size_t{1});
  // The page is not blocked meanwhile: it is answered later.
  h.page.onClipboardAnswer({h.clipboardAsks[0].request, true, "copied"});
  h.settle();
  EXPECT_EQ(h.said(), "read copied");
  h.click(10, 10);
  EXPECT_EQ(h.clipboardAsks.size(), size_t{2});
  h.page.onClipboardAnswer({h.clipboardAsks[1].request, false, ""});
  h.settle();
  EXPECT_EQ(h.said(), "read NotAllowedError");
}

TEST(clipboard_writes_need_a_click) {
  Host h({400, 300, 1}, true);
  h.load("<button id=b style='display:block;height:40px'>b</button><script>"
         "navigator.clipboard.writeText('early').catch(e => console.log('early', e.name));"
         "b.onclick = () => navigator.clipboard.writeText('from the page').then(() => console.log('wrote'));"
         "</script>");
  EXPECT_EQ(h.said(), "early NotAllowedError");
  EXPECT_EQ(h.clipboard, "");
  h.click(10, 10);
  EXPECT_EQ(h.clipboard, "from the page");
  EXPECT_EQ(h.said(), "wrote");
}

TEST(clipboard_is_undefined_in_insecure_pages) {
  Host h({400, 300, 1}, true);
  h.start("http://example.com/dir/page");
  h.send("<script>console.log(typeof navigator.clipboard)</script>");
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "undefined");
}

TEST(clipboard_reads_are_limited_in_number) {
  Host h({400, 300, 1}, true);
  h.load("<button id=b style='display:block;height:40px'>b</button><script>"
         "b.onclick = () => navigator.clipboard.readText().catch(e => console.log(e.name));"
         "</script>");
  for (int i = 0; i < 17; ++i) h.click(10, 10);
  EXPECT_EQ(h.clipboardAsks.size(), size_t{16});
  EXPECT_EQ(h.said(), "NotAllowedError");
}

TEST(clipboard_writes_follow_the_origin_of_the_frame) {
  Host h({400, 300, 1}, true);
  const auto writer = [](const std::string& name) {
    return "<button id=b>b</button><script>b.onclick = () => navigator.clipboard.writeText('" + name +
           "').then(() => console.log('wrote', '" + name + "'), e => console.log('" + name + "', e.name));</script>";
  };
  const std::string style = "<style>body{margin:0}button,iframe{display:block;border:0;width:300px;height:40px}</style>";
  h.load("<!DOCTYPE html><style>body{margin:0}iframe{border:0;display:block;width:300px;height:80px}</style>"
         "<iframe src=in></iframe><iframe src='https://other.example.com/o'></iframe><iframe sandbox=allow-scripts src=s></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html", style + writer("same"));
  h.respond(frameFetch(h, "https://other.example.com/o"), "text/html",
            style + writer("other") + "<iframe src='https://other.example.com/n'></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/s"), "text/html", style + writer("sandboxed"));
  h.settle();
  const FetchId nested = frameFetch(h, "https://other.example.com/n");
  EXPECT(nested != 0);
  if (nested == 0) return;
  h.respond(nested, "text/html", style + writer("nested"));
  h.settle();
  // The page's own clicks in each frame; the frames sit one above the other, 80 pixels each.
  h.click(10, 10);
  EXPECT_EQ(h.clipboard, "same");
  h.click(10, 90);
  EXPECT_EQ(h.clipboard, "same");
  h.click(10, 130);
  EXPECT_EQ(h.clipboard, "same");
  h.click(10, 170);
  EXPECT_EQ(h.clipboard, "same");
  const std::string logs = h.said();
  EXPECT(logs.find("wrote same") != std::string::npos);
  EXPECT(logs.find("other NotAllowedError") != std::string::npos);
  EXPECT(logs.find("nested NotAllowedError") != std::string::npos);
  EXPECT(logs.find("sandboxed NotAllowedError") != std::string::npos);
}

// ---- Ports between processes: two renderer processes and the browser between them, all faked here ----

namespace {

using bindings::makeChannel;
using bindings::PortEnd;

// One renderer process as far as its ports go. Its tasks are run by the test, in turn with the others.
struct Process {
  std::mutex mutex;
  std::deque<std::function<void()>> tasks;
  std::vector<ipc::RendererToBrowser> sent;
  ipc::PortId nextGiven = ipc::kFirstGivenPort;
  renderer::RemotePorts ports{[this](std::function<void()> task) {
                                const std::lock_guard lock(mutex);
                                tasks.push_back(std::move(task));
                              },
                              [this](ipc::RendererToBrowser m) {
                                const std::lock_guard lock(mutex);
                                sent.push_back(std::move(m));
                              }};
};

// Pairs the numbers of ports the way the browser process does, and passes the messages on.
class FakeBrowser {
 public:
  // A new channel between two processes. Returns the scripts' ends, one in each.
  std::pair<std::shared_ptr<PortEnd>, std::shared_ptr<PortEnd>> connect(Process& one, Process& two) {
    auto [stand1, script1] = makeChannel();
    auto [stand2, script2] = makeChannel();
    const ipc::PortId a = one.ports.newNumber();
    const ipc::PortId b = two.nextGiven++;
    one.ports.bridge(stand1, a);
    two.ports.bridge(stand2, b);
    peers_[{&one, a}] = {&two, b};
    peers_[{&two, b}] = {&one, a};
    return {script1, script2};
  }
  // Runs the tasks of all processes and passes on what they send, until there is nothing left.
  void run(std::initializer_list<Process*> all) {
    for (bool busy = true; busy;) {
      busy = false;
      for (Process* p : all) {
        std::deque<std::function<void()>> tasks;
        std::vector<ipc::RendererToBrowser> sent;
        {
          const std::lock_guard lock(p->mutex);
          tasks = std::exchange(p->tasks, {});
          sent = std::exchange(p->sent, {});
        }
        for (auto& task : tasks) task(), busy = true;
        for (auto& m : sent) route(*p, std::move(m)), busy = true;
      }
    }
  }
  // Whether the browser knows the port, as it would after its close.
  bool knows(Process& p, ipc::PortId number) const { return peers_.contains({&p, number}); }

 private:
  void route(Process& from, ipc::RendererToBrowser m) {
    if (auto* send = std::get_if<ipc::SendToPort>(&m)) {
      const auto it = peers_.find({&from, send->port});
      if (it == peers_.end()) return;
      auto [to, number] = it->second;
      ipc::PortMessage out{.port = number, .message = std::move(send->message), .ports = {}};
      for (const ipc::PortId n : send->ports) {
        const ipc::PortId given = to->nextGiven++;
        peers_[{to, given}] = {&from, n};
        peers_[{&from, n}] = {to, given};
        out.ports.push_back(given);
      }
      to->ports.onPortMessage(out);
    } else if (const auto* close = std::get_if<ipc::ClosePort>(&m)) {
      const auto it = peers_.find({&from, close->port});
      if (it == peers_.end()) return;
      auto [to, number] = it->second;
      peers_.erase(it);
      peers_.erase({to, number});
      to->ports.onPortClosed({.port = number});
    }
  }

  std::map<std::pair<Process*, ipc::PortId>, std::pair<Process*, ipc::PortId>> peers_;
};

// The text of a message, as it would be read from the bytes.
std::string textOf(const bindings::Message& m) {
  return m.bytes;
}

}  // namespace

TEST(remote_ports_pass_messages_in_order_both_ways) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  // Nothing has started, so they wait in order.
  for (int i = 0; i < 3; ++i) bindings::sendTo(mine->other.lock(), {.bytes = "a" + std::to_string(i)});
  bindings::sendTo(theirs->other.lock(), {.bytes = "back"});
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{3});
  EXPECT_EQ(mine->waiting.size(), size_t{1});
  if (theirs->waiting.size() == 3) {
    EXPECT_EQ(textOf(theirs->waiting[0]), "a0");
    EXPECT_EQ(textOf(theirs->waiting[1]), "a1");
    EXPECT_EQ(textOf(theirs->waiting[2]), "a2");
  }
  if (!mine->waiting.empty()) EXPECT_EQ(textOf(mine->waiting[0]), "back");
}

TEST(remote_ports_carry_large_messages) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  const std::string big(size_t{3} << 20, 'x');
  bindings::sendTo(mine->other.lock(), {.bytes = big});
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{1});
  if (!theirs->waiting.empty()) {
    // The bytes go as a shared blob, which has to be read back as the same.
    const auto bytes = theirs->waiting[0].bytes;
    EXPECT(bytes == big);
  }
}

TEST(remote_port_handed_over_arrives_as_a_port_that_works) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  // A local channel of the first process; one of its ends goes through the remote port to the second.
  auto [local, partner] = makeChannel();
  bindings::Message carrier{.bytes = "port", .given = {{.port = local}}};
  bindings::sendTo(mine->other.lock(), std::move(carrier));
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{1});
  if (theirs->waiting.empty()) return;
  bindings::Message got = std::move(theirs->waiting[0]);
  theirs->waiting.pop_front();
  EXPECT_EQ(got.given.size(), size_t{1});
  if (got.given.size() != 1 || !got.given[0].port) return;
  const auto there = got.given[0].port;
  // The second process sends on the port that it got; the first one has it on its partner.
  bindings::sendTo(there->other.lock(), {.bytes = "hello"});
  // And the first process sends on its partner; the second one has it on the port it got.
  bindings::sendTo(partner->other.lock(), {.bytes = "reply"});
  browser.run({&one, &two});
  EXPECT_EQ(partner->waiting.size(), size_t{1});
  EXPECT_EQ(there->waiting.size(), size_t{1});
  if (!partner->waiting.empty()) EXPECT_EQ(textOf(partner->waiting[0]), "hello");
  if (!there->waiting.empty()) EXPECT_EQ(textOf(there->waiting[0]), "reply");
}

TEST(remote_port_closes_on_each_side_when_nobody_has_it) {
  Process one, two;
  FakeBrowser browser;
  auto [mine, theirs] = browser.connect(one, two);
  // The first side goes; the browser learns of it, and the second side's port is closed.
  const auto stand = mine->other.lock();
  mine.reset();
  browser.run({&one, &two});
  EXPECT(!browser.knows(two, kFirstGivenPort));
  EXPECT(!browser.knows(one, 1));
  // Nothing is left on the second side that can send through the closed port.
  theirs.reset();
  browser.run({&one, &two});
  EXPECT(!browser.knows(one, 1));
}

TEST(remote_port_closed_by_the_browser_sends_nothing_more) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  bindings::sendTo(theirs->other.lock(), {.bytes = "x"});
  browser.run({&one, &two});
  EXPECT_EQ(mine->waiting.size(), size_t{1});
  // The browser says that the other end is gone: the port of this process is no longer there.
  one.ports.onPortClosed({.port = 1});
  if (const auto stand = mine->other.lock()) bindings::sendTo(stand, {.bytes = "late"});
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{0});
  EXPECT_EQ(one.sent.size(), size_t{0});
}

TEST(remote_port_with_a_bad_port_number_is_dropped) {
  Process one;
  renderer::RemotePorts& ports = one.ports;
  auto [stand, script] = makeChannel();
  ports.bridge(stand, ports.newNumber());
  // A number that is not given by the browser.
  ports.onPortMessage({.port = 1, .message = Bytes::of("bad"), .ports = {5}});
  EXPECT_EQ(script->waiting.size(), size_t{0});
  // A number that is in use already.
  ports.onPortMessage({.port = 1, .message = Bytes::of("twice"), .ports = {ipc::kFirstGivenPort, ipc::kFirstGivenPort}});
  EXPECT_EQ(script->waiting.size(), size_t{0});
  // One for a port that is not there.
  ports.onPortMessage({.port = 42, .message = Bytes::of("nobody"), .ports = {}});
  EXPECT_EQ(script->waiting.size(), size_t{0});
}

TEST(remote_port_fires_the_failure_of_its_worker) {
  Process one;
  int failed = 0;
  auto [stand, script] = makeChannel();
  one.ports.bridge(stand, one.ports.newNumber(), [&] { ++failed; });
  one.ports.onWorkerFailed({.port = 1});
  one.ports.onWorkerFailed({.port = 1});
  EXPECT_EQ(failed, 1);
}

TEST(remote_port_sends_a_broken_message_for_what_cannot_go) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  // A canvas cannot be copied to another process; the receiver finds a message that it cannot read.
  bindings::sendTo(mine->other.lock(), {.bytes = "canvas", .given = {{.canvas = std::make_shared<bindings::CanvasBuffer>(1, 1)}}});
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{1});
  if (!theirs->waiting.empty()) {
    EXPECT(theirs->waiting[0].bytes.empty());
  }
}

TEST(remote_port_work_from_another_thread_is_delivered) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  // Another thread sends while the page's thread waits; the messages arrive in the order they were sent.
  std::thread other([&] {
    for (int i = 0; i < 100; ++i) bindings::sendTo(mine->other.lock(), {.bytes = std::to_string(i)});
  });
  other.join();
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{100});
  if (theirs->waiting.size() == 100) EXPECT_EQ(textOf(theirs->waiting[99]), "99");
}

// ---- Shared workers: the host of one, which runs its script on a thread (the page of the host is never shown) ----

namespace {

// Starts a host at `address`, whose shared worker is asked for by a page. Returns the number of the script's fetch.
// Errors at run time are written to the console of the host.
FetchId startSharedHost(Host& h, const std::string& address, std::function<void()> failed, std::function<void()> ended) {
  h.page.startAsHost(address);
  const size_t before = h.fetches.size();
  bindings::SharedRequest request{.url = address, .name = "shared"};
  Host* const host = &h;
  h.page.runSharedWorker(request, bindings::WorkerHandler{.onFailed = std::move(failed),
                                                          .onError = [host](const bindings::ScriptError& e) { host->log("error " + e.message); },
                                                          .onEnd = std::move(ended)});
  return h.fetches.size() > before ? h.fetches.back().fetch : 0;
}

// Lets the worker threads and the posted tasks run until `done` says so, or for long enough.
template <typename Done>
void waitFor(Host& h, Done done) {
  for (int i = 0; i < 2000 && !done(); ++i) {
    h.runPosted();
    h.settle();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  h.runPosted();
}

}  // namespace

TEST(shared_worker_host_runs_its_script_and_connects_pages) {
  Host h({400, 300, 1}, true);
  int failed = 0, ended = 0;
  // A page connects before the script has come: the connection waits, and is handed on once the script runs.
  auto [early, earlyScript] = makeChannel();
  h.page.acceptConnection(earlyScript);
  const FetchId script = startSharedHost(h, "https://example.com/shared.js", [&] { ++failed; }, [&] { ++ended; });
  EXPECT(script != 0);
  if (script == 0) return;
  EXPECT(h.fetches.back().kind == FetchKind::Worker);
  h.respond(script, "text/javascript", "onconnect = e => console.log('connected ' + name + ' ' + e.ports.length + ' ' + (e.source instanceof MessagePort))");
  h.runPosted();
  h.settle();
  EXPECT_EQ(h.hear(1), "connected shared 1 true");
  auto [late, lateScript] = makeChannel();
  h.page.acceptConnection(lateScript);
  EXPECT_EQ(h.hear(1), "connected shared 1 true");
  EXPECT_EQ(failed, 0);
  EXPECT_EQ(ended, 0);
}

TEST(shared_worker_host_script_that_does_not_parse_has_failed) {
  Host h({400, 300, 1}, true);
  int failed = 0, ended = 0;
  const FetchId script = startSharedHost(h, "https://example.com/broken.js", [&] { ++failed; }, [&] { ++ended; });
  if (script == 0) {
    EXPECT(false);
    return;
  }
  h.respond(script, "text/javascript", "let let = ;");
  waitFor(h, [&] { return failed > 0 || ended > 0; });
  EXPECT_EQ(failed, 1);
  EXPECT_EQ(ended, 0);
}

TEST(shared_worker_host_that_cannot_be_loaded_has_failed) {
  Host h({400, 300, 1}, true);
  int failed = 0;
  const FetchId script = startSharedHost(h, "https://example.com/missing.js", [&] { ++failed; }, [] {});
  if (script == 0) {
    EXPECT(false);
    return;
  }
  h.respond(script, "text/plain", "not found", 404);
  waitFor(h, [&] { return failed > 0; });
  EXPECT_EQ(failed, 1);
}

TEST(shared_worker_host_that_closes_itself_has_ended) {
  Host h({400, 300, 1}, true);
  int failed = 0, ended = 0;
  const FetchId script = startSharedHost(h, "https://example.com/closing.js", [&] { ++failed; }, [&] { ++ended; });
  if (script == 0) {
    EXPECT(false);
    return;
  }
  h.respond(script, "text/javascript", "console.log('up'); close()");
  h.runPosted();
  h.settle();
  EXPECT_EQ(h.hear(1), "up");
  EXPECT_EQ(ended, 1);
  EXPECT_EQ(failed, 0);
}

TEST(shared_worker_host_error_at_run_time_is_only_logged) {
  Host h({400, 300, 1}, true);
  int failed = 0, ended = 0;
  const FetchId script = startSharedHost(h, "https://example.com/throws.js", [&] { ++failed; }, [&] { ++ended; });
  if (script == 0) {
    EXPECT(false);
    return;
  }
  h.respond(script, "text/javascript", "throw new Error('oops')");
  waitFor(h, [&] { return !h.console_.empty() || failed > 0 || ended > 0; });
  EXPECT(h.said().starts_with("error "));
  EXPECT_EQ(failed, 0);
  EXPECT_EQ(ended, 0);
}

TEST(remote_port_sent_on_again_reaches_the_first_one) {
  Process one, two, three;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  auto [local, partner] = makeChannel();
  bindings::sendTo(mine->other.lock(), {.bytes = "port", .given = {{.port = local}}});
  browser.run({&one, &two, &three});
  EXPECT_EQ(theirs->waiting.size(), size_t{1});
  if (theirs->waiting.empty() || theirs->waiting[0].given.size() != 1) return;
  // The second process hands the port on to the third, which talks to the first through it.
  const auto relayed = theirs->waiting[0].given[0].port;
  theirs->waiting.clear();
  const auto [toThree, threeEnd] = browser.connect(two, three);
  bindings::sendTo(toThree->other.lock(), {.bytes = "relay", .given = {{.port = relayed}}});
  browser.run({&one, &two, &three});
  EXPECT_EQ(threeEnd->waiting.size(), size_t{1});
  if (threeEnd->waiting.empty() || threeEnd->waiting[0].given.size() != 1) return;
  const auto atThree = threeEnd->waiting[0].given[0].port;
  bindings::sendTo(atThree->other.lock(), {.bytes = "from three"});
  browser.run({&one, &two, &three});
  EXPECT_EQ(partner->waiting.size(), size_t{1});
  if (!partner->waiting.empty()) EXPECT_EQ(textOf(partner->waiting[0]), "from three");
}

namespace {

// How many connections to shared workers the page has asked the browser for.
int connectionsAsked(const Host& h) {
  int n = 0;
  for (const auto& m : h.toBrowserMessages) n += std::holds_alternative<ipc::ConnectWorker>(m) ? 1 : 0;
  return n;
}

}  // namespace

TEST(shared_worker_forbidden_by_the_policy_of_the_page_is_an_error) {
  Host h({400, 300, 1}, true);
  h.load("<meta http-equiv=content-security-policy content=\"worker-src 'none'\">"
         "<script>var s = new SharedWorker('w.js'); s.onerror = () => console.log('error')</script>");
  // The violation is reported first, then the script's own error.
  const std::string said = h.hear(2);
  EXPECT(said.find("worker-src") != std::string::npos);
  EXPECT(said.ends_with("|error"));
  EXPECT_EQ(connectionsAsked(h), 0);
  EXPECT(h.fetches.empty());
}

TEST(shared_worker_allowed_by_the_policy_of_the_page_connects) {
  Host h({400, 300, 1}, true);
  h.load("<meta http-equiv=content-security-policy content=\"worker-src 'self'\">"
         "<script>var s = new SharedWorker('w.js'); s.onerror = () => console.log('error')</script>");
  h.settle();
  EXPECT_EQ(connectionsAsked(h), 1);
}

TEST(remote_port_whose_peer_is_gone_is_closed_at_once) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  auto [local, partner] = makeChannel();
  partner.reset();  // nobody will ever receive from the port that is sent
  bindings::sendTo(mine->other.lock(), {.bytes = "carrier", .given = {{.port = local}}});
  browser.run({&one, &two});
  EXPECT_EQ(theirs->waiting.size(), size_t{1});
  // The number the browser was given for the port is closed again, on both sides.
  EXPECT(!browser.knows(one, 2));
  // The first given number of the second process went to the connection of its worker, so this one is next.
  EXPECT(!browser.knows(two, ipc::kFirstGivenPort + 1));
}

TEST(remote_port_message_with_too_many_ports_is_broken) {
  Process one, two;
  FakeBrowser browser;
  const auto [mine, theirs] = browser.connect(one, two);
  std::vector<std::shared_ptr<bindings::PortEnd>> kept;  // the other ends, so that the ports stay open
  bindings::Message carrier{.bytes = "many"};
  for (size_t i = 0; i < ipc::kMaxPortsInMessage + 1; ++i) {
    auto [local, partner] = makeChannel();
    kept.push_back(partner);
    carrier.given.push_back({.port = local});
  }
  bindings::sendTo(mine->other.lock(), std::move(carrier));
  browser.run({&one, &two});
  // The receiver gets a message that it cannot read, without any port.
  EXPECT_EQ(theirs->waiting.size(), size_t{1});
  if (!theirs->waiting.empty()) {
    EXPECT(theirs->waiting[0].bytes.empty());
    EXPECT(theirs->waiting[0].given.empty());
  }
}

namespace {

// The address that a connection to a shared worker carries, as the browser reads it.
std::string addressOf(const ipc::ConnectWorker& m) { return m.url.take(ipc::kMaxWorkerSource).value_or(""); }
// The policies that a connection carries, decoded as the browser reads them.
std::vector<ipc::PolicyText> policiesOf(const ipc::ConnectWorker& m) {
  const std::string bytes = m.policies.take(ipc::kMaxWorkerPolicyBytes).value_or("");
  return ipc::decode<std::vector<ipc::PolicyText>>({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}).value_or(std::vector<ipc::PolicyText>{});
}

// The addresses that the page has asked the browser to connect shared workers to.
std::vector<std::string> connectionUrls(const Host& h) {
  std::vector<std::string> urls;
  for (const auto& m : h.toBrowserMessages) {
    if (const auto* c = std::get_if<ipc::ConnectWorker>(&m)) urls.push_back(addressOf(*c));
  }
  return urls;
}

}  // namespace

TEST(shared_worker_of_a_frame_of_another_origin_of_the_same_site_connects) {
  Host h({400, 300, 1}, true);
  h.load("<iframe src=https://sub.example.com/in></iframe>");
  h.respond(frameFetch(h, "https://sub.example.com/in"), "text/html", "<script>new SharedWorker('https://sub.example.com/w.js')</script>");
  h.settle();
  const auto urls = connectionUrls(h);
  EXPECT_EQ(urls.size(), size_t{1});
  if (urls.size() == 1) EXPECT_EQ(urls[0], "https://sub.example.com/w.js");
}

TEST(shared_worker_under_upgrade_insecure_asks_for_the_secure_address) {
  Host h({400, 300, 1}, true);
  h.page.onResponseStart({0, "http://example.com/dir/page", 200, "text/html", "utf-8", "", {{"Content-Security-Policy", "upgrade-insecure-requests"}}});
  h.send("<script>var s = new SharedWorker('http://example.com/w.js'); s.onerror = () => console.log('error')</script>");
  h.end();
  h.settle();
  const auto urls = connectionUrls(h);
  EXPECT_EQ(urls.size(), size_t{1});
  if (urls.size() == 1) EXPECT_EQ(urls[0], "https://example.com/w.js");
}

TEST(message_posted_in_unload_to_a_child_frame_is_not_delivered_after_a_reload) {
  // A frame posts to its child while its own document goes away. The child's document is then not fully active.
  WithScripts h;
  h.load("<!DOCTYPE html><iframe id=f src=in></iframe>");
  h.respond(frameFetch(h, "https://example.com/dir/in"), "text/html",
            "<iframe id=c src=child></iframe><script>addEventListener('unload', () => c.contentWindow.postMessage('late', '*'))</script>");
  h.settle();
  h.respond(frameFetch(h, "https://example.com/dir/child"), "text/html", "<script>addEventListener('message', e => console.log('got ' + e.data))</script>");
  h.settle();
  h.page.context()->runUrl("javascript:f.contentWindow.location.reload(); void 0");
  h.settle();
  // The reloaded frame's own document is the last one asked for.
  FetchId again = 0;
  for (const StartFetch& f : h.fetches) {
    if (f.kind == FetchKind::Document && f.url == "https://example.com/dir/in") again = f.fetch;
  }
  EXPECT(again != 0);
  if (again != 0) h.respond(again, "text/html", "<p>again</p>");
  h.runPosted();
  h.settle();
  EXPECT(h.said().find("got late") == std::string::npos);
}

namespace {

// The last connection to a shared worker that the page has asked the browser for.
const ipc::ConnectWorker* lastConnection(const Host& h) {
  const ipc::ConnectWorker* found = nullptr;
  for (const auto& m : h.toBrowserMessages) {
    if (const auto* c = std::get_if<ipc::ConnectWorker>(&m)) {
      found = c;
    }
  }
  return found;
}

}  // namespace

TEST(shared_worker_from_blob_sends_the_bytes_and_type_of_the_blob) {
  Host h({400, 300, 1}, true);
  h.load("<script>new SharedWorker(URL.createObjectURL(new Blob(['postMessage(1)'], {type: 'text/javascript'})))</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(addressOf(*m).starts_with("blob:https://example.com/"));
  EXPECT(m->source.small == "postMessage(1)");
  EXPECT_EQ(m->mimeType, "text/javascript");
}

TEST(shared_worker_from_a_revoked_blob_sends_no_bytes) {
  Host h({400, 300, 1}, true);
  h.load("<script>const u = URL.createObjectURL(new Blob(['x'])); URL.revokeObjectURL(u); new SharedWorker(u)</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(m->source.small.empty() && m->source.large.empty());
}

TEST(shared_worker_from_data_sends_the_policies_of_the_page) {
  Host h({400, 300, 1}, true);
  h.load("<meta http-equiv=content-security-policy content=\"script-src 'self' 'unsafe-inline' data:\"><script>new SharedWorker('data:text/javascript,1')</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(addressOf(*m).starts_with("data:"));
  EXPECT(m->source.small.empty() && m->source.large.empty());
  const auto policies = policiesOf(*m);
  EXPECT(!policies.empty());
  if (!policies.empty()) {
    EXPECT(policies[0].text.find("script-src") != std::string::npos);
  }
}

TEST(shared_worker_host_runs_the_blob_it_was_given) {
  Host h({400, 300, 1}, true);
  h.page.startAsHost("https://example.com/");
  bindings::SharedRequest request{.url = "blob:https://example.com/id", .name = "b", .source = std::string("onconnect = e => console.log('blob ' + e.ports.length)")};
  int failed = 0;
  h.page.runSharedWorker(request, bindings::WorkerHandler{.onFailed = [&] { ++failed; }, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  auto [early, script] = makeChannel();
  h.page.acceptConnection(script);
  EXPECT_EQ(h.hear(1), "blob 1");
  EXPECT_EQ(failed, 0);
}

TEST(shared_worker_host_runs_the_data_it_was_given) {
  Host h({400, 300, 1}, true);
  h.page.startAsHost("data:,");
  bindings::SharedRequest request{.url = "data:text/javascript,onconnect = e => console.log('data ' + e.ports.length)", .name = "d",
                                  .source = std::string("onconnect = e => console.log('data ' + e.ports.length)"), .mimeType = "text/javascript"};
  h.page.runSharedWorker(request, bindings::WorkerHandler{.onFailed = [] {}, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  auto [early, script] = makeChannel();
  h.page.acceptConnection(script);
  EXPECT_EQ(h.hear(1), "data 1");
}

TEST(shared_worker_host_of_a_revoked_blob_fails) {
  Host h({400, 300, 1}, true);
  h.page.startAsHost("https://example.com/");
  int failed = 0;
  bindings::SharedRequest request{.url = "blob:https://example.com/gone", .name = "g"};
  h.page.runSharedWorker(request, bindings::WorkerHandler{.onFailed = [&] { ++failed; }, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  h.runPosted();
  h.settle();
  EXPECT_EQ(failed, 1);
}

TEST(shared_worker_with_a_name_of_100_kb_is_an_error_and_the_page_lives) {
  Host h({400, 300, 1}, true);
  h.load("<script>const n = 'x'.repeat(100 * 1024); const s = new SharedWorker('w.js', n);"
         " s.onerror = () => console.log('error'); console.log('after')</script>");
  const std::string said = h.hear(2);
  EXPECT(said.find("error") != std::string::npos);
  EXPECT(said.find("after") != std::string::npos);
  EXPECT_EQ(connectionsAsked(h), 0);
}

TEST(shared_worker_from_a_200_kb_data_address_sends_all_of_it) {
  Host h({400, 300, 1}, true);
  h.load("<meta http-equiv=content-security-policy content=\"script-src 'self' 'unsafe-inline' data:\">"
         "<script>new SharedWorker('data:text/javascript,' + 'x'.repeat(200 * 1024))</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(addressOf(*m).size() > 200 * 1024);
  EXPECT(!policiesOf(*m).empty());
}

TEST(shared_worker_from_blob_sends_the_referrer_policy_of_the_page) {
  Host h({400, 300, 1}, true);
  h.load("<meta name=referrer content=no-referrer><script>"
         "new SharedWorker(URL.createObjectURL(new Blob(['onconnect = () => {}'], {type: 'text/javascript'})))</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(m->referrerPolicy == url::ReferrerPolicy::NoReferrer);
}

TEST(shared_worker_from_data_sends_the_referrer_policy_of_the_page) {
  Host h({400, 300, 1}, true);
  h.load("<meta name=referrer content=origin>"
         "<meta http-equiv=content-security-policy content=\"script-src 'self' 'unsafe-inline' data:\">"
         "<script>new SharedWorker('data:text/javascript,1')</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(m->referrerPolicy == url::ReferrerPolicy::Origin);
}

TEST(shared_worker_from_blob_sends_the_referrer_policy_in_force_at_the_call) {
  Host h({400, 300, 1}, true);
  h.load("<meta name=referrer content=no-referrer><script>"
         "const meta = document.createElement('meta'); meta.name = 'referrer'; meta.content = 'origin';"
         "document.head.append(meta);"
         "new SharedWorker(URL.createObjectURL(new Blob(['onconnect = () => {}'], {type: 'text/javascript'})))</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(m->referrerPolicy == url::ReferrerPolicy::Origin);
}

TEST(shared_worker_from_blob_of_a_page_without_referrer_policy_sends_the_default) {
  Host h({400, 300, 1}, true);
  h.load("<script>new SharedWorker(URL.createObjectURL(new Blob(['onconnect = () => {}'], {type: 'text/javascript'})))</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(m->referrerPolicy == url::ReferrerPolicy::Default);
}

TEST(shared_worker_of_an_http_address_sends_no_referrer_policy_of_the_page) {
  Host h({400, 300, 1}, true);
  h.load("<meta name=referrer content=no-referrer><script>new SharedWorker('w.js')</script>");
  h.settle();
  const ipc::ConnectWorker* m = lastConnection(h);
  EXPECT(m != nullptr);
  if (m == nullptr) return;
  EXPECT(m->referrerPolicy == url::ReferrerPolicy::Default);
}

TEST(shared_worker_host_of_a_blob_fetches_with_the_referrer_policy_it_was_given) {
  Host h({400, 300, 1}, true);
  h.page.startAsHost("https://example.com/");
  bindings::SharedRequest request{.url = "blob:https://example.com/id",
                                  .name = "r",
                                  .source = std::string("fetch('https://other.example/x').catch(() => {})"),
                                  .referrerPolicy = url::ReferrerPolicy::NoReferrer};
  h.page.runSharedWorker(request, bindings::WorkerHandler{.onFailed = [] {}, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  waitFor(h, [&] { return !h.fetches.empty(); });
  EXPECT(!h.fetches.empty());
  if (h.fetches.empty()) return;
  EXPECT(h.fetches.back().kind == FetchKind::Fetch);
  EXPECT(h.fetches.back().referrerPolicy == url::ReferrerPolicy::NoReferrer);
}

// ---- Service workers: the page side ----

namespace {

// The first message of a kind that the page has sent to the browser.
template <typename T>
const T* firstSent(const Host& h) {
  for (const auto& m : h.toBrowserMessages) {
    if (const T* t = std::get_if<T>(&m)) return t;
  }
  return nullptr;
}

// A page that may have service workers, as a process does once the browser side is connected.
struct ServiceHost : ScriptHost {
  bool hasServiceWorkers() override { return true; }
};

}  // namespace

TEST(service_page_asks_for_its_client_and_waits_for_the_answer) {
  ServiceHost h;
  h.start("https://example.com/app/");
  const auto* add = firstSent<ipc::AddServiceClient>(h);
  EXPECT(add != nullptr);
  if (add) {
    EXPECT_EQ(add->document, uint32_t{0});
    EXPECT_EQ(add->url, std::string("https://example.com/app/"));
    EXPECT(!add->isNested);
  }
  // The script waits for the answer, and so does everything after it. Nothing runs before the timer or ClientAdded.
  h.send("<script>console.log('ran')</script>");
  EXPECT_EQ(h.said(), "");
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "client-1"});
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "ran");
}

TEST(service_page_goes_on_without_an_answer_after_the_wait) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<script>console.log('ran anyway')</script>");
  EXPECT_EQ(h.said(), "");
  // settle() runs the timer of the wait, which is the two seconds without an answer.
  h.end();
  h.settle();
  EXPECT_EQ(h.said(), "ran anyway");
}

TEST(service_page_without_the_browser_side_has_no_client) {
  ScriptHost h;
  h.start("https://example.com/app/");
  EXPECT(firstSent<ipc::AddServiceClient>(h) == nullptr);
  h.send("<script>console.log('at once')</script>");
  EXPECT_EQ(h.said(), "at once");
}

TEST(service_page_closes_the_ports_of_a_message_for_a_document_that_is_gone) {
  ServiceHost h;
  h.start("https://example.com/app/");
  ipc::MessageFromServiceWorker m;
  m.document = 99;
  m.ports = {5, 6};
  h.page.messageFromServiceWorker(std::move(m));
  int closed = 0;
  for (const auto& t : h.toBrowserMessages) {
    if (const auto* c = std::get_if<ipc::ClosePort>(&t)) closed += (c->port == 5 || c->port == 6) ? 1 : 0;
  }
  EXPECT_EQ(closed, 2);
}

// ---- Service workers: the host of a worker, which runs the script on a thread of its own ----

namespace {

ipc::Bytes encodedInfo(const ipc::RegistrationInfo& info) {
  const std::vector<uint8_t> bytes = ipc::encode(info);
  return ipc::Bytes::of(std::string(bytes.begin(), bytes.end()));
}

}  // namespace

TEST(service_worker_host_runs_its_script_and_finishes_an_event_with_its_imports) {
  ServiceHost h;
  h.page.startAsHost("https://example.com/sw.js");
  const ipc::ServiceWorkerInfo version{.id = 9, .registration = 1, .stage = ipc::ServiceWorkerStage::Installing, .url = "https://example.com/sw.js"};
  const ipc::RegistrationInfo registration{.id = 1, .scope = "https://example.com/", .installing = {version}};
  std::atomic<int> failed{0};
  ipc::StartServiceWorker start;
  start.url = "https://example.com/sw.js";
  start.worker = 9;
  start.registration = encodedInfo(registration);
  const std::string script =
      "importScripts('/lib.js'); self.oninstall = e => { e.waitUntil(Promise.resolve()); }; console.log('started ' + typeof libLoaded);";
  start.source = ipc::Bytes::of(script);
  start.mimeType = "text/javascript";
  start.importCount = 1;
  h.page.runServiceWorker(start, bindings::WorkerHandler{.onFailed = [&failed] { ++failed; },
                                                          .onError = [](const bindings::ScriptError&) {},
                                                          .onEnd = [] {}});
  // The import comes after the start, and the script runs once it is in.
  h.page.storedImport(ipc::StoredImport{.url = "https://example.com/lib.js", .source = ipc::Bytes::of(std::string("var libLoaded = 1;"))});
  auto waitUntil = [&h](auto done) {
    for (int i = 0; i < 2000 && !done(); ++i) {
      h.runPosted();
      h.settle();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
  };
  EXPECT(waitUntil([&h] { return firstSent<ipc::ServiceWorkerReady>(h) != nullptr; }));
  EXPECT_EQ(failed.load(), 0);
  // An install event: its waitUntil() is settled, and the browser hears that it is over, without a failure.
  h.page.serviceWorkerEvent(ipc::ServiceWorkerEvent{.event = 3, .kind = ipc::ServiceWorkerEventKind::Install, .worker = {version}});
  EXPECT(waitUntil([&h] {
    for (const auto& m : h.toBrowserMessages) {
      if (const auto* d = std::get_if<ipc::ServiceWorkerEventDone>(&m); d && d->event == 3) return true;
    }
    return false;
  }));
  const auto* done = firstSent<ipc::ServiceWorkerEventDone>(h);
  EXPECT(done != nullptr);
  if (done) {
    EXPECT(done->isOk);
  }
}

// The imports of a service worker that installs. Each test starts a worker with one installing version.
namespace {
void startInstalling(ServiceHost& h, const std::string& script, ipc::ServiceWorkerCache cache = ipc::ServiceWorkerCache::Imports) {
  h.page.startAsHost("https://example.com/sw.js");
  const ipc::ServiceWorkerInfo version{.id = 9, .registration = 1, .stage = ipc::ServiceWorkerStage::Installing, .url = "https://example.com/sw.js"};
  const ipc::RegistrationInfo registration{.id = 1, .scope = "https://example.com/", .updateViaCache = cache, .installing = {version}};
  ipc::StartServiceWorker start;
  start.url = "https://example.com/sw.js";
  start.worker = 9;
  start.registration = encodedInfo(registration);
  start.source = ipc::Bytes::of(script);
  start.mimeType = "text/javascript";
  h.page.runServiceWorker(start, bindings::WorkerHandler{.onFailed = [] {}, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
}

// Runs the posted tasks until `done` is true of what the worker has logged so far, and returns that.
template <typename F>
std::string untilLogged(ServiceHost& h, F done) {
  std::string logged;
  for (int i = 0; i < 2000 && !done(logged); ++i) {
    h.runPosted();
    h.settle();
    logged += h.said();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return logged + h.said();
}
}  // namespace

// A script that is not JavaScript is refused by importScripts(), and is not kept for the next start.
TEST(service_worker_import_that_is_not_javascript_is_refused_and_not_kept) {
  ServiceHost h;
  startInstalling(h, "try { importScripts('/lib.js'); console.log('loaded') } catch (e) { console.log(e.name) }");
  EXPECT(h.waitForFetches(1));
  h.respond(1, "text/plain", "var x = 1;");
  const std::string logged = untilLogged(h, [](const std::string& s) { return s.find("Error") != std::string::npos || s.find("loaded") != std::string::npos; });
  EXPECT(logged.find("NetworkError") != std::string::npos);
  EXPECT(logged.find("loaded") == std::string::npos);
  EXPECT(firstSent<ipc::KeepImport>(h) == nullptr);
}

// A second import of the same address, during the installation, is answered from what was kept: no second request.
TEST(service_worker_second_import_during_installation_uses_the_kept_bytes) {
  ServiceHost h;
  startInstalling(h, "importScripts('/lib.js'); importScripts('/lib.js'); console.log('twice ' + libValue)");
  EXPECT(h.waitForFetches(1));
  h.respond(1, "text/javascript", "var libValue = 2;");
  const std::string logged = untilLogged(h, [](const std::string& s) { return s.find("twice") != std::string::npos; });
  EXPECT(logged.find("twice 2") != std::string::npos);
  EXPECT_EQ(h.fetches.size(), size_t{1});
  EXPECT(firstSent<ipc::KeepImport>(h) != nullptr);
}

// With updateViaCache "none", the imports of an installation are checked with the server.
TEST(service_worker_import_during_installation_with_update_via_cache_none_is_validated) {
  ServiceHost h;
  startInstalling(h, "importScripts('/lib.js')", ipc::ServiceWorkerCache::None);
  EXPECT(h.waitForFetches(1));
  EXPECT(h.fetches.at(0).cacheMode == ipc::CacheMode::Validate);
}

// With the default updateViaCache, the imports of an installation use the default cache mode.
TEST(service_worker_import_during_installation_with_default_update_via_cache_is_normal) {
  ServiceHost h;
  startInstalling(h, "importScripts('/lib.js')", ipc::ServiceWorkerCache::Imports);
  EXPECT(h.waitForFetches(1));
  EXPECT(h.fetches.at(0).cacheMode == ipc::CacheMode::Normal);
}

// ---- Service workers: ports of messages ----

namespace {

constexpr size_t kNone = static_cast<size_t>(-1);

ipc::ServiceWorkerInfo versionInfo() {
  return ipc::ServiceWorkerInfo{.id = 9, .registration = 1, .stage = ipc::ServiceWorkerStage::Activated, .url = "https://example.com/sw.js"};
}

// Gives the page a controller, the version 9, as the browser does once the page is a client.
void withController(ServiceHost& h) {
  // The version has to be known from its registration, as the browser tells it, before it can be a controller.
  const ipc::RegistrationInfo registration{.id = 1, .scope = "https://example.com/app/", .active = {versionInfo()}};
  h.page.registrationChanged(ipc::RegistrationChanged{.registration = 1, .info = encodedInfo(registration)});
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "client-1"});
  h.page.controllerChanged(ipc::ControllerChanged{.document = 0, .controller = {versionInfo()}});
  // The notices are applied as tasks of the page.
  h.runPosted();
  h.settle();
}

// The text of a message that a page sends for "hi" to its controller. The browser gives such a message back as it is.
std::string helloText() {
  ServiceHost h;
  h.start("https://example.com/app/");
  withController(h);
  h.send("<script>navigator.serviceWorker.controller.postMessage('hi')</script>");
  h.end();
  h.settle();
  for (const auto& m : h.toBrowserMessages) {
    if (const auto* p = std::get_if<ipc::PostToServiceWorker>(&m)) {
      if (auto text = p->message.take(ipc::kMaxServiceWorkerMessage)) return *text;
    }
  }
  return {};
}

// Runs the posted tasks and the timers until `done` says so, or for long enough.
bool runUntil(Host& h, const std::function<bool()>& done) {
  for (int i = 0; i < 2000 && !done(); ++i) {
    h.runPosted();
    h.settle();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return done();
}

// The index of the first message to the browser from `from` on that sends on `port`; kNone if there is none.
size_t sentToPortFrom(const Host& h, ipc::PortId port, size_t from) {
  for (size_t i = from; i < h.toBrowserMessages.size(); ++i) {
    if (const auto* s = std::get_if<ipc::SendToPort>(&h.toBrowserMessages[i]); s && s->port == port) return i;
  }
  return kNone;
}

// Starts `script` as the service worker of this host, and waits until it is ready.
bool startHostWorker(ServiceHost& h, const std::string& script) {
  h.page.startAsHost("https://example.com/sw.js");
  const ipc::ServiceWorkerInfo installing{.id = 9, .registration = 1, .stage = ipc::ServiceWorkerStage::Installing, .url = "https://example.com/sw.js"};
  const ipc::RegistrationInfo registration{.id = 1, .scope = "https://example.com/", .installing = {installing}};
  ipc::StartServiceWorker start;
  start.url = "https://example.com/sw.js";
  start.worker = 9;
  start.registration = encodedInfo(registration);
  start.source = ipc::Bytes::of(script);
  start.mimeType = "text/javascript";
  start.importCount = 0;
  h.page.runServiceWorker(start, bindings::WorkerHandler{.onFailed = [] {}, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  return runUntil(h, [&h] { return firstSent<ipc::ServiceWorkerReady>(h) != nullptr; });
}

}  // namespace

// Ports that a message from the worker carries: the browser numbers them, and the page gives them to the script.
TEST(service_page_gets_and_sends_ports_of_a_message_from_its_worker) {
  const std::string hi = helloText();
  EXPECT(!hi.empty());
  ServiceHost h;
  h.start("https://example.com/app/");
  withController(h);
  h.send("<script>navigator.serviceWorker.onmessage = e => { console.log('ports ' + e.ports.length); const p = e.ports[0];"
         " p.onmessage = f => console.log('in ' + f.data); p.start(); p.postMessage('out'); }</script>");
  h.end();
  h.settle();
  // The browser numbers the ports of a message to the page from kFirstGivenPort on.
  ipc::MessageFromServiceWorker m;
  m.document = 0;
  m.source = {versionInfo()};
  m.message = ipc::Bytes::of(hi);
  m.ports = {ipc::kFirstGivenPort + 55};
  h.page.messageFromServiceWorker(std::move(m));
  EXPECT(runUntil(h, [&h] { return sentToPortFrom(h, ipc::kFirstGivenPort + 55, 0) != kNone; }));
  EXPECT_EQ(h.said(), "ports 1");
  // What the browser sends on the port reaches the script.
  h.ports.onPortMessage({.port = ipc::kFirstGivenPort + 55, .message = ipc::Bytes::of(hi), .ports = {}});
  h.runPosted();
  h.settle();
  EXPECT_EQ(h.said(), "in hi");
}

// Ports in a ServiceWorkerEvent of a worker of this host: the worker gets one, and what it sends on it goes to the browser.
TEST(service_worker_event_with_a_port_gives_the_worker_a_port_that_sends_back) {
  const std::string hi = helloText();
  ServiceHost h;
  EXPECT(startHostWorker(h, "self.onmessage = e => e.ports[0].postMessage('back ' + e.data);"));
  h.page.serviceWorkerEvent(ipc::ServiceWorkerEvent{.event = 4,
                                                    .kind = ipc::ServiceWorkerEventKind::Message,
                                                    .message = ipc::Bytes::of(hi),
                                                    .ports = {ipc::kFirstGivenPort + 56},
                                                    .worker = {versionInfo()}});
  EXPECT(runUntil(h, [&h] { return sentToPortFrom(h, ipc::kFirstGivenPort + 56, 0) != kNone; }));
}

// A page: what it sends on a port right after the message that gives the port goes out after that message.
TEST(service_page_sends_on_a_port_only_after_the_message_that_gives_it) {
  ServiceHost h;
  h.start("https://example.com/app/");
  withController(h);
  h.send("<script>console.log('controller ' + (navigator.serviceWorker.controller !== null)); const c = new MessageChannel(); navigator.serviceWorker.controller.postMessage('carrier', [c.port2]); c.port1.postMessage('after');</script>");
  h.end();
  h.settle();
  h.runPosted();
  h.settle();
  size_t carrier = kNone, sent = kNone;
  ipc::PortId carried = 0;
  for (size_t i = 0; i < h.toBrowserMessages.size(); ++i) {
    const auto& m = h.toBrowserMessages[i];
    if (const auto* p = std::get_if<ipc::PostToServiceWorker>(&m)) {
      if (carrier == kNone && !p->ports.empty()) {
        carrier = i;
        carried = p->ports[0];
      }
    } else if (const auto* s = std::get_if<ipc::SendToPort>(&m)) {
      if (carrier != kNone && sent == kNone && s->port == carried) sent = i;
    }
  }
  EXPECT(carrier != kNone);
  EXPECT(sent != kNone);
  EXPECT(sent > carrier);
}

// Two messages from the worker, each with a port, while the ports of the worker send too: the numbers to the browser rise,
// and nothing for a port comes before the message that carries it.
TEST(service_worker_messages_with_ports_are_numbered_in_order_and_sent_after_their_carrier) {
  const std::string hi = helloText();
  ServiceHost h;
  EXPECT(startHostWorker(h, "self.onmessage = e => { const c = new MessageChannel(); e.source.postMessage('carrier ' + e.data, [c.port2]);"
                            " c.port1.postMessage('after ' + e.data); e.ports[0].postMessage('own ' + e.data); };"));
  const ipc::ClientInfo client{.id = "client-1", .url = "https://example.com/app/", .kind = ipc::ClientKind::Window};
  for (uint32_t i = 0; i < 2; ++i) {
    h.page.serviceWorkerEvent(ipc::ServiceWorkerEvent{.event = 10 + i,
                                                      .kind = ipc::ServiceWorkerEventKind::Message,
                                                      .message = ipc::Bytes::of(hi),
                                                      .ports = {ipc::kFirstGivenPort + 60 + i},
                                                      .client = {client},
                                                      .worker = {versionInfo()}});
  }
  EXPECT(runUntil(h, [&h] {
    size_t sends = 0;
    for (const auto& m : h.toBrowserMessages) sends += std::holds_alternative<ipc::SendToPort>(m) ? 1 : 0;
    return sends >= 4;
  }));
  std::vector<size_t> carriers;
  std::vector<ipc::PortId> carried;
  for (size_t i = 0; i < h.toBrowserMessages.size(); ++i) {
    if (const auto* c = std::get_if<ipc::PostToClient>(&h.toBrowserMessages[i]); c && !c->ports.empty()) {
      carriers.push_back(i);
      carried.push_back(c->ports[0]);
    }
  }
  EXPECT_EQ(carriers.size(), size_t{2});
  if (carriers.size() != 2) return;
  EXPECT(carried[0] < carried[1]);
  for (size_t k = 0; k < carriers.size(); ++k) {
    // The first message on the port is after its carrier, and there is one.
    EXPECT(sentToPortFrom(h, carried[k], 0) != kNone);
    EXPECT(sentToPortFrom(h, carried[k], 0) > carriers[k]);
  }
}

// A frame that is removed by a task of an earlier frame, during a registration change, is skipped, not used.
TEST(a_frame_removed_by_a_task_of_an_earlier_frame_is_skipped_by_a_registration_change) {
  ServiceHost h;
  h.start("https://example.com/app/");
  withController(h);
  h.send("<iframe id=one src=/one></iframe><iframe id=two src=/two></iframe>");
  h.end();
  h.settle();
  const FetchId one = frameFetch(h, "https://example.com/one"), two = frameFetch(h, "https://example.com/two");
  EXPECT(one != 0 && two != 0);
  if (one == 0 || two == 0 || h.documents.size() != 2) return;
  // The first frame removes the second when its controller goes away.
  h.respond(one, "text/html", "<script>navigator.serviceWorker.oncontrollerchange = () => { if (!navigator.serviceWorker.controller)"
                              " parent.document.getElementById('two').remove(); }</script>");
  h.respond(two, "text/html", "<p>two</p>");
  h.settle();
  const ipc::DocumentId oneDocument = h.documents[0].document, twoDocument = h.documents[1].document;
  h.page.controllerChanged(ipc::ControllerChanged{.document = oneDocument, .controller = {versionInfo()}});
  h.settle();
  // The registration is gone, so the controller of the first frame goes too. The second frame is then gone: nothing of it is used.
  h.page.registrationChanged(ipc::RegistrationChanged{.registration = 1});
  h.runPosted();
  h.settle();
  EXPECT(std::find(h.removed.begin(), h.removed.end(), twoDocument) != h.removed.end());
}

// A ServiceWorkerEvent whose worker never started cannot be delivered: its ports are closed at the browser.
TEST(service_worker_event_for_a_worker_that_never_started_closes_its_ports) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.page.serviceWorkerEvent(ipc::ServiceWorkerEvent{.event = 4,
                                                    .kind = ipc::ServiceWorkerEventKind::Message,
                                                    .ports = {ipc::kFirstGivenPort + 70},
                                                    .worker = {versionInfo()}});
  bool closed = false;
  for (const auto& m : h.toBrowserMessages) {
    if (const auto* c = std::get_if<ipc::ClosePort>(&m)) closed = closed || c->port == ipc::kFirstGivenPort + 70;
  }
  EXPECT(closed);
}

// Measures, and asserts nothing: run with TWB_MEASURE=1. A page of 50 inline scripts, loaded with the service worker path
// (the client is answered at once) and without it, median of 21 runs each.
TEST(measure_pages_with_fifty_scripts_with_and_without_service_workers) {
  if (std::getenv("TWB_MEASURE") == nullptr) return;
  std::string html = "<!DOCTYPE html><body>";
  for (int i = 0; i < 50; ++i) html += "<p>" + std::to_string(i) + "</p><script>var x" + std::to_string(i) + " = " + std::to_string(i) + ";</script>";
  auto timeOne = [&html](bool withWorkers) {
    const auto begin = std::chrono::steady_clock::now();
    if (withWorkers) {
      ServiceHost h;
      h.start("https://example.com/app/");
      h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "client-1"});
      h.send(html);
      h.end();
      h.settle();
    } else {
      ScriptHost h;
      h.start("https://example.com/app/");
      h.send(html);
      h.end();
      h.settle();
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
  };
  std::vector<double> without, with;
  for (int i = 0; i < 21; ++i) {
    without.push_back(timeOne(false));
    with.push_back(timeOne(true));
  }
  std::sort(without.begin(), without.end());
  std::sort(with.begin(), with.end());
  std::fprintf(stderr, "measure: 50 scripts, median without service workers %.2f ms, with the client answered at once %.2f ms\n",
               without[10], with[10]);
}

// ---- Frames whose whole response comes while they wait for ClientAdded ----

namespace {

// The fetch of the first document of a frame, which the page of the frame asks for.
FetchId documentFetch(const Host& h) {
  for (const StartFetch& f : h.fetches) {
    if (f.kind == FetchKind::Document) return f.fetch;
  }
  return 0;  // fetch numbers start at 1
}

// The document number of the first document of a frame: the frame's own fetch carries it.
DocumentId documentOf(const Host& h) {
  for (const StartFetch& f : h.fetches) {
    if (f.kind == FetchKind::Document) return f.frame;
  }
  return 0;
}

}  // namespace

TEST(frame_whose_response_came_while_it_waited_still_loads) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe src=/app/child></iframe><script>window.onload = () => console.log('parent load')</script>");
  h.end();
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  h.settle();
  // The frame asks for its page; the whole of it comes, and the parent lays out the frame, which still waits.
  const FetchId child = documentFetch(h);
  EXPECT(child != 0);
  if (child == 0) return;
  h.respond(child, "text/html", "");
  h.settle();
  const DocumentId document = documentOf(h);
  EXPECT(document != 0);
  if (document == 0) return;
  h.page.clientAdded(ipc::ClientAdded{.document = document, .id = "child"});
  h.settle();
  const std::string said = h.said();
  EXPECT(said.find("parent load") != std::string::npos);
  // The page and its frame are complete: the load of the frame has fired, which needs a layout after its end.
  EXPECT(h.page.isComplete());
}

TEST(script_run_by_the_end_of_the_wait_removes_its_frame) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe id=f src=/app/child></iframe><script>window.onload = () => console.log('parent load')</script>");
  h.end();
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  h.settle();
  const FetchId child = documentFetch(h);
  EXPECT(child != 0);
  if (child == 0) return;
  // The child's script removes its own frame from the parent, when its wait ends. Nothing of the child is used after that.
  h.respond(child, "text/html", "<script>parent.document.getElementById('f').remove(); console.log('removed')</script>");
  h.settle();
  const DocumentId document = documentOf(h);
  EXPECT(document != 0);
  if (document == 0) return;
  h.page.clientAdded(ipc::ClientAdded{.document = document, .id = "child"});
  h.settle();
  EXPECT(h.said().find("removed") != std::string::npos);
}

TEST(frame_of_the_same_site_has_a_service_worker_container) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe src=/app/child></iframe>");
  h.end();
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  h.settle();
  const FetchId child = documentFetch(h);
  EXPECT(child != 0);
  if (child == 0) return;
  h.respond(child, "text/html", "<script>console.log('nav ' + typeof navigator.serviceWorker)</script>");
  h.settle();
  const DocumentId document = documentOf(h);
  EXPECT(document != 0);
  if (document == 0) return;
  h.page.clientAdded(ipc::ClientAdded{.document = document, .id = "child"});
  h.settle();
  EXPECT_EQ(h.said(), "nav object");
}

// A frame of any kind has the container, as its script context is there; a JSON or a text frame has it too.
TEST(frames_of_other_kinds_have_a_service_worker_container) {
  for (const char* type : {"application/json", "text/plain"}) {
    ServiceHost h;
    h.start("https://example.com/app/");
    h.send("<iframe src=/app/child></iframe>");
    h.end();
    h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
    h.settle();
    const FetchId child = documentFetch(h);
    EXPECT(child != 0);
    if (child == 0) return;
    h.respond(child, type, "{\"a\": 1}");
    h.settle();
    const DocumentId document = documentOf(h);
    EXPECT(document != 0);
    if (document == 0) return;
    h.page.clientAdded(ipc::ClientAdded{.document = document, .id = "child"});
    h.settle();
    EXPECT(h.page.isComplete());
    // The frame has a container when it has sent AddServiceClient, which is made with the container.
    bool asked = false;
    for (const auto& m : h.toBrowserMessages) {
      if (const auto* a = std::get_if<ipc::AddServiceClient>(&m); a && a->document == document) asked = true;
    }
    EXPECT(asked);
  }
}

namespace {

// Runs the timers that start frames, but not the two seconds of a page's wait: that is the first timer, which the test ends
// itself. A frame that is waiting for its own answer is started here, as its response is only sent in the test.
void startFrames(ServiceHost& h) {
  if (h.timers.empty()) return;
  std::function<void()> wait = std::move(h.timers.front());
  h.timers.pop_front();
  while (!h.timers.empty()) {
    std::function<void()> task = std::move(h.timers.front());
    h.timers.pop_front();
    task();
  }
  h.timers.push_front(std::move(wait));
}

}  // namespace

// A sandboxed frame has no client, so it would run its scripts at once. Its message must still wait for the parent's own
// scripts, which set the listener after the frame.
TEST(sandboxed_frame_waits_for_the_scripts_of_a_page_that_waits) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe sandbox=allow-scripts src=/app/child></iframe><script>onmessage = e => console.log('got ' + e.data)</script>");
  h.end();
  startFrames(h);
  const FetchId child = frameFetch(h, "https://example.com/app/child");
  EXPECT(child != 0);
  if (child == 0) return;
  h.respond(child, "text/html", "<script>console.log('child ran'); parent.postMessage('hi', '*')</script>");
  // The message would be delivered now, before the parent has its listener, if the frame ran.
  h.runPosted();
  EXPECT_EQ(h.said(), "");
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  EXPECT_EQ(h.hear(2), "child ran|got hi");
}

// The same two levels deep: the frame inside a sandboxed frame posts to the page, two parents up.
TEST(sandboxed_frame_two_levels_deep_waits_for_the_scripts_of_a_page_that_waits) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe sandbox=allow-scripts src=/app/middle></iframe><script>onmessage = e => console.log('got ' + e.data)</script>");
  h.end();
  startFrames(h);
  const FetchId middle = frameFetch(h, "https://example.com/app/middle");
  EXPECT(middle != 0);
  if (middle == 0) return;
  h.respond(middle, "text/html", "<iframe sandbox=allow-scripts src=/app/deep></iframe>");
  startFrames(h);
  const FetchId deep = frameFetch(h, "https://example.com/app/deep");
  EXPECT(deep != 0);
  if (deep == 0) return;
  h.respond(deep, "text/html", "<script>console.log('deep ran'); parent.parent.postMessage(7, String.fromCharCode(42))</script>");
  h.runPosted();
  EXPECT_EQ(h.said(), "");
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  EXPECT_EQ(h.hear(2), "deep ran|got 7");
}

// When the parent's two seconds end without an answer, the frame goes on, and its message reaches the listener.
TEST(sandboxed_frame_goes_on_after_the_parent_gives_up_waiting) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe sandbox=allow-scripts src=/app/child></iframe><script>onmessage = e => console.log('got ' + e.data)</script>");
  h.end();
  startFrames(h);
  const FetchId child = frameFetch(h, "https://example.com/app/child");
  EXPECT(child != 0);
  if (child == 0) return;
  h.respond(child, "text/html", "<script>console.log('late ran'); parent.postMessage('late', '*')</script>");
  h.runPosted();
  EXPECT_EQ(h.said(), "");
  h.settle();  // the two seconds of the parent's wait
  EXPECT_EQ(h.hear(2), "late ran|got late");
}

// A script of the parent, run when its wait ends, removes the frame that waits for the parent. Nothing of the frame runs.
TEST(frame_removed_while_its_parent_waits_does_not_run) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe id=f sandbox=allow-scripts src=/app/child></iframe>"
         "<script>document.getElementById('f').remove(); onmessage = e => console.log('got ' + e.data)</script>");
  h.end();
  startFrames(h);
  const FetchId child = frameFetch(h, "https://example.com/app/child");
  EXPECT(child != 0);
  if (child == 0) return;
  h.respond(child, "text/html", "<script>console.log('child ran'); parent.postMessage('hi', '*')</script>");
  EXPECT_EQ(h.said(), "");
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  h.settle();
  h.runPosted();
  EXPECT_EQ(h.said(), "");
}

// A frame whose page is not waiting, here one answered already, runs its scripts at once.
TEST(sandboxed_frame_of_an_answered_page_runs_at_once) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe sandbox=allow-scripts src=/app/child></iframe>");
  h.end();
  h.page.clientAdded(ipc::ClientAdded{.document = 0, .id = "parent"});
  startFrames(h);
  const FetchId child = frameFetch(h, "https://example.com/app/child");
  EXPECT(child != 0);
  if (child == 0) return;
  h.respond(child, "text/html", "<script>console.log('at once')</script>");
  EXPECT_EQ(h.said(), "at once");
}

// A transferred ArrayBuffer goes to the service worker as a copy, and the sender's buffer is detached.
TEST(service_page_sends_a_transferred_buffer_to_its_controller) {
  ServiceHost h;
  h.start("https://example.com/app/");
  withController(h);
  h.send("<script>const ab = new Uint8Array([1, 2, 3]); navigator.serviceWorker.controller.postMessage(ab, [ab.buffer]);"
         " console.log('left ' + ab.byteLength)</script>");
  h.end();
  h.settle();
  h.runPosted();
  h.settle();
  EXPECT_EQ(h.said(), "left 0");
  EXPECT(firstSent<ipc::PostToServiceWorker>(h) != nullptr);
}


// ---- The Cache API: the router and the clients of documents, frames and workers ----

namespace {

// The tasks of one thread: a page, or the thread of a worker, which the test runs.
class TaskQueue {
 public:
  void post(std::function<void()> task) {
    const std::lock_guard lock(mutex_);
    tasks_.push_back(std::move(task));
  }
  // Runs what is queued, and what that queues. False if there was nothing.
  bool run() {
    bool any = false;
    for (;;) {
      std::function<void()> task;
      {
        const std::lock_guard lock(mutex_);
        if (tasks_.empty()) return any;
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task();
      any = true;
    }
  }

 private:
  std::mutex mutex_;
  std::deque<std::function<void()>> tasks_;
};

bindings::Poster postTo(TaskQueue& q) {
  return [&q](std::function<void()> task) { q.post(std::move(task)); };
}

// The thread of each handler value that has gone, as its destructor saw it.
std::vector<std::thread::id> gone;

// A value that a handler keeps: when the handler goes, it goes with this.
struct Probe {
  ~Probe() { gone.push_back(std::this_thread::get_id()); }
};

// A router whose browser side is what it has sent. The test is the page thread and the browser. Owner 1 is the rig's.
struct CacheRig {
  std::deque<ipc::RendererToBrowser> sent;
  renderer::CacheRouter router{[this](ipc::RendererToBrowser m) { sent.push_back(std::move(m)); }};
  TaskQueue page;
  std::shared_ptr<renderer::CacheHandlers> handlers = std::make_shared<renderer::CacheHandlers>();
  uint64_t number = 0;

  CacheRig() { router.addOwner(1, "https://example.com", postTo(page), handlers); }

  template <typename T>
  std::vector<const T*> all() const {
    std::vector<const T*> out;
    for (const auto& m : sent) {
      if (const auto* t = std::get_if<T>(&m)) out.push_back(t);
    }
    return out;
  }
  // The request number of the last call or put that has been sent.
  uint32_t lastRequest() const {
    uint32_t request = 0;
    for (const auto& m : sent) {
      if (const auto* c = std::get_if<ipc::CacheCall>(&m)) request = c->request;
      if (const auto* p = std::get_if<ipc::CachePut>(&m)) request = p->request;
    }
    return request;
  }
  // A call of owner 1, with its handler kept here.
  void call(ipc::CacheCall m, bindings::CacheHandler h) {
    const uint64_t n = ++number;
    handlers->handlers.emplace(n, std::move(h));
    router.call(1, std::move(m), n);
  }
};

ipc::CacheAnswer answerTo(uint32_t request, ipc::CacheId cache = 0, ipc::CacheError error = ipc::CacheError::None) {
  return ipc::CacheAnswer{.request = request, .error = error, .value = cache != 0, .cache = cache};
}

ipc::CacheCall callOf(ipc::CacheOp op) { return ipc::CacheCall{.op = op}; }
ipc::CacheCall openCall() { return callOf(ipc::CacheOp::Open); }

// The caches of a document with the page thread as its own: calls go straight to the router.
renderer::CacheClientOf::Ask directAsk(CacheRig& r) {
  return [&r](std::function<void(renderer::CacheRouter&)> task) { task(r.router); };
}

// Runs `body` on a thread of its own, as a worker does, with a client whose calls go to the router of the rig. The test is
// the page thread: it answers what the router sends, as the browser does, until the thread is done. `reply` gives the
// answer to a call.
template <typename Body, typename Reply>
void onWorkerThread(CacheRig& r, Body body, Reply reply) {
  std::atomic<bool> done{false};
  std::thread thread([&] {
    TaskQueue worker;
    {
      renderer::CacheClientOf client([&r](std::function<void(renderer::CacheRouter&)> task) {
        r.page.post([&r, task] { task(r.router); });
      }, "https://example.com", postTo(worker));
      body(client, worker);
    }
    done = true;
  });
  size_t answered = 0;
  while (!done) {
    r.page.run();
    const auto calls = r.all<ipc::CacheCall>();
    for (; answered < calls.size(); ++answered) r.router.onAnswer(reply(*calls[answered]));
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  thread.join();
  r.page.run();
  // The calls that were made when the thread had ended are answered now: the owner is gone, so nothing runs for them.
  const auto calls = r.all<ipc::CacheCall>();
  for (; answered < calls.size(); ++answered) r.router.onAnswer(reply(*calls[answered]));
  r.page.run();
}

// Runs the worker's own tasks until `done` says so.
template <typename Done>
void waitOnWorker(TaskQueue& worker, Done done) {
  for (int i = 0; i < 20000 && !done(); ++i) {
    worker.run();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

}  // namespace

// The calls name their origin and their numbers, in order, and the handlers run on the page in order.
TEST(cache_calls_name_their_origin_and_number_in_order_and_handlers_run_in_order) {
  CacheRig r;
  std::vector<std::string> log;
  r.call(callOf(ipc::CacheOp::Has), {.onAnswer = [&](const ipc::CacheAnswer&) { log.push_back("has"); }});
  r.call(callOf(ipc::CacheOp::Names), {.onAnswer = [&](const ipc::CacheAnswer&) { log.push_back("names"); }});
  const auto calls = r.all<ipc::CacheCall>();
  EXPECT_EQ(calls.size(), size_t{2});
  if (calls.size() == 2) {
    EXPECT_EQ(calls[0]->request, 1u);
    EXPECT_EQ(calls[1]->request, 2u);
    EXPECT_EQ(calls[0]->origin, std::string("https://example.com"));
    EXPECT(calls[1]->op == ipc::CacheOp::Names);
  }
  r.router.onAnswer(answerTo(1));
  r.router.onAnswer(answerTo(2));
  EXPECT(log.empty());  // never during the call
  r.page.run();
  EXPECT(log.size() == 2 && log[0] == "has" && log[1] == "names");
}

// Put: all entries share one number and say how many there are.
TEST(cache_put_entries_share_one_number_and_count) {
  CacheRig r;
  r.router.put(1, std::vector<ipc::CachePut>(3), 1);
  const auto puts = r.all<ipc::CachePut>();
  EXPECT_EQ(puts.size(), size_t{3});
  for (const auto* p : puts) {
    EXPECT_EQ(p->request, 1u);
    EXPECT_EQ(p->count, 3u);
    EXPECT(p->origin == "https://example.com");
  }
}

// Forty results come in batches: after each 16 the router asks for more, and every result reaches the handler in order.
TEST(cache_results_come_in_batches_and_all_are_delivered) {
  CacheRig r;
  std::vector<std::string> log;
  r.call(callOf(ipc::CacheOp::Keys),
         {.onFound = [&](std::shared_ptr<const ipc::CacheFound> f) { log.push_back("found " + std::to_string(f->request)); },
          .onAnswer = [&](const ipc::CacheAnswer&) { log.push_back("answer"); }});
  const uint32_t request = r.lastRequest();
  for (int i = 0; i < 40; ++i) {
    r.router.onFound(ipc::CacheFound{.request = request});
    if (i == 15) EXPECT_EQ(r.all<ipc::MoreCached>().size(), size_t{1});
  }
  EXPECT_EQ(r.all<ipc::MoreCached>().size(), size_t{2});
  r.page.run();
  EXPECT_EQ(log.size(), size_t{40});
  r.router.onAnswer(answerTo(request));
  r.page.run();
  EXPECT_EQ(log.size(), size_t{41});
  EXPECT(!log.empty() && log.back() == "answer");
}

// An owner that has ended: what it has open is released once each, and nothing more comes to it. An Open that is answered
// later is released as well.
TEST(cache_owner_that_ended_releases_what_it_has_open_once) {
  CacheRig r;
  std::vector<std::string> log;
  auto handler = [&](std::string name) {
    return bindings::CacheHandler{.onAnswer = [&log, name](const ipc::CacheAnswer&) { log.push_back(name); }};
  };
  r.call(openCall(), handler("a"));
  r.router.onAnswer(answerTo(r.lastRequest(), 5));
  r.call(openCall(), handler("b"));
  r.router.onAnswer(answerTo(r.lastRequest(), 5));
  r.call(openCall(), handler("c"));  // still pending when the owner ends
  r.router.endOwner(1);
  EXPECT_EQ(r.all<ipc::ReleaseCache>().size(), size_t{2});
  r.router.onAnswer(answerTo(r.lastRequest(), 6));
  r.router.release(1, 5);  // the owner is gone: nothing more is sent
  r.router.endOwner(1);
  r.page.run();
  const auto releases = r.all<ipc::ReleaseCache>();
  EXPECT_EQ(releases.size(), size_t{3});
  size_t of5 = 0, of6 = 0;
  for (const auto* x : releases) {
    of5 += x->cache == 5;
    of6 += x->cache == 6;
  }
  EXPECT_EQ(of5, size_t{2});
  EXPECT_EQ(of6, size_t{1});
  EXPECT(log.size() == 2 && log[0] == "a" && log[1] == "b");  // only the answers that came before the end
}

// An open cache that the owner releases itself is sent once, and a second release is nothing.
TEST(cache_release_of_a_living_owner_is_sent_once_per_open) {
  CacheRig r;
  r.call(openCall(), {});
  r.router.onAnswer(answerTo(r.lastRequest(), 5));
  r.router.release(1, 5);
  r.router.release(1, 5);
  EXPECT_EQ(r.all<ipc::ReleaseCache>().size(), size_t{1});
  r.router.endOwner(1);
  EXPECT_EQ(r.all<ipc::ReleaseCache>().size(), size_t{1});
}

// Results of an owner that has ended are dropped, but the batches still get their MoreCached, or the browser would wait.
TEST(cache_results_of_an_ended_owner_are_dropped_but_batches_go_on) {
  CacheRig r;
  bool ran = false;
  r.call(callOf(ipc::CacheOp::MatchAll), {.onFound = [&](auto) { ran = true; }, .onAnswer = [&](const ipc::CacheAnswer&) { ran = true; }});
  const uint32_t request = r.lastRequest();
  r.router.endOwner(1);
  for (int i = 0; i < 16; ++i) r.router.onFound(ipc::CacheFound{.request = request});
  r.router.onAnswer(answerTo(request));
  r.page.run();
  EXPECT(!ran);
  EXPECT_EQ(r.all<ipc::MoreCached>().size(), size_t{1});
}

// The handler values go on the thread of their owner, when they are answered, when the owner ends with calls open, and
// when the answer races the end: the router never holds them.
TEST(cache_handlers_are_destroyed_on_the_owner_thread) {
  const std::thread::id self = std::this_thread::get_id();
  gone.clear();
  {
    CacheRig r;
    auto probe = std::make_shared<Probe>();
    r.call(callOf(ipc::CacheOp::Has), {.onAnswer = [probe](const ipc::CacheAnswer&) {}});
    probe.reset();
    r.router.onAnswer(answerTo(r.lastRequest()));
    r.page.run();
    EXPECT_EQ(gone.size(), size_t{1});
    EXPECT(gone.size() == 1 && gone[0] == self);
  }
  gone.clear();
  {
    CacheRig r;
    auto ask = directAsk(r);
    {
      renderer::CacheClientOf client(ask, "https://example.com", postTo(r.page));
      auto probe = std::make_shared<Probe>();
      client.call(openCall(), {.onAnswer = [probe](const ipc::CacheAnswer&) {}});
    }
    EXPECT_EQ(gone.size(), size_t{1});
    EXPECT(gone.size() == 1 && gone[0] == self);
    const uint32_t request = r.lastRequest();
    r.router.onAnswer(answerTo(request, 7));  // comes after the end: released, and no handler is run
    r.page.run();
    EXPECT_EQ(r.all<ipc::ReleaseCache>().size(), size_t{1});
  }
  gone.clear();
  {
    // The answer races the end: it is posted before the client ends, and runs after it.
    CacheRig r;
    auto ask = directAsk(r);
    bool ran = false;
    {
      renderer::CacheClientOf client(ask, "https://example.com", postTo(r.page));
      auto probe = std::make_shared<Probe>();
      client.call(callOf(ipc::CacheOp::Has), {.onAnswer = [probe, &ran](const ipc::CacheAnswer&) { ran = true; }});
      probe.reset();
      r.router.onAnswer(answerTo(r.lastRequest()));
    }
    r.page.run();
    EXPECT(!ran);
    EXPECT_EQ(gone.size(), size_t{1});
    EXPECT(gone.size() == 1 && gone[0] == self);
  }
}

// A worker thread calls the caches through its client: the calls keep their order, and the handlers run on the worker's
// thread. Nothing is released that was not opened.
TEST(worker_thread_calls_reach_the_browser_in_order) {
  CacheRig r;
  std::vector<std::string> log;  // of the worker's thread only
  std::thread::id workerId, handlerId;
  onWorkerThread(
      r,
      [&](renderer::CacheClientOf& client, TaskQueue& worker) {
        workerId = std::this_thread::get_id();
        auto handler = [&](std::string name) {
          return bindings::CacheHandler{.onAnswer = [&log, &handlerId, name](const ipc::CacheAnswer&) {
            log.push_back(name);
            handlerId = std::this_thread::get_id();
          }};
        };
        client.call(callOf(ipc::CacheOp::Has), handler("first"));
        client.call(callOf(ipc::CacheOp::Names), handler("second"));
        waitOnWorker(worker, [&] { return log.size() == 2; });
      },
      [](const ipc::CacheCall& c) { return answerTo(c.request); });
  r.page.run();
  const auto calls = r.all<ipc::CacheCall>();
  EXPECT_EQ(calls.size(), size_t{2});
  EXPECT(log.size() == 2 && log[0] == "first" && log[1] == "second");
  EXPECT(handlerId == workerId);
  EXPECT(r.all<ipc::ReleaseCache>().empty());
}

// A worker that ends with a cache open: the cache is released once, and its last answer does not reach the handler.
TEST(worker_that_ends_with_a_cache_open_releases_it_once) {
  CacheRig r;
  int answers = 0;
  onWorkerThread(
      r,
      [&](renderer::CacheClientOf& client, TaskQueue& worker) {
        client.call(openCall(), {.onAnswer = [&](const ipc::CacheAnswer&) { ++answers; }});
        waitOnWorker(worker, [&] { return answers == 1; });
      },
      [](const ipc::CacheCall& c) { return answerTo(c.request, 9); });
  EXPECT_EQ(answers, 1);
  const auto releases = r.all<ipc::ReleaseCache>();
  EXPECT_EQ(releases.size(), size_t{1});
  EXPECT(releases.size() == 1 && releases[0]->cache == 9);
}

// The handlers of a worker's thread go on that thread: the answered one when it is answered, and the pending one when the
// worker ends with it open.
TEST(worker_handlers_are_destroyed_on_the_worker_thread) {
  CacheRig r;
  gone.clear();
  std::thread::id workerId;
  bool answered = false;
  onWorkerThread(
      r,
      [&](renderer::CacheClientOf& client, TaskQueue& worker) {
        workerId = std::this_thread::get_id();
        auto first = std::make_shared<Probe>();
        auto second = std::make_shared<Probe>();
        client.call(callOf(ipc::CacheOp::Has), {.onAnswer = [first, &answered](const ipc::CacheAnswer&) { answered = true; }});
        waitOnWorker(worker, [&] { return answered; });
        client.call(openCall(), {.onAnswer = [second](const ipc::CacheAnswer&) {}});  // pending when the worker ends
      },
      [](const ipc::CacheCall& c) { return answerTo(c.request, 4); });
  EXPECT_EQ(gone.size(), size_t{2});
  bool allOnWorker = gone.size() == 2;
  for (const auto& id : gone) allOnWorker = allOnWorker && id == workerId;
  EXPECT(allOnWorker);
  EXPECT_EQ(r.all<ipc::ReleaseCache>().size(), size_t{1});
}

// ---- Documents, frames and workers through their clients ----

namespace {

// The request number of the first call of the caches that the browser has heard of with this origin, or 0.
uint32_t callFrom(const Host& h, const std::string& origin) {
  for (const auto& m : h.toBrowserMessages) {
    if (const auto* c = std::get_if<ipc::CacheCall>(&m); c && c->origin == origin) return c->request;
  }
  return 0;
}

// Runs the page and its workers until a call of the caches from this origin has been heard of.
uint32_t waitForCallFrom(Host& h, const std::string& origin) {
  for (int i = 0; i < 2000; ++i) {
    h.runPosted();
    h.settle();
    if (const uint32_t request = callFrom(h, origin)) return request;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return 0;
}

size_t releasesOf(const Host& h, ipc::CacheId cache) {
  size_t n = 0;
  for (const auto& m : h.toBrowserMessages) {
    if (const auto* r = std::get_if<ipc::ReleaseCache>(&m); r && r->cache == cache) ++n;
  }
  return n;
}

}  // namespace

// A document has caches for its origin when it is secure, has scripts and is of the site of the tab; on http, or without
// scripts, it has none.
TEST(document_caches_are_there_only_for_secure_scripted_pages) {
  ScriptHost h;
  h.start("https://example.com/dir/page");
  h.send("<p>x</p>");
  h.end();
  h.settle();
  bindings::Client& client = h.page.context()->client();
  EXPECT(client.hasCaches());
  EXPECT(client.cacheClient() != nullptr);
  bool answered = false;
  client.cacheClient()->call(callOf(ipc::CacheOp::Has), {.onAnswer = [&](const ipc::CacheAnswer&) { answered = true; }});
  const uint32_t request = waitForCallFrom(h, "https://example.com");
  EXPECT_EQ(request, 1u);
  h.caches.onAnswer(answerTo(request));
  h.runPosted();
  EXPECT(answered);

  ScriptHost plain;
  plain.start("http://example.com/");
  plain.send("<p>x</p>");
  plain.end();
  plain.settle();
  EXPECT(!plain.page.context()->client().hasCaches());
  EXPECT(plain.page.context()->client().cacheClient() == nullptr);

  Host noScripts;
  noScripts.start("https://example.com/");
  noScripts.send("<p>x</p>");
  noScripts.end();
  noScripts.settle();
  EXPECT(noScripts.page.context() == nullptr);
}

// A page holds one document: a second response does not replace it, nor its caches.
TEST(second_response_in_a_page_does_not_replace_its_document_or_caches) {
  ScriptHost h;
  h.start("https://example.com/a");
  h.send("<p>a</p>");
  h.end();
  h.settle();
  auto* before = h.page.context();
  h.page.context()->client().cacheClient()->call(openCall(), {});
  h.caches.onAnswer(answerTo(waitForCallFrom(h, "https://example.com"), 5));
  h.runPosted();
  h.start("https://example.org/b");
  h.send("<p>b</p>");
  h.end();
  h.settle();
  EXPECT(before == h.page.context());
  EXPECT_EQ(releasesOf(h, 5), size_t{0});
}

// A same-site frame of another origin has its own caches, with its own origin.
TEST(same_site_frame_has_caches_of_its_own_origin) {
  Host h({400, 300, 1}, true);
  h.load("<iframe src=https://sub.example.com/in></iframe>");
  h.respond(frameFetch(h, "https://sub.example.com/in"), "text/html", "<script>caches.open('x')</script>");
  h.settle();
  EXPECT(waitForCallFrom(h, "https://sub.example.com") != 0);
  EXPECT_EQ(callFrom(h, "https://example.com"), uint32_t{0});
}

// A sandboxed frame has an opaque origin: its caches are there, but their calls fail, and nothing is sent.
TEST(sandboxed_frame_has_caches_whose_calls_fail) {
  Host h({400, 300, 1}, true);
  h.load("<iframe sandbox=\"allow-scripts\" src=https://sub.example.com/in></iframe>");
  h.respond(frameFetch(h, "https://sub.example.com/in"), "text/html",
            "<script>caches.open('x').catch(e => setTimeout(() => console.log(e.name), 0))</script>");
  EXPECT_EQ(h.hear(1), "SecurityError");
  EXPECT_EQ(callFrom(h, "null"), uint32_t{0});
  for (const auto& m : h.toBrowserMessages) EXPECT(!std::holds_alternative<ipc::CacheCall>(m));
}

// A frame that is removed with a call open: its one open cache is released once, when the answer comes.
TEST(frame_removed_with_a_call_open_releases_it_once) {
  Host h({400, 300, 1}, true);
  h.load("<iframe src=https://example.com/in></iframe>");
  h.respond(frameFetch(h, "https://example.com/in"), "text/html",
            "<script>caches.open('x'); setTimeout(() => parent.document.querySelector('iframe').remove(), 0)</script>");
  h.settle();
  const uint32_t request = waitForCallFrom(h, "https://example.com");
  EXPECT(request != 0);
  EXPECT_EQ(h.removed.size(), size_t{1});
  h.caches.onAnswer(answerTo(request, 7));
  h.runPosted();
  EXPECT_EQ(releasesOf(h, 7), size_t{1});
}

// A dedicated worker of a secure page: its call goes out with the origin of the page, and ending it with the cache open
// releases the cache once.
TEST(worker_caches_open_reaches_the_browser_and_is_released_once_at_the_end) {
  Host h({400, 300, 1}, true);
  h.load("<script>var w = new Worker(URL.createObjectURL(new Blob(['caches.open(\"w\").then(() => { postMessage(\"opened\"); close(); })']))); "
         "w.onmessage = e => console.log(e.data);</script>");
  const uint32_t request = waitForCallFrom(h, "https://example.com");
  EXPECT(request != 0);
  if (request == 0) return;
  h.caches.onAnswer(answerTo(request, 9));
  EXPECT_EQ(h.hear(1), "opened");
  for (int i = 0; i < 2000 && releasesOf(h, 9) == 0; ++i) {
    h.runPosted();
    h.settle();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  h.runPosted();
  EXPECT_EQ(releasesOf(h, 9), size_t{1});
}

// A reaction of a promise of the caches runs right after the task that settles it: the page has no timers to wait for.
TEST(cache_reaction_runs_without_any_other_event) {
  ScriptHost h;
  h.start("https://example.com/");
  h.send("<script>caches.has('x').then(() => console.log('reacted'))</script>");
  h.end();
  h.settle();
  const uint32_t request = waitForCallFrom(h, "https://example.com");
  EXPECT(request != 0);
  h.caches.onAnswer(answerTo(request, 0));
  h.runPosted();
  EXPECT_EQ(h.said(), "reacted");
}

// A frame whose reaction removes its own frame: the page is gone when the reaction is over, and nothing runs in it after.
TEST(frame_whose_reaction_removes_its_own_frame_is_safe) {
  Host h({400, 300, 1}, true);
  h.load("<iframe src=https://example.com/in></iframe>");
  h.respond(frameFetch(h, "https://example.com/in"), "text/html",
            "<script>caches.has('x').then(() => { parent.document.querySelector('iframe').remove(); console.log('after') })</script>");
  h.settle();
  const uint32_t request = waitForCallFrom(h, "https://example.com");
  EXPECT(request != 0);
  h.caches.onAnswer(answerTo(request, 0));
  h.runPosted();
  h.settle();
  EXPECT_EQ(h.removed.size(), size_t{1});
}


// An ordinary srcdoc frame of a secure page is a secure context with the origin of its page: its caches are there.
TEST(srcdoc_frame_of_a_secure_page_has_caches_of_the_inherited_origin) {
  Host h({400, 300, 1}, true);
  h.load("<iframe srcdoc=\"<script>console.log(isSecureContext); caches.open('x')</script>\"></iframe>");
  EXPECT(waitForCallFrom(h, "https://example.com") != 0);
  EXPECT_EQ(h.said(), "true");
}

// A sandboxed srcdoc frame has an opaque origin: its caches are there, and their calls fail without a call.
TEST(sandboxed_srcdoc_frame_has_caches_whose_calls_fail) {
  Host h({400, 300, 1}, true);
  h.load("<iframe sandbox=\"allow-scripts\" srcdoc=\"<script>caches.open('x').catch(e => setTimeout(() => console.log(e.name), 0))</script>\"></iframe>");
  EXPECT_EQ(h.hear(1), "SecurityError");
  for (const auto& m : h.toBrowserMessages) EXPECT(!std::holds_alternative<ipc::CacheCall>(m));
}

// A page of http has no caches at all: the name is not there.
TEST(http_page_has_no_caches) {
  Host h({400, 300, 1}, true);
  h.start("http://example.com/");
  h.send("<script>console.log(typeof caches)</script>");
  h.end();
  EXPECT_EQ(h.hear(1), "undefined");
}

// ---- Fetches of documents, which the router sends on to a service worker ----

namespace {

// The first request of a kind that the page has routed.
const Host::Routed* routedOf(const Host& h, FetchKind kind) {
  for (const Host::Routed& r : h.routed) {
    if (r.kind == kind) return &r;
  }
  return nullptr;
}

// The browser says that document 0 is controlled, or not, by a worker that has or has not a `fetch` listener.
ClientAdded controlledBy(bool hasFetch) {
  ClientAdded m{.document = 0, .id = "client-1"};
  if (hasFetch) m.controller.push_back(ServiceWorkerInfo{.id = 1, .hasFetch = true});
  return m;
}

}  // namespace

TEST(page_without_service_workers_asks_nothing_and_sends_at_once) {
  Host h;
  h.start("https://example.com/app/");
  h.send("<img src=/a.png>");
  h.end();
  h.settle();
  EXPECT(h.controlled.empty());
  const Host::Routed* image = routedOf(h, FetchKind::Image);
  EXPECT(image != nullptr && image->client == 0 && image->url == "https://example.com/a.png");
  EXPECT_EQ(h.fetches.size(), size_t{1});
}

TEST(document_is_waiting_for_its_controller_and_then_asks_for_its_subresources) {
  ServiceHost h;
  h.start("https://example.com/app/");
  EXPECT(h.controlled.size() == 1 && h.controlled[0] == std::make_pair(DocumentId{0}, Host::Controlled::Waiting));
  h.send("<img src=/a.png>");
  h.page.clientAdded(controlledBy(true));
  h.end();
  h.settle();
  EXPECT(h.controlled.back() == std::make_pair(DocumentId{0}, Host::Controlled::Yes));
  const Host::Routed* image = routedOf(h, FetchKind::Image);
  EXPECT(image != nullptr);
  if (!image) return;
  EXPECT_EQ(image->client, DocumentId{0});
  EXPECT(image->head.destination == "image" && image->head.mode == ServiceFetchMode::NoCors);
  EXPECT(image->head.referrer == "https://example.com/app/");
  EXPECT(image->head.headers.size() == 1 && image->head.headers[0].name == "Accept");
}

TEST(document_without_a_controller_is_told_so) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.page.clientAdded(controlledBy(false));
  h.settle();
  EXPECT(h.controlled.back() == std::make_pair(DocumentId{0}, Host::Controlled::No));
}

TEST(document_that_is_not_answered_is_not_controlled_after_the_wait) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.settle();
  EXPECT(h.controlled.back() == std::make_pair(DocumentId{0}, Host::Controlled::No));
}

TEST(frame_is_asked_as_a_navigation_of_the_document_that_has_it) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<iframe src=/app/child></iframe>");
  h.page.clientAdded(controlledBy(true));
  h.end();
  h.settle();
  const Host::Routed* frame = routedOf(h, FetchKind::Document);
  EXPECT(frame != nullptr);
  if (!frame) return;
  EXPECT_EQ(frame->client, DocumentId{0});
  EXPECT(frame->frame != 0);
  EXPECT(frame->head.mode == ServiceFetchMode::Navigate && frame->head.destination == "iframe");
  EXPECT(frame->head.redirect == RedirectMode::Manual);
}

TEST(worker_of_a_page_is_asked_as_the_page_owns_it) {
  ServiceHost h;
  h.start("https://example.com/app/");
  h.send("<script>var w = new Worker('w.js');</script>");
  h.page.clientAdded(controlledBy(true));
  h.end();
  h.settle();
  const Host::Routed* worker = routedOf(h, FetchKind::Worker);
  EXPECT(worker != nullptr);
  if (!worker) return;
  EXPECT_EQ(worker->client, DocumentId{0});
  EXPECT(worker->head.destination == "worker");
}

TEST(worker_host_without_a_worker_answers_a_fetch_as_failed) {
  Host h;
  ServiceWorkerFetch event;
  event.event = 5;
  event.url = "https://example.com/a.png";
  h.page.serviceFetch(std::move(event));
  const auto* answer = firstSent<ipc::ServiceFetchAnswer>(h);
  EXPECT(answer != nullptr && answer->number == 5 && answer->result == ServiceFetchResult::Error);
  const auto* done = firstSent<ServiceWorkerEventDone>(h);
  EXPECT(done != nullptr && done->event == 5 && !done->isOk);
  const size_t before = h.toBrowserMessages.size();
  h.page.stopServiceFetch(5);
  h.page.servicePieceUsed(5);
  EXPECT_EQ(h.toBrowserMessages.size(), before);
}


TEST(a_worker_of_a_data_address_is_not_asked_of_a_service_worker) {
  ServiceHost h;
  h.start("https://example.com/app/");
  // The worker has an opaque origin, so its request is sent by the page without a service worker in the way.
  h.send("<script>new Worker('data:text/javascript,fetch(\"https://example.com/from-data\").catch(() => {})')</script>");
  const auto count = [](const auto& list, const std::string& url) {
    return std::count_if(list.begin(), list.end(), [&](const auto& r) { return r.url == url; });
  };
  for (int i = 0; i < 2000 && count(h.fetches, "https://example.com/from-data") == 0; ++i) {
    h.runPosted();
    h.settle();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(count(h.fetches, "https://example.com/from-data"), 1);
  EXPECT_EQ(count(h.routed, "https://example.com/from-data"), 0);
}

TEST(service_worker_policies_go_to_the_network_before_the_worker_starts) {
  ServiceHost h;
  h.page.startAsHost("https://example.com/sw.js");
  const ipc::ServiceWorkerInfo version{.id = 9, .registration = 1, .stage = ipc::ServiceWorkerStage::Installing, .url = "https://example.com/sw.js"};
  const ipc::RegistrationInfo registration{.id = 1, .scope = "https://example.com/", .installing = {version}};
  ipc::StartServiceWorker start;
  start.url = "https://example.com/sw.js";
  start.worker = 9;
  start.registration = encodedInfo(registration);
  start.source = ipc::Bytes::of(std::string("self.onfetch = () => {};"));
  start.mimeType = "text/javascript";
  start.policy = ipc::Bytes::of(std::string("connect-src 'self'\nscript-src 'self'"));
  h.page.runServiceWorker(start, bindings::WorkerHandler{.onFailed = [] {}, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  // The network has them at once, for the document of the worker: they are sent before anything of the worker can be fetched.
  EXPECT_EQ(h.policies.size(), size_t{2});
  if (h.policies.size() == 2) {
    EXPECT_EQ(h.policies[0], std::string("connect-src 'self'"));
    EXPECT_EQ(h.policies[1], std::string("script-src 'self'"));
  }
  EXPECT(h.fetches.empty());
}

TEST(service_worker_policies_forbid_its_fetches_as_before) {
  ServiceHost h;
  h.page.startAsHost("https://example.com/sw.js");
  const ipc::ServiceWorkerInfo version{.id = 9, .registration = 1, .stage = ipc::ServiceWorkerStage::Installing, .url = "https://example.com/sw.js"};
  const ipc::RegistrationInfo registration{.id = 1, .scope = "https://example.com/", .installing = {version}};
  ipc::StartServiceWorker start;
  start.url = "https://example.com/sw.js";
  start.worker = 9;
  start.registration = encodedInfo(registration);
  start.source = ipc::Bytes::of(std::string(
      "fetch('https://other.example/refused').catch(() => {}); fetch('https://example.com/allowed').catch(() => {});"));
  start.mimeType = "text/javascript";
  start.policy = ipc::Bytes::of(std::string("connect-src 'self'"));
  h.page.runServiceWorker(start, bindings::WorkerHandler{.onFailed = [] {}, .onError = [](const bindings::ScriptError&) {}, .onEnd = [] {}});
  const auto asked = [&h](const std::string& url) {
    return std::count_if(h.routed.begin(), h.routed.end(), [&](const Host::Routed& r) { return r.url == url; });
  };
  for (int i = 0; i < 2000 && asked("https://example.com/allowed") == 0; ++i) {
    h.runPosted();
    h.settle();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(asked("https://example.com/allowed"), 1);
  EXPECT_EQ(asked("https://other.example/refused"), 0);
}

TEST(an_opaque_stylesheet_is_used_but_its_rules_are_not_read) {
  ScriptHost h;
  h.start("https://example.com/app/");
  h.send("<link rel=stylesheet href='https://other.example/s.css'><p id=p>text<script>"
         "try { document.styleSheets[0].cssRules; console.log('read') }"
         " catch (e) { console.log(e.name + ' ' + getComputedStyle(p).color) }</script>");
  h.end();
  h.settle();
  EXPECT_EQ(h.fetches.size(), size_t{1});
  // Another origin's stylesheet, answered as an opaque response with its type: the page uses it, and scripts see none of it.
  ipc::ResponseStart start;
  start.fetch = 1;
  start.url = "https://other.example/s.css";
  start.status = 200;
  start.mimeType = "text/css";
  start.isOpaque = true;
  h.page.onResponseStart(start);
  h.send("p { color: rgb(0, 0, 255) }", 1);
  h.end(1);
  h.settle();
  EXPECT_EQ(h.said(), "SecurityError rgb(0, 0, 255)");
}
