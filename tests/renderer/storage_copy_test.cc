#include "renderer/storage_copy.h"

#include <deque>

#include "test.h"

using namespace twb;
using namespace twb::ipc;
using renderer::bytesOf;
using renderer::StorageCopy;
using renderer::textOf;

namespace {

// What the browser process does, with two pages that hear of changes when told to.
struct Pages {
  struct Page {
    explicit Page(Pages& all, size_t index)
        : copy(false, [&all] { return all.contents(); }, [&all, index](ChangeStorage m) { all.asked.emplace_back(index, std::move(m)); }) {}
    StorageCopy copy;
    std::deque<StorageChanged> inbox;
  };
  Pages() : a(*this, 0), b(*this, 1) {}

  std::optional<StorageContents> contents() {
    std::vector<StorageItem> list;
    for (const auto& [k, v] : items) list.push_back({bytesOf(k), bytesOf(v)});
    return StorageContents{SharedBlob::create(encode(list)), version};
  }
  // The browser handles one request, and tells both.
  void handle() {
    auto [from, m] = std::move(asked.front());
    asked.pop_front();
    ++version;
    const auto key = m.key.empty() ? std::nullopt : textOf(*m.key[0].take(kMaxStorage));
    const auto value = m.value.empty() ? std::nullopt : textOf(*m.value[0].take(kMaxStorage));
    if (!key) {
      items.clear();
    } else if (value) {
      items[*key] = *value;
    } else {
      items.erase(*key);
    }
    for (Page* p : {&a, &b}) {
      StorageChanged c{.isOwn = p == (from == 0 ? &a : &b), .version = version};
      if (key) c.key.push_back(Bytes::of(bytesOf(*key)));
      if (value) c.value.push_back(Bytes::of(bytesOf(*value)));
      p->inbox.push_back(std::move(c));
    }
  }
  static void hear(Page& p) {
    EXPECT(p.copy.onChanged(p.inbox.front()));
    p.inbox.pop_front();
  }
  void settle() {
    while (!asked.empty()) handle();
    while (!a.inbox.empty()) hear(a);
    while (!b.inbox.empty()) hear(b);
    EXPECT(a.copy.items() == items);
    EXPECT(b.copy.items() == items);
  }

  std::map<std::u16string, std::u16string> items;
  uint64_t version = 0;
  std::deque<std::pair<size_t, ChangeStorage>> asked;
  Page a, b;
};

}  // namespace

TEST(changes_reach_the_other_page) {
  Pages p;
  p.items[u"old"] = u"1";
  EXPECT(p.b.copy.items().contains(u"old"));
  EXPECT(p.a.copy.set(u"x", std::u16string(1, char16_t{0xD800})));
  p.a.copy.remove(u"old");
  p.settle();
  EXPECT_EQ(p.items.size(), size_t{1});
}

TEST(the_last_change_wins_everywhere) {
  Pages p;
  p.b.copy.items();
  p.a.copy.set(u"k", u"a");
  p.b.copy.set(u"k", u"b");
  p.handle();
  Pages::hear(p.b);  // of a's change, while its own is still to come
  EXPECT(p.b.copy.items().at(u"k") == u"b");
  p.settle();
  EXPECT(p.items[u"k"] == u"b");
}

TEST(clearing_and_setting_at_once) {
  Pages p;
  p.items = {{u"1", u"x"}, {u"2", u"y"}};
  p.b.copy.items();
  p.a.copy.clear();
  p.b.copy.set(u"2", u"z");
  p.b.copy.set(u"3", u"w");
  p.settle();
  EXPECT_EQ(p.items.size(), size_t{2});
  p.a.copy.set(u"4", u"v");
  p.b.copy.clear();
  p.settle();
  EXPECT(p.items.empty());
}

TEST(news_from_before_the_copy_do_not_undo_it) {
  Pages p;
  p.a.copy.set(u"k", u"1");
  p.a.copy.set(u"k", u"2");
  p.handle();
  p.handle();
  EXPECT(p.b.copy.items().at(u"k") == u"2");
  Pages::hear(p.b);
  EXPECT(p.b.copy.items().at(u"k") == u"2");
  p.settle();
}

TEST(there_is_a_limit) {
  Pages p;
  const std::u16string half(kMaxStorage / 4, u'x');
  EXPECT(p.a.copy.set(u"a", half));
  EXPECT(!p.a.copy.set(u"b", half + half));
  EXPECT(p.a.copy.set(u"a", half + u"y"));  // its old value makes room
  EXPECT(!p.a.copy.set(u"b", half));
  p.a.copy.remove(u"a");
  EXPECT(p.a.copy.set(u"b", half));
  p.settle();
}

TEST(missed_changes_are_caught_up_with) {
  Pages p;
  EXPECT(p.b.copy.items().empty());
  p.a.copy.set(u"x", u"1");
  p.a.copy.set(u"y", u"2");
  while (!p.asked.empty()) p.handle();
  p.b.inbox.clear();
  p.b.copy.reload();
  EXPECT_EQ(p.b.copy.items().size(), size_t{2});
  p.a.copy.remove(u"x");
  p.settle();
}

TEST(odd_bytes_are_refused) {
  Pages p;
  StorageChanged m;
  m.key.push_back(Bytes::of("abc"));
  EXPECT(!p.a.copy.onChanged(m));
}
