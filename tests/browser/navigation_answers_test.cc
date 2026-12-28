// The bodies of navigations that workers answer, relayed to the network, without processes.

#include <cstdint>
#include <string>
#include <vector>

#include "browser/navigation_answers.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

struct FakeHost : NavigationAnswers::Host {
  struct Data {
    ipc::NavigationId navigation = 0;
    std::string data;
  };
  struct End {
    ipc::NavigationId navigation = 0;
    bool isOk = false;
  };
  std::vector<Data> datas;
  std::vector<End> ends;
  std::vector<uint32_t> used, stopped, ended;

  void answerData(ipc::NavigationId navigation, ipc::Bytes data) override {
    datas.push_back({navigation, data.take(1 << 20).value_or("")});
  }
  void answerEnd(ipc::NavigationId navigation, bool isOk) override { ends.push_back({navigation, isOk}); }
  void pieceUsed(uint32_t asker) override { used.push_back(asker); }
  void stopAsker(uint32_t asker) override { stopped.push_back(asker); }
  void endAsker(uint32_t asker) override { ended.push_back(asker); }
};

ServiceFetches::ToAsker dataOf(uint32_t event, const std::string& text) {
  ipc::ServiceFetchData m;
  m.number = event;
  m.data = ipc::Bytes::of(text);
  return m;
}

ServiceFetches::ToAsker endOf(uint32_t event, bool isOk = true) {
  ipc::ServiceFetchEnd m;
  m.number = event;
  m.isOk = isOk;
  return m;
}

}  // namespace

TEST(a_body_is_relayed_to_its_navigation_until_its_end) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  EXPECT_EQ(answers.size(), size_t{1});
  const auto receive = answers.receiver(1);
  receive(dataOf(1, "one"));
  receive(dataOf(1, "two"));
  receive(endOf(1));
  EXPECT_EQ(host.datas.size(), size_t{2});
  EXPECT(host.datas[0].navigation == 5 && host.datas[0].data == "one");
  EXPECT(host.datas[1].navigation == 5 && host.datas[1].data == "two");
  EXPECT(host.ends.size() == 1 && host.ends[0].navigation == 5 && host.ends[0].isOk);
  EXPECT(host.ended.size() == 1 && host.ended[0] == 1);
  EXPECT_EQ(answers.size(), size_t{0});
}

TEST(a_late_message_after_the_end_is_ignored) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  const auto receive = answers.receiver(1);
  receive(endOf(1, false));
  receive(dataOf(1, "late"));
  receive(endOf(1));
  EXPECT(host.datas.empty());
  EXPECT_EQ(host.ends.size(), size_t{1});
  EXPECT(!host.ends[0].isOk);
}

TEST(a_used_piece_is_told_to_the_worker_while_the_body_goes_on) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  answers.used(5);
  EXPECT(host.used.size() == 1 && host.used[0] == 1);
  answers.used(9);  // a navigation that has no body
  EXPECT_EQ(host.used.size(), size_t{1});
  answers.receiver(1)(dataOf(1, "still"));
  EXPECT_EQ(host.datas.size(), size_t{1});
}

TEST(the_body_of_a_shown_page_survives_a_new_navigation_of_its_tab) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  answers.delivered(5, 2);  // shown by page process 2
  answers.start(6, 3);      // the tab's next navigation, which is still pending
  answers.ended(6);         // ... and cancelled
  EXPECT(host.stopped.size() == 1 && host.stopped[0] == 3);
  answers.receiver(1)(dataOf(1, "shown"));
  EXPECT(host.datas.size() == 1 && host.datas[0].navigation == 5);
}

TEST(a_cancelled_navigation_stops_its_body_at_once) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  answers.ended(5);
  EXPECT(host.stopped.size() == 1 && host.stopped[0] == 1);
  answers.receiver(1)(dataOf(1, "late"));
  answers.used(5);
  EXPECT(host.datas.empty() && host.used.empty());
  EXPECT_EQ(answers.size(), size_t{0});
}

TEST(the_gone_page_stops_only_the_bodies_delivered_to_it) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  answers.delivered(5, 2);
  answers.start(6, 3);
  answers.delivered(6, 4);
  answers.clientGone(2);
  EXPECT(host.stopped.size() == 1 && host.stopped[0] == 1);
  EXPECT_EQ(answers.size(), size_t{1});
  answers.receiver(3)(dataOf(1, "kept"));
  EXPECT_EQ(host.datas.size(), size_t{1});
}

TEST(a_gone_network_stops_every_body) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(5, 1);
  answers.start(6, 2);
  answers.networkGone();
  EXPECT_EQ(host.stopped.size(), size_t{2});
  EXPECT_EQ(answers.size(), size_t{0});
}

TEST(a_navigation_without_a_number_or_a_second_start_is_refused) {
  FakeHost host;
  NavigationAnswers answers(host);
  answers.start(0, 1);
  EXPECT_EQ(answers.size(), size_t{0});
  answers.start(5, 1);
  answers.start(6, 1);  // the same asker again
  answers.start(5, 2);  // the same navigation again
  EXPECT_EQ(answers.size(), size_t{1});
  answers.receiver(1)(dataOf(1, "x"));
  EXPECT(host.datas.size() == 1 && host.datas[0].navigation == 5);
}
