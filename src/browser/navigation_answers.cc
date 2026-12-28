#include "browser/navigation_answers.h"

#include <utility>
#include <vector>

namespace twb::browser {

void NavigationAnswers::start(ipc::NavigationId navigation, uint32_t asker) {
  if (!navigation || byAsker_.count(asker) || byNavigation_.count(navigation)) return;
  byAsker_[asker] = Relay{navigation, 0};
  byNavigation_[navigation] = asker;
}

std::function<void(ServiceFetches::ToAsker)> NavigationAnswers::receiver(uint32_t asker) {
  return [this, asker](ServiceFetches::ToAsker message) { on(asker, std::move(message)); };
}

void NavigationAnswers::on(uint32_t asker, ServiceFetches::ToAsker message) {
  const auto it = byAsker_.find(asker);
  // A message after the body has ended is late.
  if (it == byAsker_.end()) return;
  const ipc::NavigationId navigation = it->second.navigation;
  if (auto* data = std::get_if<ipc::ServiceFetchData>(&message)) {
    host_.answerData(navigation, std::move(data->data));
  } else if (const auto* end = std::get_if<ipc::ServiceFetchEnd>(&message)) {
    // The body is over: its worker is no longer needed, so the asker is let go at once.
    const bool isOk = end->isOk;
    forget(asker);
    host_.answerEnd(navigation, isOk);
    host_.endAsker(asker);
  }
  // An answer is the start's business: it never comes after the response.
}

void NavigationAnswers::delivered(ipc::NavigationId navigation, uint32_t client) {
  const auto it = byNavigation_.find(navigation);
  if (it != byNavigation_.end()) byAsker_[it->second].client = client;
}

void NavigationAnswers::used(ipc::NavigationId navigation) {
  const auto it = byNavigation_.find(navigation);
  if (it != byNavigation_.end()) host_.pieceUsed(it->second);
}

void NavigationAnswers::ended(ipc::NavigationId navigation) {
  const auto it = byNavigation_.find(navigation);
  if (it != byNavigation_.end()) stop(it->second);
}

void NavigationAnswers::clientGone(uint32_t client) {
  std::vector<uint32_t> askers;
  for (const auto& [asker, relay] : byAsker_) {
    if (relay.client == client) askers.push_back(asker);
  }
  for (const uint32_t asker : askers) stop(asker);
}

void NavigationAnswers::networkGone() {
  std::vector<uint32_t> askers;
  for (const auto& [asker, relay] : byAsker_) askers.push_back(asker);
  for (const uint32_t asker : askers) stop(asker);
}

void NavigationAnswers::stop(uint32_t asker) {
  const auto it = byAsker_.find(asker);
  if (it == byAsker_.end()) return;
  forget(asker);
  host_.stopAsker(asker);
}

void NavigationAnswers::forget(uint32_t asker) {
  const auto it = byAsker_.find(asker);
  if (it == byAsker_.end()) return;
  byNavigation_.erase(it->second.navigation);
  byAsker_.erase(it);
}

}  // namespace twb::browser
