// The message ports of a session, without processes.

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
