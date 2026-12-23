#include "browser/bookmarks.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "base/log.h"
#include "storage/file.h"

namespace twb::browser {
namespace {

using storage::Json;

constexpr int kVersion = 1;
constexpr int kMaxDepth = 20;

Json::Array toJson(const std::vector<Bookmark>& items) {
  Json::Array out;
  for (const Bookmark& b : items) {
    Json::Object o{{"title", b.title}};
    if (b.isFolder()) {
      o.emplace_back("items", toJson(b.children));
    } else {
      o.emplace_back("url", b.url);
    }
    out.push_back(std::move(o));
  }
  return out;
}

const Bookmark* search(const std::vector<Bookmark>& in, const auto& matches) {
  for (const Bookmark& b : in) {
    if (matches(b)) return &b;
    if (const Bookmark* found = search(b.children, matches)) return found;
  }
  return nullptr;
}

int depthOf(const Bookmark& b) {
  int depth = 0;
  for (const Bookmark& c : b.children) depth = std::max(depth, depthOf(c) + 1);
  return depth;
}

}  // namespace

Bookmarks::Bookmarks(std::string path) : path_(std::move(path)) {
  if (path_.empty()) return;
  const auto text = storage::readFile(path_);
  if (!text) return;
  const auto json = Json::parse(*text);
  const Json* version = json ? json->find("version") : nullptr;
  const Json* items = json ? json->find("items") : nullptr;
  if (version && version->asNumber() && *version->asNumber() == kVersion && items && items->asArray() &&
      load(*items->asArray(), root_, 0)) {
    return;
  }
  // The next change would overwrite it.
  TWB_LOG(Error) << path_ << " cannot be read; keeping it as .unknown";
  ::rename(path_.c_str(), (path_ + ".unknown").c_str());
  root_.children.clear();
}

bool Bookmarks::load(const Json::Array& items, Bookmark& into, int depth) {
  if (depth > kMaxDepth) return false;
  for (const Json& i : items) {
    const Json *title = i.find("title"), *url = i.find("url"), *children = i.find("items");
    if (!title || !title->asString()) return false;
    Bookmark b;
    b.id = nextId_++;
    b.title = *title->asString();
    if (url && url->asString() && !url->asString()->empty()) {
      b.url = *url->asString();
    } else if (!children || !children->asArray() || !load(*children->asArray(), b, depth + 1)) {
      return false;
    }
    into.children.push_back(std::move(b));
  }
  return true;
}

void Bookmarks::save() const {
  if (path_.empty()) return;
  storage::replaceFile(path_, Json(Json::Object{{"version", kVersion}, {"items", toJson(root_.children)}}).toString(true));
}

const Bookmark* Bookmarks::find(uint32_t id) const {
  return search(root_.children, [&](const Bookmark& b) { return b.id == id; });
}
const Bookmark* Bookmarks::findUrl(const std::string& url) const {
  return search(root_.children, [&](const Bookmark& b) { return b.url == url && !url.empty(); });
}

Bookmarks::Place Bookmarks::locate(uint32_t id, Bookmark& in) {
  for (size_t i = 0; i < in.children.size(); ++i) {
    if (in.children[i].id == id) return {&in, i};
    if (const Place p = locate(id, in.children[i]); p.parent) return p;
  }
  return {};
}

uint32_t Bookmarks::add(const std::string& title, const std::string& url) {
  root_.children.push_back({nextId_++, title, url, {}});
  save();
  return root_.children.back().id;
}

uint32_t Bookmarks::addFolder(const std::string& title) { return add(title, ""); }

void Bookmarks::remove(uint32_t id) {
  const Place p = locate(id, root_);
  if (!p.parent) return;
  p.parent->children.erase(p.parent->children.begin() + static_cast<std::ptrdiff_t>(p.index));
  save();
}

void Bookmarks::rename(uint32_t id, const std::string& title) {
  const Place p = locate(id, root_);
  if (!p.parent) return;
  p.item().title = title;
  save();
}

void Bookmarks::move(uint32_t id, Move how) {
  const Place p = locate(id, root_);
  if (!p.parent) return;
  auto& list = p.parent->children;
  const auto at = list.begin() + static_cast<std::ptrdiff_t>(p.index);
  const auto take = [&] {
    Bookmark b = std::move(*at);
    list.erase(at);
    return b;
  };
  switch (how) {
    case Move::Up:
      if (p.index == 0) return;
      std::swap(*at, *(at - 1));
      break;
    case Move::Down:
      if (p.index + 1 == list.size()) return;
      std::swap(*at, *(at + 1));
      break;
    case Move::In: {
      if (p.index == 0 || !list[p.index - 1].isFolder()) return;
      Bookmark b = take();
      Bookmark& folder = list[p.index - 1];
      folder.children.push_back(std::move(b));
      // Deeper files would not be read again.
      for (const Bookmark& top : root_.children) {
        if (depthOf(top) >= kMaxDepth) return move(id, Move::Out);
      }
      break;
    }
    case Move::Out: {
      if (p.parent == &root_) return;
      const Place parent = locate(p.parent->id, root_);
      Bookmark b = take();
      auto& outer = parent.parent->children;
      outer.insert(outer.begin() + static_cast<std::ptrdiff_t>(parent.index) + 1, std::move(b));
      break;
    }
  }
  save();
}

}  // namespace twb::browser
