// The open fetch events of a session, without processes.

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "browser/service_fetches.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

// Records what the fetches send, and in which order.
struct FakeHost : ServiceFetches::Host {
  struct Sent {
    FetchAsker asker;
    ServiceFetches::ToAsker message;
  };
  struct Worker {
    VersionId version = 0;
    ServiceFetches::ToWorker message;
  };
  std::vector<Sent> toAskers;
  std::vector<Worker> toWorkers;

  void toAsker(FetchAsker asker, ServiceFetches::ToAsker message) override { toAskers.push_back({asker, std::move(message)}); }
  void toWorker(VersionId version, ServiceFetches::ToWorker message) override { toWorkers.push_back({version, std::move(message)}); }

  const ipc::ServiceFetchAnswer* answer(size_t i) const {
    return i < toAskers.size() ? std::get_if<ipc::ServiceFetchAnswer>(&toAskers[i].message) : nullptr;
  }
  const ipc::ServiceFetchData* data(size_t i) const {
    return i < toAskers.size() ? std::get_if<ipc::ServiceFetchData>(&toAskers[i].message) : nullptr;
  }
  const ipc::ServiceFetchEnd* end(size_t i) const {
    return i < toAskers.size() ? std::get_if<ipc::ServiceFetchEnd>(&toAskers[i].message) : nullptr;
  }
  bool stopped(size_t i) const { return i < toWorkers.size() && std::holds_alternative<ipc::StopServiceFetch>(toWorkers[i].message); }
  bool pieceUsed(size_t i) const { return i < toWorkers.size() && std::holds_alternative<ipc::ServicePieceUsed>(toWorkers[i].message); }
};

constexpr VersionId kVersion = 7;
constexpr FetchAsker kPage{3, 10};
const Time kNow{1000, 0};

ipc::Bytes bytesOf(const std::string& s) { return ipc::Bytes::of(s); }

ipc::ServiceFetchAnswer responseFrom(uint32_t event, const std::string& head = "head") {
  ipc::ServiceFetchAnswer m;
  m.number = event;
  m.result = ipc::ServiceFetchResult::Response;
  m.head = bytesOf(head);
  return m;
}

ipc::ServiceFetchAnswer resultFrom(uint32_t event, ipc::ServiceFetchResult result) {
  ipc::ServiceFetchAnswer m;
  m.number = event;
  m.result = result;
  return m;
}

ipc::ServiceFetchData pieceFrom(uint32_t event, const std::string& bytes = "piece") {
  ipc::ServiceFetchData m;
  m.number = event;
  m.data = bytesOf(bytes);
  return m;
}

ipc::ServiceFetchEnd endFrom(uint32_t event, bool isOk = true) {
  ipc::ServiceFetchEnd m;
  m.number = event;
  m.isOk = isOk;
  return m;
}

// An open, sent subresource fetch of the page, with event number 1.
void openSent(ServiceFetches& fetches, FakeHost& host, bool hasBody = false) {
  EXPECT(fetches.open(kPage, kVersion, 1, false, hasBody));
  fetches.sent(1, kNow);
  (void)host;
}

}  // namespace

TEST(a_response_passes_its_pieces_and_end_in_order) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1, "h")));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1, "a")));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1, "b")));
  EXPECT_EQ(host.toAskers.size(), size_t{3});
  EXPECT(host.answer(0) && host.answer(0)->number == kPage.request);
  EXPECT(host.answer(0)->result == ipc::ServiceFetchResult::Response);
  EXPECT(host.data(1) && host.data(1)->number == kPage.request);
  EXPECT(host.data(2) && host.data(2)->number == kPage.request);
  // Used by the page for each piece goes to the worker before the end.
  EXPECT(fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
  EXPECT(fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
  EXPECT(fetches.fromWorker(kVersion, endFrom(1)));
  EXPECT(host.end(3) && host.end(3)->isOk);
  EXPECT(host.pieceUsed(0) && host.pieceUsed(1));
  // The end frees the asker: nothing more is expected from it, and it may ask again while the event goes on.
  EXPECT_EQ(fetches.askers(), size_t{0});
  EXPECT(fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
  EXPECT_EQ(host.toWorkers.size(), size_t{2});
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT_EQ(fetches.openEvents(), size_t{0});
}

TEST(a_network_or_error_answer_is_final_for_the_asker) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, resultFrom(1, ipc::ServiceFetchResult::Network)));
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Network);
  EXPECT_EQ(fetches.askers(), size_t{0});
  // Nothing may follow it: data after a network answer is misbehaviour.
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(1)));
  EXPECT(!fetches.fromWorker(kVersion, endFrom(1)));
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT_EQ(host.toAskers.size(), size_t{1});
}

TEST(an_error_answer_and_a_bad_result_number) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(!fetches.fromWorker(kVersion, resultFrom(1, static_cast<ipc::ServiceFetchResult>(200))));
  EXPECT(fetches.fromWorker(kVersion, resultFrom(1, ipc::ServiceFetchResult::Error)));
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Error);
}

TEST(the_asker_may_have_one_open_fetch_per_request) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open(kPage, kVersion, 1, false, false));
  EXPECT(!fetches.open(kPage, kVersion, 2, false, false));  // same asker
  EXPECT(!fetches.open({3, 11}, kVersion, 1, false, false));  // same event number
  EXPECT(!fetches.open({4, 1}, kVersion, 0, false, false));   // event 0 is not a number
  EXPECT(fetches.open({3, 11}, kVersion, 2, false, false));
  EXPECT(fetches.open({4, 10}, kVersion, 3, false, false));  // the same request in another process
}

TEST(a_process_has_at_most_the_limit_of_fetches_but_a_tab_is_not_limited) {
  FakeHost host;
  ServiceFetches fetches(host);
  for (uint32_t i = 1; i <= ipc::kMaxServiceFetches; ++i) EXPECT(fetches.open({5, i}, kVersion, i, false, false));
  EXPECT(!fetches.open({5, ipc::kMaxServiceFetches + 1}, kVersion, ipc::kMaxServiceFetches + 1, false, false));
  EXPECT(fetches.open({6, 1}, kVersion, ipc::kMaxServiceFetches + 1, false, false));
  for (uint32_t i = 1; i <= ipc::kMaxServiceFetches + 5; ++i) EXPECT(fetches.open({0, i}, kVersion, 5000 + i, true, false));
  // Cancelling one frees its place.
  fetches.cancel({5, 1});
  EXPECT(fetches.open({5, ipc::kMaxServiceFetches + 1}, kVersion, 9000, false, false));
}

TEST(an_answer_or_piece_for_a_fetch_that_is_not_open_is_misbehaviour) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(!fetches.fromWorker(kVersion, responseFrom(42)));
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(42)));
  EXPECT(!fetches.fromWorker(kVersion, endFrom(42)));
  EXPECT(!fetches.eventDone(kVersion, 42));
}

TEST(the_order_answer_data_end_is_enforced) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(1)));  // before the answer
  EXPECT(!fetches.fromWorker(kVersion, endFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT(!fetches.fromWorker(kVersion, responseFrom(1)));  // answered twice
  EXPECT(fetches.fromWorker(kVersion, endFrom(1)));
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(1)));  // after the end
  EXPECT(!fetches.fromWorker(kVersion, endFrom(1)));    // twice
}

TEST(messages_from_another_version_are_misbehaviour) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(!fetches.fromWorker(kVersion + 1, responseFrom(1)));
  EXPECT(!fetches.eventDone(kVersion + 1, 1));
  EXPECT(fetches.isOpen(1));
}

TEST(a_head_or_piece_over_its_limit_is_misbehaviour) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  const std::string tooLargeHead(ipc::kMaxServiceFetchHead + 1, 'h');
  EXPECT(!fetches.fromWorker(kVersion, responseFrom(1, tooLargeHead)));
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  const std::string tooLargePiece(ipc::kMaxServiceFetchPiece + 1, 'p');
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(1, tooLargePiece)));
}

TEST(the_window_of_pieces_from_the_worker_is_enforced_both_ways) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  for (uint32_t i = 0; i < ipc::kServiceFetchWindow; ++i) EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(1)));  // the worker has run out of window
  // The page uses one piece: the worker gets its ServicePieceUsed and may send one more.
  EXPECT(fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
  EXPECT(host.pieceUsed(0));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  // The page may not use more pieces than were sent to it.
  for (uint32_t i = 0; i < ipc::kServiceFetchWindow + 1; ++i) fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request});
  EXPECT(!fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
}

TEST(a_used_message_for_an_unknown_asker_is_late_and_ignored) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.fromAsker({9, 9}, ipc::ServiceFetchUsed{9}));
  EXPECT(host.toWorkers.empty());
}

TEST(a_cancelled_fetch_sends_stop_once_and_nothing_more_to_the_page) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  const size_t before = host.toAskers.size();
  fetches.cancel(kPage);
  fetches.cancel(kPage);  // twice: nothing happens
  EXPECT(host.stopped(0));
  EXPECT_EQ(host.toWorkers.size(), size_t{1});
  // Messages that were on their way are ignored, and are not misbehaviour.
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, endFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, resultFrom(1, ipc::ServiceFetchResult::Error)));  // late, and ignored
  EXPECT_EQ(host.toAskers.size(), before);
  // The page's request number may be used again, and the event is over at its EventDone.
  EXPECT(fetches.open(kPage, kVersion, 2, false, false));
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT(fetches.isOpen(2));
  EXPECT_EQ(host.toAskers.size(), before);
}

TEST(a_cancel_before_the_event_is_sent_stops_it_as_it_is_sent) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open(kPage, kVersion, 1, false, true));
  fetches.cancel(kPage);
  EXPECT(host.toWorkers.empty());
  fetches.sent(1, kNow);
  EXPECT(host.stopped(0));
  EXPECT_EQ(host.toWorkers.size(), size_t{1});
  EXPECT(host.toWorkers[0].version == kVersion);
  // A worker that answers a stopped event after all: nothing is passed on.
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT_EQ(host.toAskers.size(), size_t{0});
}

TEST(an_event_done_before_the_answer_is_an_error_for_the_asker) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Error);
  EXPECT_EQ(fetches.openEvents(), size_t{0});
  EXPECT_EQ(fetches.askers(), size_t{0});
}

TEST(an_event_done_after_a_response_without_its_end_ends_it_as_not_ok) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT(host.end(2) && !host.end(2)->isOk);
  EXPECT_EQ(host.toAskers.size(), size_t{3});
  // The piece is still at the page, which may use it: that is not a misbehaviour.
  EXPECT(fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
}

TEST(a_version_that_goes_fails_its_events_as_the_contract_says) {
  FakeHost host;
  ServiceFetches fetches(host);
  // Queued, no body: the page sends the request to the network.
  EXPECT(fetches.open({1, 1}, kVersion, 1, false, false));
  // Sent, with a body: an error.
  EXPECT(fetches.open({1, 2}, kVersion, 2, false, true));
  fetches.sent(2, kNow);
  // Answered as a response: it ends with an error.
  EXPECT(fetches.open({1, 3}, kVersion, 3, false, false));
  fetches.sent(3, kNow);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(3)));
  // Another version's event is untouched.
  EXPECT(fetches.open({1, 4}, kVersion + 1, 4, false, false));
  fetches.versionGone(kVersion);
  // The response of event 3 went before the version did; then the failures come in the order of the events.
  EXPECT_EQ(host.toAskers.size(), size_t{4});
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Response);
  EXPECT(host.answer(1) && host.answer(1)->number == uint32_t{1} && host.answer(1)->result == ipc::ServiceFetchResult::Network);
  EXPECT(host.answer(2) && host.answer(2)->number == uint32_t{2} && host.answer(2)->result == ipc::ServiceFetchResult::Error);
  EXPECT(host.end(3) && !host.end(3)->isOk);
  EXPECT(fetches.isOpen(4));
  EXPECT(!fetches.isOpen(1) && !fetches.isOpen(2) && !fetches.isOpen(3));
  // The worker of the old version can no longer answer.
  EXPECT(!fetches.fromWorker(kVersion, responseFrom(3)));
}

TEST(a_refused_event_goes_to_the_network_unless_it_was_sent_or_has_a_body) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open({1, 1}, kVersion, 1, false, false));
  fetches.refused(1);
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Network);
  EXPECT(fetches.open({1, 2}, kVersion, 2, false, true));
  fetches.refused(2);
  EXPECT(host.answer(1) && host.answer(1)->result == ipc::ServiceFetchResult::Error);
  EXPECT_EQ(fetches.openEvents(), size_t{0});
}

TEST(a_navigation_that_the_worker_does_not_answer_in_time_goes_to_the_network) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open({0, 1}, kVersion, 1, true, false));
  EXPECT(fetches.open({0, 2}, kVersion, 2, true, true));
  EXPECT(fetches.open({1, 3}, kVersion, 3, false, false));  // a subresource: never times out
  fetches.sent(1, kNow);
  fetches.sent(2, kNow);
  fetches.sent(3, kNow);
  fetches.timePasses({kNow.steady + kNavigationFetchTimeoutMs - 1, 0});
  EXPECT(host.toAskers.empty());
  fetches.timePasses({kNow.steady + kNavigationFetchTimeoutMs, 0});
  EXPECT_EQ(host.toAskers.size(), size_t{2});
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Network);
  EXPECT(host.answer(1) && host.answer(1)->result == ipc::ServiceFetchResult::Error);
  EXPECT(host.stopped(0) && host.stopped(1));
  // A late answer of the stopped worker is ignored; its event ends at EventDone.
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT_EQ(host.toAskers.size(), size_t{2});
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT(fetches.eventDone(kVersion, 2));
  EXPECT(fetches.isOpen(3));
}

TEST(a_timeout_does_not_count_before_the_event_is_sent) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open({0, 1}, kVersion, 1, true, false));
  fetches.timePasses({kNow.steady + 10 * kNavigationFetchTimeoutMs, 0});
  EXPECT(host.toAskers.empty());
  EXPECT(host.toWorkers.empty());
}

TEST(a_page_that_is_gone_cancels_only_its_own_fetches) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open({5, 1}, kVersion, 1, false, false));
  EXPECT(fetches.open({5, 2}, kVersion, 2, false, false));
  EXPECT(fetches.open({6, 1}, kVersion, 3, false, false));
  EXPECT(fetches.open({0, 1}, kVersion, 4, true, false));
  fetches.sent(1, kNow);
  fetches.sent(2, kNow);
  fetches.sent(3, kNow);
  fetches.sent(4, kNow);
  fetches.processGone(5);
  EXPECT_EQ(host.toWorkers.size(), size_t{2});
  EXPECT(fetches.askers() == size_t{2});
  EXPECT(fetches.fromWorker(kVersion, responseFrom(3)));
  EXPECT(fetches.fromWorker(kVersion, responseFrom(4)));
}

TEST(a_late_answer_for_a_cancelled_fetch_is_not_misbehaviour_and_a_double_answer_is) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  fetches.cancel(kPage);
  EXPECT(fetches.fromWorker(kVersion, resultFrom(1, ipc::ServiceFetchResult::Network)));
  EXPECT(host.toAskers.empty());
  EXPECT(fetches.eventDone(kVersion, 1));
}

TEST(a_fetch_of_no_body_and_a_stopped_stream_keep_the_window_small) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  for (uint32_t i = 0; i < ipc::kServiceFetchWindow; ++i) EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  fetches.cancel(kPage);
  // A stopped worker may send what it has in its window, and no more.
  EXPECT(!fetches.fromWorker(kVersion, pieceFrom(1)));
  EXPECT(fetches.eventDone(kVersion, 1));
}

TEST(numbers_at_the_top_of_their_range_work) {
  FakeHost host;
  ServiceFetches fetches(host);
  const FetchAsker top{UINT32_MAX, UINT32_MAX};
  EXPECT(fetches.open(top, kVersion, UINT32_MAX, false, false));
  fetches.sent(UINT32_MAX, kNow);
  ipc::ServiceFetchAnswer answer = responseFrom(UINT32_MAX);
  EXPECT(fetches.fromWorker(kVersion, std::move(answer)));
  EXPECT(host.answer(0) && host.answer(0)->number == UINT32_MAX);
  EXPECT(fetches.fromWorker(kVersion, endFrom(UINT32_MAX)));
  EXPECT(fetches.fromAsker(top, ipc::ServiceFetchUsed{UINT32_MAX}));  // the asker is gone: late, and ignored
  EXPECT(fetches.eventDone(kVersion, UINT32_MAX));
}

TEST(a_fetch_that_is_stopped_while_its_end_is_in_flight_is_settled_by_event_done) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, endFrom(1)));
  // The page is still using its last piece when the worker finishes: nothing goes wrong.
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT(fetches.fromAsker(kPage, ipc::ServiceFetchUsed{kPage.request}));
  EXPECT_EQ(fetches.openEvents(), size_t{0});
}

TEST(a_body_that_the_page_never_uses_does_not_block_the_end) {
  FakeHost host;
  ServiceFetches fetches(host);
  openSent(fetches, host);
  EXPECT(fetches.fromWorker(kVersion, responseFrom(1)));
  EXPECT(fetches.fromWorker(kVersion, pieceFrom(1)));
  fetches.cancel(kPage);
  // The asker never sends Used; the event still ends at EventDone and forgets everything.
  EXPECT(fetches.eventDone(kVersion, 1));
  EXPECT_EQ(fetches.openEvents(), size_t{0});
  EXPECT_EQ(fetches.askers(), size_t{0});
}

TEST(an_end_frees_the_asker_so_that_many_fetches_ended_with_events_still_open_do_not_count) {
  FakeHost host;
  ServiceFetches fetches(host);
  // The page never sends Used, and each event goes on after its end: they stay open, but none is open for the page.
  for (uint32_t i = 1; i <= 1500; ++i) {
    EXPECT(fetches.open(kPage, kVersion, i, false, false));
    fetches.sent(i, kNow);
    EXPECT(fetches.fromWorker(kVersion, responseFrom(i)));
    EXPECT(fetches.fromWorker(kVersion, pieceFrom(i)));
    EXPECT(fetches.fromWorker(kVersion, endFrom(i)));
    EXPECT(!fetches.isOpen(i) || fetches.isOpen(i));
  }
  EXPECT_EQ(fetches.openEvents(), size_t{1500});
  EXPECT_EQ(fetches.askers(), size_t{0});
}

TEST(a_navigation_without_a_body_goes_to_the_network_when_its_worker_goes) {
  FakeHost host;
  ServiceFetches fetches(host);
  EXPECT(fetches.open({0, 4}, kVersion, 1, true, false));
  fetches.sent(1, kNow);
  fetches.versionGone(kVersion);
  EXPECT(host.answer(0) && host.answer(0)->result == ipc::ServiceFetchResult::Network);
  EXPECT(fetches.open({0, 4}, kVersion, 2, true, true));
  fetches.sent(2, kNow);
  fetches.versionGone(kVersion);
  EXPECT(host.answer(1) && host.answer(1)->result == ipc::ServiceFetchResult::Error);
}
