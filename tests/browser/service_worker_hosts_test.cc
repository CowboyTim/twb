// The bookkeeping of the service worker hosts: which process runs which version, and the starts that wait for room.
// No processes.

#include "browser/service_worker_hosts.h"
#include "browser/service_worker_running.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

TEST(a_version_has_one_process_and_a_stale_one_is_not_its_process) {
  RunningVersions running;
  running.start(10, 100);
  EXPECT_EQ(running.processOf(10), uint32_t{100});
  EXPECT(running.versionOf(100).has_value());
  EXPECT_EQ(*running.versionOf(100), VersionId{10});
  EXPECT(!running.versionOf(101).has_value());  // never was
  EXPECT_EQ(running.processOf(11), uint32_t{0});
  EXPECT_EQ(running.size(), size_t{1});

  // The version starts again: its old process is forgotten, and no longer counts for it.
  EXPECT_EQ(running.forgetVersion(10), uint32_t{100});
  EXPECT(!running.versionOf(100).has_value());
  EXPECT_EQ(running.forgetVersion(10), uint32_t{0});
  running.start(10, 102);
  EXPECT_EQ(running.processOf(10), uint32_t{102});
  // The exit of the old process does not take the new one away.
  EXPECT(!running.forgetProcess(100).has_value());
  EXPECT_EQ(running.processOf(10), uint32_t{102});
  EXPECT_EQ(*running.forgetProcess(102), VersionId{10});
  EXPECT_EQ(running.processOf(10), uint32_t{0});
  EXPECT_EQ(running.size(), size_t{0});
}

TEST(a_process_of_another_version_counts_for_that_one_only) {
  RunningVersions running;
  running.start(1, 7);
  running.start(2, 8);
  EXPECT_EQ(*running.forgetProcess(8), VersionId{2});
  EXPECT_EQ(running.processOf(1), uint32_t{7});
  EXPECT_EQ(running.size(), size_t{1});
}

TEST(starts_wait_in_order_past_the_number_that_may_run) {
  StartQueue<int> queue(3, 1000);
  EXPECT(queue.push(1, 10, 1));
  EXPECT(queue.push(2, 20, 1));
  EXPECT(queue.push(3, 30, 1));
  EXPECT(!queue.push(4, 40, 1));  // no room for a fourth
  EXPECT_EQ(queue.size(), size_t{3});
  const auto first = queue.pop();
  EXPECT(first.has_value());
  EXPECT_EQ(first->version, VersionId{1});
  EXPECT_EQ(first->value, 10);
  EXPECT(queue.push(4, 40, 1));  // room again
  EXPECT_EQ(queue.pop()->version, VersionId{2});
  EXPECT_EQ(queue.pop()->version, VersionId{3});
  EXPECT_EQ(queue.pop()->version, VersionId{4});
  EXPECT(!queue.pop().has_value());
}

TEST(the_queue_of_starts_is_bounded_by_their_bytes) {
  StartQueue<int> queue(100, 64);
  EXPECT(queue.push(1, 0, 40));
  EXPECT(!queue.push(2, 0, 25));  // 65 would be over the limit
  EXPECT_EQ(queue.bytes(), size_t{40});
  EXPECT(queue.push(3, 0, 24));
  EXPECT_EQ(queue.bytes(), size_t{64});
  EXPECT(!queue.push(4, 0, 1));
  queue.pop();
  EXPECT_EQ(queue.bytes(), size_t{24});
  EXPECT(queue.push(5, 0, 40));
  EXPECT(!queue.push(6, 0, size_t(-1)));  // no overflow in the sum
}

TEST(a_stopped_version_takes_its_waiting_starts_away) {
  StartQueue<int> queue(10, 100);
  queue.push(1, 0, 10);
  queue.push(2, 0, 20);
  queue.push(1, 0, 30);
  queue.drop(1);
  EXPECT_EQ(queue.size(), size_t{1});
  EXPECT_EQ(queue.bytes(), size_t{20});
  EXPECT_EQ(queue.pop()->version, VersionId{2});
  EXPECT_EQ(queue.bytes(), size_t{0});
}

// The one timer waits for the earliest time of the workers and of the fetches, and not into the past.
TEST(the_timer_waits_for_the_earliest_time) {
  EXPECT_EQ(serviceTimerDelay(std::nullopt, std::nullopt, 1000), int64_t{-1});  // nothing to wait for
  EXPECT_EQ(serviceTimerDelay(std::optional<int64_t>(1500), std::nullopt, 1000), int64_t{500});
  EXPECT_EQ(serviceTimerDelay(std::nullopt, std::optional<int64_t>(1200), 1000), int64_t{200});
  EXPECT_EQ(serviceTimerDelay(std::optional<int64_t>(1500), std::optional<int64_t>(1200), 1000), int64_t{200});
  EXPECT_EQ(serviceTimerDelay(std::optional<int64_t>(900), std::optional<int64_t>(1200), 1000), int64_t{0});  // due already
}

// Point 4: a report about a run is for the latest start of its version only. A run that ends, and whose version starts
// again before the report runs, is stale; so is one whose version has ended. A start that waits keeps its number.
TEST(a_report_about_a_run_is_stale_once_its_version_starts_again) {
  StartNumbers starts;
  const uint64_t first = starts.begin(10);
  EXPECT(starts.isLatest(10, first));
  const uint64_t second = starts.begin(10);  // asked while run `first` is still to be reported
  EXPECT(!starts.isLatest(10, first));
  EXPECT(starts.isLatest(10, second));
  EXPECT(!starts.isLatest(11, second));  // another version
  EXPECT(!starts.isLatest(10, 0));       // never a number
  starts.end(10);
  EXPECT(!starts.isLatest(10, second));
}

TEST(a_start_that_waits_for_room_keeps_its_number) {
  StartNumbers starts;
  StartQueue<uint64_t> queue(4, 100);
  const uint64_t first = starts.begin(10);
  EXPECT(queue.push(10, first, 1));
  const uint64_t second = starts.begin(10);
  EXPECT(queue.push(10, second, 1));
  // The starts run in order, as they came, even when the first one is stale by now: its report is then skipped.
  EXPECT(!starts.isLatest(10, first));
  const auto next = queue.pop();
  EXPECT(next.has_value());
  EXPECT_EQ(next->value, first);
  const auto after = queue.pop();
  EXPECT(after.has_value());
  EXPECT_EQ(after->value, second);
  EXPECT(starts.isLatest(10, after->value));
  queue.push(10, second, 1);  // waits again, with its number
  // Ended while it waits: the queued start is dropped, and its number is no longer the latest.
  starts.end(10);
  queue.drop(10);
  EXPECT(!starts.isLatest(10, second));
  EXPECT_EQ(queue.size(), size_t{0});
}
