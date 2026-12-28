// The message ports of a session, without processes.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "browser/port_router.h"
#include "browser/worker_ports.h"
#include "browser/worker_script.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {
using End = WorkerPorts::End;
}

TEST(own_numbers_rise_per_process) {
  WorkerPorts ports;
  EXPECT(ports.claim(7, 1));
  EXPECT(ports.claim(7, 5));
  EXPECT(!ports.claim(7, 5));  // not rising
  EXPECT(!ports.claim(7, 3));
  EXPECT(!ports.claim(7, 0));
  EXPECT(!ports.claim(7, ipc::kFirstGivenPort));
  EXPECT(ports.claim(8, 1));  // each process counts its own
}

TEST(given_numbers_are_per_process_and_rising) {
  WorkerPorts ports;
  EXPECT_EQ(ports.give(7), ipc::kFirstGivenPort);
  EXPECT_EQ(ports.give(7), ipc::kFirstGivenPort + 1);
  EXPECT_EQ(ports.give(8), ipc::kFirstGivenPort);
}

TEST(a_port_is_paired_both_ways_and_then_closed) {
  WorkerPorts ports;
  ports.pair({1, 1}, {2, ipc::kFirstGivenPort}, false);
  EXPECT(ports.find({1, 1}).has_value());
  EXPECT(ports.find({2, ipc::kFirstGivenPort}).has_value());
  EXPECT_EQ(ports.find({1, 1})->peer.process, uint32_t{2});
  EXPECT_EQ(ports.find({2, ipc::kFirstGivenPort})->peer.port, ipc::PortId{1});
  EXPECT_EQ(ports.openCount(1), size_t{1});
  EXPECT_EQ(ports.openCount(2), size_t{1});

  const auto gone = ports.remove({2, ipc::kFirstGivenPort});
  EXPECT(gone.has_value());
  EXPECT_EQ(gone->peer.process, uint32_t{1});
  EXPECT(!ports.find({1, 1}).has_value());
  EXPECT_EQ(ports.openCount(1), size_t{0});
  EXPECT(!ports.remove({1, 1}).has_value());
}

TEST(closed_ports_are_told_from_those_that_never_were) {
  WorkerPorts ports;
  EXPECT(ports.claim(1, 1));
  EXPECT(ports.claim(1, 4));
  ports.pair({1, 4}, {2, ipc::kFirstGivenPort}, false);
  EXPECT(!ports.wasClosed(1, 4));  // still open
  ports.remove({1, 4});
  EXPECT(ports.wasClosed(1, 4));
  EXPECT(ports.wasClosed(1, 1));  // a number that was claimed, and is numbered below the last one
  EXPECT(!ports.wasClosed(1, 5));  // never was
  EXPECT(!ports.wasClosed(9, 1));  // no such process

  const ipc::PortId given = ports.give(2);
  ports.pair({1, 6}, {2, given}, false);
  ports.remove({2, given});
  EXPECT(ports.wasClosed(2, given));
  EXPECT(!ports.wasClosed(2, given + 1));
}

TEST(removing_a_process_takes_its_ports_and_their_other_ends) {
  WorkerPorts ports;
  ports.pair({1, 1}, {2, ipc::kFirstGivenPort}, false);
  ports.pair({1, 2}, {3, ipc::kFirstGivenPort}, true);
  ports.pair({4, 1}, {5, ipc::kFirstGivenPort}, false);
  const auto removed = ports.removeAll(1);
  EXPECT_EQ(removed.size(), size_t{2});
  EXPECT(removed[0].second.isConnection == false && removed[1].second.isConnection == true);
  EXPECT(!ports.find({2, ipc::kFirstGivenPort}).has_value());
  EXPECT(!ports.find({3, ipc::kFirstGivenPort}).has_value());
  EXPECT(ports.find({4, 1}).has_value());  // others stay
  EXPECT_EQ(ports.openCount(2), size_t{0});
  EXPECT_EQ(ports.openCount(4), size_t{1});
  EXPECT(ports.removeAll(1).empty());
}

// Pages may start workers on their own site; an upgraded page may take an https script.
TEST(workers_may_start_on_the_same_site_and_upgrades_count) {
  const auto may = [](const char* page, const char* script) {
    const auto p = url::Url::parse(page), s = url::Url::parse(script);
    return p && s && mayStartWorker(*p, *s);
  };
  EXPECT(may("http://a.test", "http://a.test/w.js"));
  EXPECT(may("https://a.test", "https://a.test/w.js"));
  EXPECT(may("http://a.test", "https://a.test/w.js"));   // upgraded by the page's policy
  EXPECT(may("http://a.test:8080", "https://a.test/w.js"));
  EXPECT(!may("https://a.test", "http://a.test/w.js"));  // never the reverse
  EXPECT(!may("http://a.test", "http://b.test/w.js"));   // another site
  EXPECT(!may("http://a.test", "ftp://a.test/w.js"));
  EXPECT(!may("https://a.test", "https://b.test/w.js"));
}

namespace {
ipc::SendToPort messageOn(ipc::PortId port, size_t bytes = 1) {
  ipc::SendToPort m;
  m.port = port;
  m.message = ipc::Bytes::of(std::string(bytes, 'x'));
  return m;
}
}  // namespace

// A port that travels with a message waits for its link: what is sent to it is kept in order.
TEST(messages_to_a_held_port_wait_in_order) {
  WorkerPorts ports;
  EXPECT(ports.claim(1, 3));
  ports.hold({1, 3});
  EXPECT(ports.isHeld({1, 3}));
  EXPECT(!ports.find({1, 3}).has_value());
  ports.wait({1, 3}, messageOn(3, 1));
  ports.wait({1, 3}, messageOn(3, 2));
  EXPECT_EQ(ports.waitingOf(1), size_t{2});
  const WorkerPorts::Held held = ports.take({1, 3});
  EXPECT_EQ(held.waiting.size(), size_t{2});
  EXPECT_EQ(held.waiting[0].message.small.size(), size_t{1});
  EXPECT_EQ(held.waiting[1].message.small.size(), size_t{2});
  EXPECT(!held.closed);
  EXPECT(!ports.isHeld({1, 3}));
  EXPECT_EQ(ports.waitingOf(1), size_t{0});
  EXPECT(ports.take({1, 3}).waiting.empty());  // taken once
}

// The counts are per process that sent the messages, and go down again when they are taken or when it is gone.
TEST(waiting_messages_are_counted_per_sender) {
  WorkerPorts ports;
  ports.claim(1, 1);
  ports.claim(1, 2);
  ports.claim(2, 1);
  ports.hold({1, 1});
  ports.hold({1, 2});
  ports.hold({2, 1});
  ports.wait({1, 1}, messageOn(1));
  ports.wait({1, 2}, messageOn(2));
  ports.wait({2, 1}, messageOn(1));
  EXPECT_EQ(ports.waitingOf(1), size_t{2});
  EXPECT_EQ(ports.waitingOf(2), size_t{1});
  EXPECT_EQ(ports.waitingOf(3), size_t{0});
  ports.take({1, 2});
  EXPECT_EQ(ports.waitingOf(1), size_t{1});
  // A process that is gone keeps what it has sent: its message may still be on its way.
  ports.removeAll(1);
  EXPECT_EQ(ports.waitingOf(1), size_t{1});
  EXPECT_EQ(ports.take({1, 1}).waiting.size(), size_t{1});
  EXPECT_EQ(ports.waitingOf(1), size_t{0});
}

TEST(large_messages_waiting_are_counted_apart) {
  WorkerPorts ports;
  ports.claim(1, 1);
  ports.hold({1, 1});
  ipc::SendToPort large;
  large.port = 1;
  large.message.large.push_back(ipc::SharedBlob{});
  ports.wait({1, 1}, std::move(large));
  ports.wait({1, 1}, messageOn(1));
  EXPECT_EQ(ports.waitingOf(1), size_t{2});
  EXPECT_EQ(ports.largeWaitingOf(1), size_t{1});
  ports.take({1, 1});
  EXPECT_EQ(ports.largeWaitingOf(1), size_t{0});
}

// A close that comes while messages wait is kept, so that the port closes after them.
TEST(a_close_of_a_held_port_comes_after_what_waits) {
  WorkerPorts ports;
  ports.claim(1, 1);
  ports.hold({1, 1});
  ports.wait({1, 1}, messageOn(1));
  ports.closeHeld({1, 1});
  EXPECT(ports.isHeldClosed({1, 1}));
  const WorkerPorts::Held held = ports.take({1, 1});
  EXPECT_EQ(held.waiting.size(), size_t{1});
  EXPECT(held.closed);
  EXPECT(!ports.isHeldClosed({1, 1}));
  ports.closeHeld({1, 1});  // not held any more: nothing happens
  EXPECT(!ports.isHeld({1, 1}));
}

// The routing without processes: a sink keeps what is sent to the processes that are there, in order.
namespace {
class FakeSink : public PortSink {
 public:
  std::set<uint32_t> there;
  std::map<uint32_t, std::vector<ipc::BrowserToRenderer>> sent;

  void send(uint32_t process, ipc::BrowserToRenderer m) override {
    if (there.contains(process)) sent[process].push_back(std::move(m));
  }
  std::optional<size_t> queued(uint32_t process) override {
    if (!there.contains(process)) return std::nullopt;
    return waiting[process];
  }
  std::map<uint32_t, size_t> waiting;  // messages queued for a process: set it to make it busy
  void misbehaved(uint32_t process) override { ended.push_back(process); }
  std::vector<uint32_t> ended;
};

ipc::SendToPort textOn(ipc::PortId port, const std::string& text, std::vector<ipc::PortId> ports = {}) {
  ipc::SendToPort m;
  m.port = port;
  m.message = ipc::Bytes::of(text);
  m.ports = std::move(ports);
  return m;
}

// "m<port>:<text>" for a message and "c<port>" for a close, in order, joined by spaces.
std::string describe(const std::vector<ipc::BrowserToRenderer>& msgs) {
  std::string out;
  for (const auto& m : msgs) {
    if (!out.empty()) out += ' ';
    if (const auto* p = std::get_if<ipc::PortMessage>(&m)) {
      out += "m" + std::to_string(p->port) + ":" + std::string(p->message.small.begin(), p->message.small.end());
    } else if (const auto* c = std::get_if<ipc::PortClosed>(&m)) {
      out += "c" + std::to_string(c->port);
    }
  }
  return out;
}

const std::string n0 = std::to_string(ipc::kFirstGivenPort);
const std::string n1 = std::to_string(ipc::kFirstGivenPort + 1);
}  // namespace

// Point 7: hold, wait, close of the sender, pass, and the order of what reaches the receiver.
TEST(a_held_port_passes_what_waited_in_order_and_then_closes) {
  WorkerPorts ports;
  FakeSink sink;
  sink.there = {1, 2};
  PortRouter router(ports, sink);
  EXPECT(router.holdPorts(1, {5}));
  EXPECT(router.sendToPort(1, textOn(5, "a")));
  EXPECT(router.sendToPort(1, textOn(5, "b")));
  EXPECT_EQ(ports.waitingOf(1), size_t{2});
  EXPECT(router.closePort(1, ipc::ClosePort{5}));
  EXPECT(sink.sent[2].empty());  // nothing goes out before the port is passed
  const auto numbers = router.passPorts(1, {5}, 2);
  router.flushPassed();
  EXPECT_EQ(numbers.size(), size_t{1});
  EXPECT_EQ(numbers.front(), ipc::kFirstGivenPort);
  EXPECT_EQ(describe(sink.sent[2]), "m" + n0 + ":a m" + n0 + ":b c" + n0);
  EXPECT(sink.sent[1].empty());
  EXPECT(ports.holdsNothing());
  EXPECT_EQ(ports.openCount(1), size_t{0});
}

// Point 2: the sender of held ports is gone. What it sent still goes out when the port is passed, and a port that
// the waiting message carries, held behind the first one, is passed on with it; both close after what waits.
TEST(a_gone_sender_still_sends_what_waited_for_its_held_ports) {
  WorkerPorts ports;
  FakeSink sink;
  sink.there = {1, 2};
  PortRouter router(ports, sink);
  EXPECT(router.holdPorts(1, {5}));
  EXPECT(router.sendToPort(1, textOn(5, "a", {6})));  // carries port 6, which is held behind 5
  EXPECT(router.sendToPort(1, textOn(6, "b")));
  EXPECT(router.sendToPort(1, textOn(5, "c")));
  EXPECT(router.gone(1).empty());  // no links: its held ports are closed instead
  sink.there.erase(1);
  EXPECT(ports.isHeldClosed({1, 5}));
  EXPECT(ports.isHeldClosed({1, 6}));
  const auto numbers = router.passPorts(1, {5}, 2);
  router.flushPassed();
  EXPECT_EQ(numbers.front(), ipc::kFirstGivenPort);
  EXPECT_EQ(describe(sink.sent[2]), "m" + n0 + ":a m" + n0 + ":c c" + n0 + " m" + n1 + ":b c" + n1);
  EXPECT(ports.holdsNothing());
  EXPECT(!ports.hasCounters(1));
}

// Point 2: a receiver that is not there gets no numbers, no link and no counters; the port is closed at once.
TEST(a_port_passed_to_a_receiver_that_is_gone_is_closed_and_leaves_nothing) {
  WorkerPorts ports;
  FakeSink sink;
  sink.there = {1};
  PortRouter router(ports, sink);
  EXPECT(router.holdPorts(1, {5}));
  EXPECT(router.sendToPort(1, textOn(5, "x")));
  const auto numbers = router.passPorts(1, {5}, 2);
  router.flushPassed();
  EXPECT_EQ(numbers.size(), size_t{1});
  EXPECT_EQ(numbers.front(), ipc::PortId{0});
  EXPECT_EQ(describe(sink.sent[1]), "c5");
  EXPECT(!ports.hasCounters(2));
  EXPECT(ports.holdsNothing());
}

// Point 2: the process that is gone takes its links out, and the caller tells the peers of them.
TEST(a_gone_process_gives_back_its_links_for_their_peers) {
  WorkerPorts ports;
  FakeSink sink;
  sink.there = {1, 2};
  PortRouter router(ports, sink);
  ports.pair({1, 3}, {2, 4}, false);
  EXPECT(router.holdPorts(1, {5}));
  const auto links = router.gone(1);
  EXPECT_EQ(links.size(), size_t{1});
  EXPECT(links.front().first == (WorkerPorts::End{1, 3}));
  EXPECT(links.front().second.peer == (WorkerPorts::End{2, 4}));
  EXPECT(ports.isHeldClosed({1, 5}));
  EXPECT(ports.find({2, 4}) == std::nullopt);
}

// Point 3: a port that comes over the limit of the sender is closed, and gets no number.
TEST(a_port_over_the_open_limit_of_the_sender_is_closed) {
  WorkerPorts ports;
  FakeSink sink;
  sink.there = {1, 2};
  PortRouter router(ports, sink);
  for (ipc::PortId i = 1; i <= kMaxPorts; ++i) ports.pair({1, 100 + i}, {3, 100 + i}, false);
  EXPECT_EQ(ports.openCount(1), kMaxPorts);
  EXPECT(router.holdPorts(1, {5}));
  EXPECT(router.sendToPort(1, textOn(5, "x")));
  const auto numbers = router.passPorts(1, {5}, 2);
  router.flushPassed();
  EXPECT_EQ(numbers.front(), ipc::PortId{0});
  EXPECT(!ports.isHeld({1, 5}));
  EXPECT_EQ(describe(sink.sent[1]), "c5");
  EXPECT(sink.sent[2].empty());
  EXPECT(!ports.hasCounters(2));
}

// Point 3: the same for the receiver, whose open ports are at the limit.
TEST(a_port_over_the_open_limit_of_the_receiver_is_closed) {
  WorkerPorts ports;
  FakeSink sink;
  sink.there = {1, 2};
  PortRouter router(ports, sink);
  for (ipc::PortId i = 1; i <= kMaxPorts; ++i) ports.pair({2, 100 + i}, {3, 100 + i}, false);
  EXPECT(router.holdPorts(1, {5}));
  const auto numbers = router.passPorts(1, {5}, 2);
  EXPECT_EQ(numbers.front(), ipc::PortId{0});
  EXPECT(!ports.isHeld({1, 5}));
  EXPECT_EQ(ports.openCount(2), kMaxPorts);
}

// Point A: P carries Q, and Q carries R, all held in the sender S. P is passed on while the receiver T refuses: its
// link is closed by T, or T is too busy. The ports that the passed message carries are refused and released with it,
// whether S is there or gone. Nothing is held at the end.
namespace {
// Holds P, then Q behind P and R behind Q, with the messages that carry them; passes P to T, as passPorts() does.
void chainPassedToReceiver(WorkerPorts& ports, FakeSink& sink, PortRouter& router) {
  sink.there = {1, 2};
  EXPECT(router.holdPorts(1, {5}));
  EXPECT(router.sendToPort(1, textOn(5, "a", {6})));  // P = 5 carries Q = 6
  EXPECT(router.sendToPort(1, textOn(6, "b", {7})));  // Q = 6 carries R = 7
  EXPECT(ports.isHeld({1, 5}));
  EXPECT(ports.isHeld({1, 6}));
  EXPECT(ports.isHeld({1, 7}));
}
}  // namespace

TEST(a_chain_refused_by_a_closed_receiver_with_the_sender_there_holds_nothing) {
  WorkerPorts ports;
  FakeSink sink;
  PortRouter router(ports, sink);
  chainPassedToReceiver(ports, sink, router);
  const auto numbers = router.passPorts(1, {5}, 2);
  EXPECT_EQ(numbers.size(), size_t{1});
  EXPECT(router.closePort(2, ipc::ClosePort{numbers.front()}));  // the receiver closes the link before the flush
  router.flushPassed();
  EXPECT_EQ(describe(sink.sent[2]), std::string(""));
  EXPECT(ports.holdsNothing());
  EXPECT(sink.ended.empty());
}

TEST(a_chain_refused_by_a_closed_receiver_with_the_sender_gone_holds_nothing) {
  WorkerPorts ports;
  FakeSink sink;
  PortRouter router(ports, sink);
  chainPassedToReceiver(ports, sink, router);
  router.gone(1);
  sink.there.erase(1);
  const auto numbers = router.passPorts(1, {5}, 2);
  EXPECT(router.closePort(2, ipc::ClosePort{numbers.front()}));
  router.flushPassed();
  EXPECT(ports.holdsNothing());
  EXPECT(!ports.hasCounters(1));
  EXPECT_EQ(sink.ended.size(), size_t{1});  // the sender's message could not be routed: it is ended
}

TEST(a_chain_refused_by_a_busy_receiver_with_the_sender_there_holds_nothing) {
  WorkerPorts ports;
  FakeSink sink;
  PortRouter router(ports, sink);
  chainPassedToReceiver(ports, sink, router);
  const auto numbers = router.passPorts(1, {5}, 2);
  sink.waiting[2] = 10000;  // kMaxWaitingPorts: the receiver is too busy for another message
  router.flushPassed();
  EXPECT(ports.holdsNothing());
  EXPECT_EQ(numbers.front(), ipc::kFirstGivenPort);
  EXPECT_EQ(describe(sink.sent[2]), "c" + n0);  // the receiver is told that the link is closed
}

TEST(a_chain_refused_by_a_busy_receiver_with_the_sender_gone_holds_nothing) {
  WorkerPorts ports;
  FakeSink sink;
  PortRouter router(ports, sink);
  chainPassedToReceiver(ports, sink, router);
  router.gone(1);
  sink.there.erase(1);
  router.passPorts(1, {5}, 2);
  sink.waiting[2] = 10000;
  router.flushPassed();
  EXPECT(ports.holdsNothing());
  EXPECT(!ports.hasCounters(1));
}
