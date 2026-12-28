#include "renderer/fetch_router.h"

#include <deque>
#include <string>
#include <variant>
#include <vector>

#include "test.h"

using namespace twb;
using namespace twb::ipc;
using renderer::FetchRouter;
using Controlled = FetchRouter::Controlled;

namespace {

// The process around the router: what it sends, what the page gets, and the tasks that it posts.
struct Process {
  std::vector<RendererToNetwork> network;
  std::vector<RendererToBrowser> browser;
  std::vector<NetworkToRenderer> page;
  std::deque<std::function<void()>> posted;

  FetchRouter router{{
      .toNetwork = [this](RendererToNetwork m) { network.push_back(std::move(m)); },
      .toBrowser = [this](RendererToBrowser m) { browser.push_back(std::move(m)); },
      .toPage = [this](NetworkToRenderer m) { page.push_back(std::move(m)); },
      .post = [this](std::function<void()> task) { posted.push_back(std::move(task)); },
  }};

  void runPosted() {
    while (!posted.empty()) {
      auto task = std::move(posted.front());
      posted.pop_front();
      task();
    }
  }

  // Pointers, as some messages hold bodies, which cannot be copied.
  template <typename T> std::vector<T*> sent() {
    std::vector<T*> out;
    for (RendererToNetwork& m : network) {
      if (auto* t = std::get_if<T>(&m)) out.push_back(t);
    }
    return out;
  }
  template <typename T> std::vector<T*> asked() {
    std::vector<T*> out;
    for (RendererToBrowser& m : browser) {
      if (auto* t = std::get_if<T>(&m)) out.push_back(t);
    }
    return out;
  }
  template <typename T> std::vector<T*> delivered() {
    std::vector<T*> out;
    for (NetworkToRenderer& m : page) {
      if (auto* t = std::get_if<T>(&m)) out.push_back(t);
    }
    return out;
  }
  // The ends for the page, as "number:error".
  std::vector<std::string> ends() {
    std::vector<std::string> out;
    for (const ResponseEnd* e : delivered<ResponseEnd>()) out.push_back(std::to_string(e->fetch) + ":" + e->error);
    return out;
  }
};

StartFetch image(const std::string& url, DocumentId document = 7) {
  return StartFetch{.kind = FetchKind::Image, .url = url, .document = document};
}

// A frame of `parent`, which will be document `made`.
StartFetch frame(DocumentId parent, DocumentId made) {
  return StartFetch{.kind = FetchKind::Document,
                    .url = "https://a.example/frame.html",
                    .document = parent,
                    .parent = parent,
                    .frame = made};
}

// A head maker for requests that do not look at their head.
FetchRouter::HeadOf plain() {
  return [](const StartFetch&) { return ServiceFetchHead{}; };
}

// What a worker answers with: the router does not read a head.
Bytes bytesOf(const std::string& text) { return Bytes::of(text); }

// The text of a body that a message carries, which is taken from it.
std::string bodyOf(std::vector<RequestBody>& body) {
  if (body.empty()) return "<none>";
  auto content = body[0].take();
  if (!content) return "<unreadable>";
  const auto text = content->all(1000);
  return text ? *text : "<too large>";
}

}  // namespace

TEST(a_plain_fetch_goes_out_at_once) {
  Process p;
  const FetchId id = p.router.fetch(image("https://a.example/1.png"));
  auto sent = p.sent<StartFetch>();
  EXPECT_EQ(sent.size(), size_t{1});
  EXPECT_EQ(id, FetchId{1});
  EXPECT_EQ(sent[0]->fetch, FetchId{1});
  EXPECT(sent[0]->url == "https://a.example/1.png");
  EXPECT(p.browser.empty());
}

TEST(the_network_numbers_rise_in_the_order_of_sending) {
  Process p;
  p.router.fetch(image("https://a.example/1"));
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, plain(), image("https://a.example/2"));  // asked, so not sent yet
  p.router.fetch(image("https://a.example/3"));
  auto sent = p.sent<StartFetch>();
  EXPECT_EQ(sent.size(), size_t{2});
  EXPECT(sent[0]->fetch < sent[1]->fetch);
}

TEST(responses_come_back_with_the_page_number) {
  Process p;
  const FetchId id = p.router.fetch(image("https://a.example/1"));
  const FetchId network = p.sent<StartFetch>()[0]->fetch;
  p.router.onNetwork(ResponseStart{.fetch = network, .url = "https://a.example/1", .status = 200});
  p.router.onNetwork(ResponseData{.fetch = network, .bytes = {1, 2, 3}});
  p.router.onNetwork(ResponseEnd{.fetch = network});
  auto starts = p.delivered<ResponseStart>();
  EXPECT(starts.size() == 1 && starts[0]->fetch == id);
  auto data = p.sent<DataUsed>();
  EXPECT(data.size() == 1 && data[0]->fetch == network && data[0]->bytes == 3);
  EXPECT(p.delivered<ResponseData>().size() == 1 && p.delivered<ResponseData>()[0]->fetch == id);
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::to_string(id) + ":");
  EXPECT_EQ(p.router.openCount(), size_t{0});
}

TEST(data_is_acknowledged_before_the_page_hears_of_it) {
  Process p;
  const FetchId id = p.router.fetch(image("https://a.example/1"));
  const FetchId network = p.sent<StartFetch>()[0]->fetch;
  // The acknowledgement goes first, so that the network does not get it after a cancel that the page makes from within.
  p.router.onNetwork(ResponseData{.fetch = network, .bytes = {9}});
  EXPECT(p.network.size() == 2 && std::holds_alternative<DataUsed>(p.network[1]));
  p.router.cancel(id);
  EXPECT(std::holds_alternative<CancelFetch>(p.network.back()));
}

TEST(cancel_reaches_the_network_once) {
  Process p;
  const FetchId id = p.router.fetch(image("https://a.example/1"));
  const FetchId network = p.sent<StartFetch>()[0]->fetch;
  p.router.cancel(id);
  p.router.cancel(id);
  auto cancels = p.sent<CancelFetch>();
  EXPECT(cancels.size() == 1 && cancels[0]->fetch == network);
  p.router.onNetwork(ResponseEnd{.fetch = network});
  EXPECT(p.delivered<ResponseEnd>().empty());
}

TEST(a_too_long_request_ends_later_and_is_never_sent) {
  Process p;
  StartFetch big = image("https://a.example/1");
  big.url += std::string(ipc::kMaxMessageSize, 'x');
  const FetchId id = p.router.fetch(std::move(big));
  EXPECT(p.network.empty());
  EXPECT(p.page.empty());  // not within the call
  p.runPosted();
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::to_string(id) + ":the request is too long");
  EXPECT(p.network.empty());
}

TEST(a_cancelled_too_long_request_is_not_delivered) {
  Process p;
  StartFetch big = image("https://a.example/1");
  big.url += std::string(ipc::kMaxMessageSize, 'x');
  const FetchId id = p.router.fetch(std::move(big));
  p.router.cancel(id);
  p.runPosted();
  EXPECT(p.page.empty());
}

TEST(a_request_without_a_client_goes_straight_to_the_network) {
  Process p;
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
  EXPECT(p.browser.empty());
  p.router.onNetwork(ResponseEnd{.fetch = p.sent<StartFetch>()[0]->fetch});
  EXPECT(p.delivered<ResponseEnd>().size() == 1 && p.delivered<ResponseEnd>()[0]->fetch == id);
}

TEST(a_document_without_controller_is_not_asked) {
  Process p;
  p.router.setControlled(7, Controlled::No);
  p.router.fetchFor(7, plain(), image("https://a.example/1"));
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
  EXPECT(p.browser.empty());
}

TEST(requests_wait_while_the_document_is_being_controlled_and_keep_their_order) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  const FetchId a = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  const FetchId b = p.router.fetchFor(7, plain(), image("https://a.example/2"));
  EXPECT(p.network.empty() && p.browser.empty());
  p.router.setControlled(7, Controlled::Yes);
  auto asked = p.asked<StartServiceFetch>();
  EXPECT_EQ(asked.size(), size_t{2});
  EXPECT(asked[0]->request == a && asked[1]->request == b);
  EXPECT(asked[0]->document == 7 && asked[0]->frame == 0);
  EXPECT(asked[0]->url == "https://a.example/1");
  EXPECT(p.network.empty());
}

TEST(a_waiting_request_goes_to_the_network_when_the_document_is_not_controlled) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.setControlled(7, Controlled::No);
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
  EXPECT(p.browser.empty());
}

TEST(a_cancelled_waiting_request_is_never_sent) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  const FetchId a = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.cancel(a);
  p.router.setControlled(7, Controlled::Yes);
  EXPECT(p.network.empty() && p.browser.empty());
}

TEST(the_worker_is_told_the_address_with_its_fragment) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  ServiceFetchHead head;
  head.destination = "image";
  head.referrer = "https://a.example/";
  p.router.fetchFor(7, [head](const StartFetch&) { return head; }, image("https://a.example/1#frag"));
  auto asked = p.asked<StartServiceFetch>();
  EXPECT(asked.size() == 1 && asked[0]->url == "https://a.example/1#frag");
  auto decoded = decode<ServiceFetchHead>({reinterpret_cast<const uint8_t*>(asked[0]->head.small.data()), asked[0]->head.small.size()});
  EXPECT(decoded && decoded->destination == "image" && decoded->referrer == "https://a.example/");
}

TEST(a_network_answer_sends_the_request_with_its_body) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  StartFetch post{.kind = FetchKind::Fetch, .url = "https://a.example/post", .document = 7, .method = "POST"};
  post.body.push_back(*RequestBody::of(Content(std::string("hello body"))));
  const FetchId id = p.router.fetchFor(7, plain(), std::move(post));
  auto asked = p.asked<StartServiceFetch>();
  EXPECT_EQ(asked.size(), size_t{1});
  EXPECT(bodyOf(asked[0]->body) == "hello body");
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Network});
  auto sent = p.sent<StartFetch>();
  EXPECT_EQ(sent.size(), size_t{1});
  EXPECT(sent[0]->method == "POST" && bodyOf(sent[0]->body) == "hello body");
  EXPECT(sent[0]->answer.empty());
}

TEST(a_frame_is_asked_at_once_and_found_by_its_address) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  p.router.fetchFor(7, plain(), frame(7, 9));
  auto asked = p.asked<StartServiceFetch>();
  EXPECT_EQ(asked.size(), size_t{1});
  EXPECT(asked[0]->frame == 9 && asked[0]->document == 7);
  EXPECT(p.network.empty());
}

TEST(a_frame_of_a_document_that_is_not_known_goes_to_the_network) {
  Process p;
  p.router.fetchFor(7, plain(), frame(7, 9));
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
  EXPECT(p.browser.empty());
}

TEST(a_frame_without_an_origin_of_its_own_is_never_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  StartFetch sandboxed = frame(7, 9);
  sandboxed.isOpaque = true;
  p.router.fetchFor(7, plain(), std::move(sandboxed));
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
  EXPECT(p.browser.empty());
  // The same frame with an origin is asked, so the rule is the flag and nothing else.
  p.router.fetchFor(7, plain(), frame(7, 10));
  EXPECT_EQ(p.asked<StartServiceFetch>().size(), size_t{1});
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
}

TEST(a_document_without_an_origin_and_its_frames_are_never_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  // An opaque document is never given a controller, so its own requests and the frames it has are not known to the router.
  p.router.fetchFor(9, plain(), image("https://a.example/1", 9));
  p.router.fetchFor(9, plain(), frame(9, 11));
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{2});
  EXPECT(p.browser.empty());
}

TEST(a_response_goes_to_the_network_with_its_answer_and_pieces) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  auto sent = p.sent<StartFetch>();
  EXPECT(sent.size() == 1 && sent[0]->answer.size() == 1);
  const FetchId network = sent[0]->fetch;
  p.router.onBrowser(ServiceFetchData{.number = id, .data = bytesOf("piece")});
  p.router.onBrowser(ServiceFetchData{.number = id, .data = bytesOf("more")});
  auto data = p.sent<AnswerData>();
  EXPECT(data.size() == 2 && data[0]->fetch == network && data[1]->data.small == "more");
  p.router.onNetwork(AnswerUsed{.fetch = network});
  EXPECT_EQ(p.asked<ServiceFetchUsed>().size(), size_t{1});
  p.router.onBrowser(ServiceFetchEnd{.number = id, .isOk = true});
  auto ends = p.sent<AnswerEnd>();
  EXPECT(ends.size() == 1 && ends[0]->fetch == network && ends[0]->isOk);
  p.router.onNetwork(AnswerUsed{.fetch = network});
  EXPECT_EQ(p.asked<ServiceFetchUsed>().size(), size_t{1});  // the browser has ended: nothing more is told of the use
  p.router.onNetwork(ResponseEnd{.fetch = network});
  EXPECT(p.asked<CancelServiceFetch>().empty());  // the answer had ended
  EXPECT_EQ(p.router.openCount(), size_t{0});
}

TEST(an_error_of_the_worker_ends_the_page_fetch_and_nothing_is_sent) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Error});
  EXPECT(p.network.empty());
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::to_string(id) + ":the service worker failed");
  EXPECT_EQ(p.router.openCount(), size_t{0});
}

TEST(late_answers_and_pieces_of_an_ended_fetch_are_ignored) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.cancel(id);
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  p.router.onBrowser(ServiceFetchData{.number = id, .data = bytesOf("piece")});
  p.router.onBrowser(ServiceFetchEnd{.number = 77, .isOk = true});
  EXPECT(p.network.empty());
  EXPECT_EQ(p.browser.size(), size_t{2});  // the question, and the cancel
}

TEST(cancel_while_asked_tells_the_browser_once) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.cancel(id);
  p.router.cancel(id);
  auto cancels = p.asked<CancelServiceFetch>();
  EXPECT(cancels.size() == 1 && cancels[0]->request == id);
  EXPECT(p.network.empty());
}

TEST(cancel_during_a_response_cancels_both_sides) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  const FetchId network = p.sent<StartFetch>()[0]->fetch;
  p.router.cancel(id);
  EXPECT_EQ(p.asked<CancelServiceFetch>().size(), size_t{1});
  auto cancels = p.sent<CancelFetch>();
  EXPECT(cancels.size() == 1 && cancels[0]->fetch == network);
}

TEST(an_end_of_the_network_before_the_answer_ends_tells_the_browser) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  const FetchId network = p.sent<StartFetch>()[0]->fetch;
  p.router.onNetwork(ResponseEnd{.fetch = network, .error = "blocked"});
  EXPECT_EQ(p.asked<CancelServiceFetch>().size(), size_t{1});
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::to_string(id) + ":blocked");
  EXPECT(p.sent<CancelFetch>().empty());
}

TEST(only_a_limited_number_is_asked_at_once) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  std::vector<FetchId> ids;
  for (uint32_t i = 0; i < ipc::kMaxServiceFetches + 2; ++i) {
    ids.push_back(p.router.fetchFor(7, plain(), image("https://a.example/" + std::to_string(i))));
  }
  EXPECT_EQ(p.asked<StartServiceFetch>().size(), size_t{ipc::kMaxServiceFetches});
  p.router.onBrowser(ServiceFetchAnswer{.number = ids[0], .result = ServiceFetchResult::Network});
  // The first one has gone to the network, so the one that waited is asked.
  EXPECT_EQ(p.asked<StartServiceFetch>().size(), size_t{ipc::kMaxServiceFetches + 1});
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
  p.router.cancel(ids[1]);
  EXPECT_EQ(p.asked<StartServiceFetch>().size(), size_t{ipc::kMaxServiceFetches + 2});
}

TEST(a_long_address_is_not_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, plain(), image("https://a.example/" + std::string(ipc::kMaxServiceFetchUrl + 10, 'x')));
  EXPECT(p.browser.empty());
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
}

TEST(a_head_that_is_too_large_is_not_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  ServiceFetchHead head;
  head.referrer = std::string(ipc::kMaxServiceFetchHead + 1, 'r');
  p.router.fetchFor(7, [head](const StartFetch&) { return head; }, image("https://a.example/1"));
  EXPECT(p.browser.empty());
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
}

TEST(the_network_gone_ends_everything_with_an_error) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetch(image("https://a.example/1"));
  const FetchId asked = p.router.fetchFor(7, plain(), image("https://a.example/2"));
  p.router.networkGone();
  EXPECT_EQ(p.ends().size(), size_t{3});  // with the page's own response, number 0
  auto cancels = p.asked<CancelServiceFetch>();
  EXPECT(cancels.size() == 1 && cancels[0]->request == asked);
}

TEST(a_document_that_goes_takes_its_held_requests_with_it) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  p.router.fetchFor(7, plain(), image("https://a.example/1"));
  p.router.removeDocument(7);
  p.router.setControlled(7, Controlled::Yes);
  EXPECT(p.asked<StartServiceFetch>().empty());
  EXPECT(p.network.empty());  // 7 was never sent to the network, so it is not removed there
}

TEST(remove_document_is_sent_only_for_numbers_the_network_knows) {
  Process p;
  p.router.removeDocument(5);
  EXPECT(p.sent<RemoveDocument>().empty());
  p.router.fetch(StartFetch{.kind = FetchKind::Document, .url = "https://a.example/f", .document = 1, .parent = 1, .frame = 5});
  p.router.removeDocument(5);
  EXPECT_EQ(p.sent<RemoveDocument>().size(), size_t{1});
}

TEST(a_held_request_of_a_removed_document_gets_an_error_later) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  // A worker of document 7 has document 8 for its own script; the page of 7 owns it.
  StartFetch script{.kind = FetchKind::Worker, .url = "https://a.example/w.js", .document = 8, .parent = 7, .frame = 9};
  const FetchId id = p.router.fetchFor(7, plain(), std::move(script));
  p.router.removeDocument(8);
  EXPECT(p.ends().empty());
  p.runPosted();
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::to_string(id) + ":the page that wanted it is gone");
  EXPECT(p.network.empty());
}

TEST(a_page_may_fetch_and_cancel_from_within_its_callbacks) {
  std::vector<NetworkToRenderer> delivered;
  FetchRouter* self = nullptr;
  FetchRouter router({
      .toNetwork = [](RendererToNetwork) {},
      .toBrowser = [](RendererToBrowser) {},
      .toPage = [&](NetworkToRenderer m) {
        delivered.push_back(m);
        if (std::get_if<ResponseStart>(&m)) self->fetch(StartFetch{.kind = FetchKind::Image, .url = "https://a.example/2"});
        if (std::get_if<ResponseData>(&m)) self->cancel(2);
      },
      .post = [](std::function<void()>) {},
  });
  self = &router;
  router.fetch(StartFetch{.kind = FetchKind::Image, .url = "https://a.example/1"});
  router.onNetwork(ResponseStart{.fetch = 1});
  router.onNetwork(ResponseData{.fetch = 1, .bytes = {1}});
  EXPECT_EQ(delivered.size(), size_t{2});
  EXPECT_EQ(router.openCount(), size_t{1});
}

TEST(headers_of_a_document_are_those_of_a_navigation) {
  StartFetch request = frame(7, 9);
  request.cacheMode = CacheMode::Validate;
  const ServiceFetchHead head = renderer::serviceFetchHeadOf(request, "");
  EXPECT(head.mode == ServiceFetchMode::Navigate && head.redirect == RedirectMode::Manual && head.isReload);
  bool hasAccept = false;
  for (const HttpHeader& h : head.headers) hasAccept |= h.name == "Accept";
  EXPECT(hasAccept);
}

TEST(the_page_own_response_is_number_zero_in_the_network) {
  Process p;
  p.router.onNetwork(ResponseStart{.fetch = 0, .url = "https://a.example/", .status = 200});
  p.router.onNetwork(ResponseData{.fetch = 0, .bytes = {1, 2}});
  p.router.onNetwork(ResponseEnd{.fetch = 0});
  EXPECT(p.delivered<ResponseStart>().size() == 1 && p.delivered<ResponseStart>()[0]->fetch == 0);
  EXPECT(p.delivered<ResponseData>().size() == 1);
  EXPECT(p.sent<DataUsed>().size() == 1 && p.sent<DataUsed>()[0]->fetch == 0);
  EXPECT(p.delivered<ResponseEnd>().size() == 1);
  p.router.networkGone();
  EXPECT(p.delivered<ResponseEnd>().size() == 1);  // its end came already
}

TEST(network_gone_ends_the_page_own_response_once) {
  Process p;
  p.router.networkGone();
  p.router.networkGone();
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::string("0:network process gone"));
}

namespace {

// A keep-alive request of document 7, as a sendBeacon() makes.
StartFetch beacon() {
  return StartFetch{.kind = FetchKind::Fetch, .url = "https://a.example/beacon", .document = 7, .isKeptAlive = true};
}

// The head that the browser was told of the first asked request.
ServiceFetchHead askedHead(Process& p) {
  const auto asked = p.asked<StartServiceFetch>();
  if (asked.empty()) return {};
  const auto& bytes = asked[0]->head.small;
  return decode<ServiceFetchHead>({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}).value_or(ServiceFetchHead{});
}

// Makes document `number` known to the network process, as a frame of document 1 does.
void knowDocument(Process& p, DocumentId number) {
  p.router.fetch(StartFetch{.kind = FetchKind::Document, .url = "https://a.example/f", .document = 1, .parent = 1, .frame = number});
}

// The position of the first message of a kind that the network process gets, or -1.
template <typename T> int networkIndex(const Process& p) {
  for (size_t i = 0; i < p.network.size(); ++i) {
    if (std::holds_alternative<T>(p.network[i])) return static_cast<int>(i);
  }
  return -1;
}

}  // namespace

// What the page makes of a request: the head of the real kind, as the page would give it.
FetchRouter::HeadOf headMaker() {
  return [](const StartFetch& r) { return renderer::serviceFetchHeadOf(r, ""); };
}

TEST(the_head_has_the_mode_that_the_network_process_gives_each_kind) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, headMaker(), StartFetch{.kind = FetchKind::Font, .url = "https://a.example/f.woff", .document = 7});
  EXPECT(askedHead(p).mode == ServiceFetchMode::Cors);
  Process q;
  q.router.setControlled(7, Controlled::Yes);
  q.router.fetchFor(7, headMaker(), StartFetch{.kind = FetchKind::Module, .url = "https://a.example/m.js", .document = 7});
  EXPECT(askedHead(q).mode == ServiceFetchMode::Cors);
  Process w;
  w.router.setControlled(7, Controlled::Yes);
  w.router.fetchFor(7, headMaker(), StartFetch{.kind = FetchKind::Worker, .url = "https://a.example/w.js", .document = 7, .frame = 9});
  EXPECT(askedHead(w).mode == ServiceFetchMode::SameOrigin);
  Process d;
  d.router.setControlled(7, Controlled::Yes);
  d.router.fetchFor(7, headMaker(), frame(7, 9));
  const ServiceFetchHead document = askedHead(d);
  EXPECT(document.mode == ServiceFetchMode::Navigate);
  EXPECT(document.credentials == Credentials::Include && document.redirect == RedirectMode::Manual);
}

TEST(a_report_is_never_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, plain(), StartFetch{.kind = FetchKind::Report, .url = "https://a.example/r", .document = 7});
  EXPECT(p.browser.empty());
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
}

TEST(header_names_are_not_case_sensitive_for_accept) {
  const ServiceFetchHead head = renderer::serviceFetchHeadOf(StartFetch{.kind = FetchKind::Image, .url = "https://a.example/i"}, "");
  EXPECT(head.headers.size() == 1 && head.headers[0].name == "Accept");
  ServiceFetchHead given;
  given.headers.push_back({"accept", "image/png"});
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, [given](const StartFetch&) { return given; }, image("https://a.example/1", 7));
  EXPECT(askedHead(p).headers.size() == 1);
}

TEST(the_head_is_made_only_for_a_request_that_waits_or_is_asked) {
  Process p;
  int made = 0;
  const FetchRouter::HeadOf count = [&made](const StartFetch&) {
    ++made;
    return ServiceFetchHead{};
  };
  p.router.fetchFor(7, count, image("https://a.example/1", 7));  // unknown document: nothing is asked
  p.router.setControlled(8, Controlled::No);
  p.router.fetchFor(8, count, image("https://a.example/2", 8));
  EXPECT_EQ(made, 0);
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, count, image("https://a.example/3", 7));
  EXPECT_EQ(made, 1);
}

TEST(an_empty_end_of_an_answer_leaves_the_relay_to_the_browser) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1", 7));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  const FetchId network = p.sent<StartFetch>()[0]->fetch;
  p.router.onNetwork(ResponseEnd{.fetch = network});  // as for a download: the page is done
  EXPECT(p.ends().size() == 1 && p.ends()[0] == std::to_string(id) + ":");
  p.router.cancel(id);  // the page's cancel does not end the relay
  EXPECT(p.asked<CancelServiceFetch>().empty() && p.sent<CancelFetch>().empty());
  p.router.onBrowser(ServiceFetchData{.number = id, .data = bytesOf("piece")});
  p.router.onNetwork(AnswerUsed{.fetch = network});
  EXPECT(p.sent<AnswerData>().size() == 1 && p.sent<AnswerData>()[0]->fetch == network);
  EXPECT_EQ(p.asked<ServiceFetchUsed>().size(), size_t{1});
  EXPECT(p.router.openCount() == 1);
  p.router.onBrowser(ServiceFetchEnd{.number = id, .isOk = true});
  EXPECT(p.sent<AnswerEnd>().size() == 1 && p.sent<AnswerEnd>()[0]->fetch == network);
  EXPECT(p.router.openCount() == 0);
  EXPECT_EQ(p.ends().size(), size_t{1});
}

TEST(removing_the_document_does_not_end_the_relay_of_a_download) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1", 7));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  p.router.onNetwork(ResponseEnd{.fetch = p.sent<StartFetch>()[0]->fetch});
  p.router.removeDocument(7);
  EXPECT(p.asked<CancelServiceFetch>().empty());
  EXPECT(p.router.openCount() == 1);
}

TEST(network_gone_ends_the_relay_of_a_download) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1", 7));
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  p.router.onNetwork(ResponseEnd{.fetch = p.sent<StartFetch>()[0]->fetch});
  p.router.networkGone();
  EXPECT_EQ(p.asked<CancelServiceFetch>().size(), size_t{1});
  // Its end was given before; only the page's own response, number 0, is ended now.
  EXPECT(p.ends().size() == 2 && p.ends()[1] == std::string("0:network process gone"));
  EXPECT(p.router.openCount() == 0);
}

TEST(a_keep_alive_request_that_waits_is_sent_before_its_document_is_removed) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Waiting);
  p.router.fetchFor(7, plain(), beacon());
  p.router.removeDocument(7);
  const int sent = networkIndex<StartFetch>(p);
  const int removed = networkIndex<RemoveDocument>(p);
  EXPECT(sent >= 0 && removed > sent);
  EXPECT(p.ends().empty());
}

TEST(a_keep_alive_request_that_is_queued_is_sent_before_its_document_is_removed) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Yes);
  for (uint32_t i = 0; i < ipc::kMaxServiceFetches; ++i) p.router.fetchFor(7, plain(), image("https://a.example/" + std::to_string(i), 7));
  p.router.fetchFor(7, plain(), beacon());
  p.router.removeDocument(7);
  const auto sent = p.sent<StartFetch>();
  EXPECT(!sent.empty() && sent.back()->url == "https://a.example/beacon" && sent.back()->isKeptAlive);
  EXPECT(networkIndex<RemoveDocument>(p) > networkIndex<StartFetch>(p));
}

TEST(a_keep_alive_request_that_is_asked_runs_on_without_the_page) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), beacon());
  p.router.removeDocument(7);
  EXPECT(p.asked<CancelServiceFetch>().empty());
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Response, .head = bytesOf("head")});
  p.router.onBrowser(ServiceFetchData{.number = id, .data = bytesOf("piece")});
  EXPECT_EQ(p.asked<ServiceFetchUsed>().size(), size_t{1});
  p.router.onBrowser(ServiceFetchEnd{.number = id, .isOk = true});
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});  // only the document's own
  EXPECT(p.sent<AnswerData>().empty() && p.sent<AnswerEnd>().empty());
  EXPECT(p.ends().empty());
  EXPECT_EQ(p.router.openCount(), size_t{1});  // only the document's own
}

TEST(a_keep_alive_request_asked_and_answered_with_network_is_dropped) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), beacon());
  p.router.removeDocument(7);
  p.router.onBrowser(ServiceFetchAnswer{.number = id, .result = ServiceFetchResult::Network});
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});  // only the document's own
  EXPECT(p.ends().empty());
  EXPECT_EQ(p.router.openCount(), size_t{1});
}

TEST(an_asked_request_of_a_removed_document_is_cancelled_at_the_browser) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Yes);
  const FetchId id = p.router.fetchFor(7, plain(), image("https://a.example/1", 7));
  p.router.removeDocument(7);
  EXPECT(p.asked<CancelServiceFetch>().size() == 1 && p.asked<CancelServiceFetch>()[0]->request == id);
}

TEST(a_waiting_request_is_not_sent_once_its_document_is_removed) {
  Process p;
  p.router.setControlled(7, Controlled::Waiting);
  p.router.fetchFor(7, plain(), image("https://a.example/1", 7));
  p.router.removeDocument(7);
  p.router.setControlled(7, Controlled::No);
  EXPECT(p.network.empty());
}

TEST(a_waiting_request_is_sent_before_its_document_is_removed_when_it_is_not_controlled) {
  Process p;
  knowDocument(p, 7);
  p.router.setControlled(7, Controlled::Waiting);
  p.router.fetchFor(7, plain(), image("https://a.example/1", 7));
  p.router.setControlled(7, Controlled::No);
  p.router.removeDocument(7);
  EXPECT(networkIndex<StartFetch>(p) >= 0 && networkIndex<RemoveDocument>(p) > networkIndex<StartFetch>(p));
}

TEST(the_state_of_a_removed_document_is_forgotten) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.removeDocument(7);
  // Unknown again: a frame of it goes to the network, as one of a document that is not known.
  p.router.fetchFor(7, plain(), frame(7, 9));
  EXPECT(p.asked<StartServiceFetch>().empty());
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
}

TEST(an_address_that_is_not_http_is_not_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, plain(), image("ftp://a.example/x.png", 7));
  p.router.fetchFor(7, plain(), image("http://[not an address", 7));
  EXPECT(p.browser.empty());
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{2});
}

TEST(an_address_over_the_limit_is_not_asked) {
  Process p;
  p.router.setControlled(7, Controlled::Yes);
  p.router.fetchFor(7, plain(), image("https://a.example/" + std::string(ipc::kMaxServiceFetchUrl, 'x'), 7));
  EXPECT(p.browser.empty());
  EXPECT_EQ(p.sent<StartFetch>().size(), size_t{1});
}
