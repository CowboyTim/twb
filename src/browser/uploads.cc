#include "browser/uploads.h"

#include <algorithm>
#include <utility>

#include "browser/browser.h"
#include "browser/tab.h"
#include "browser/window.h"

namespace twb::browser {

using namespace ipc;

Uploads::Choice* Uploads::find(ChoiceId id) {
  const auto it = std::find_if(choices_.begin(), choices_.end(), [&](const Choice& c) { return c.id == id; });
  return it == choices_.end() ? nullptr : &*it;
}

void Uploads::ask(const std::shared_ptr<Tab>& tab, uint32_t page, AskForFiles m) {
  // It knows this, too, so that this is only for those that do not care.
  const bool isBusy = std::any_of(choices_.begin(), choices_.end(), [&](const Choice& c) { return c.page == page; });
  const ChoiceId id = browser_.newId();
  if (isBusy || !files_.send(ChooseFiles{id, m.isMultiple, m.accept})) return tab->filesGiven(page, m.request, true);
  choices_.push_back({.id = id, .tab = tab, .page = page, .asked = std::move(m), .typed = {}});
}

void Uploads::end(ChoiceId id, bool isCancelled) {
  const auto it = std::find_if(choices_.begin(), choices_.end(), [&](const Choice& c) { return c.id == id; });
  if (it == choices_.end()) return;
  const Choice c = std::move(*it);
  choices_.erase(it);
  const auto tab = c.tab.lock();
  if (!tab) return;
  if (c.isOwn) tab->window().closeChooser(id);
  tab->filesGiven(c.page, c.asked.request, isCancelled);
}

void Uploads::list(ChoiceId id, const std::string& path) {
  if (!files_.send(ListDirectory{id, path})) end(id, true);
}

void Uploads::openTyped(ChoiceId id, const std::string& path) {
  if (Choice* const c = find(id)) c->typed = path;
  list(id, path);
}

void Uploads::open(ChoiceId id, std::vector<std::string> paths) {
  if (!files_.send(OpenFiles{id, std::move(paths)})) end(id, true);
}

void Uploads::cancel(ChoiceId id) { end(id, true); }

void Uploads::on(FileChosen m) {
  Choice* const c = find(m.choice);
  const auto tab = c ? c->tab.lock() : nullptr;
  if (!tab || (c->hasFiles && !c->asked.isMultiple)) return;
  c->hasFiles = true;
  tab->giveFile(c->page, {c->asked.request, std::move(m.name), std::move(m.type), std::move(m.file), m.modified});
}

void Uploads::on(const ChoiceEnded& m) {
  Choice* const c = find(m.choice);
  if (!c) return;
  if (m.result == ChoiceResult::Cancelled) return end(m.choice, true);
  if (m.result == ChoiceResult::Done) {
    if (!c->isOwn || c->hasFiles) return end(m.choice, !c->hasFiles);
    if (const auto tab = c->tab.lock()) tab->window().onChooserProblem(m.choice, "This cannot be opened");
    return;
  }
  // The desktop has none.
  const auto tab = c->tab.lock();
  if (!tab || !tab->hasPage(c->page) || tab->window().activeTab() != tab.get()) return end(m.choice, true);
  c->isOwn = true;
  tab->window().openChooser(m.choice, c->page, c->asked.isMultiple, c->asked.accept);
  list(m.choice, "");
}

void Uploads::on(DirectoryListed m) {
  Choice* const c = find(m.choice);
  const auto tab = c ? c->tab.lock() : nullptr;
  if (!tab || !c->isOwn) return;
  const std::string typed = std::exchange(c->typed, "");
  if (!m.error.empty() && !typed.empty()) return open(c->id, {typed});
  tab->window().onListed(std::move(m));
}

void Uploads::onFilesGone() {
  while (!choices_.empty()) end(choices_.back().id, true);
}

}  // namespace twb::browser
