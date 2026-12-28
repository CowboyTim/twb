#include "browser/network.h"

#include <utility>

#include "base/log.h"
#include "browser/browser.h"

namespace twb::browser {

using namespace ipc;

Network::Network(Browser& browser, std::string dataDirectory, std::string cacheDirectory, std::function<void()> onProcessGone)
    : browser_(browser),
      dataDirectory_(std::move(dataDirectory)),
      cacheDirectory_(std::move(cacheDirectory)),
      onProcessGone_(std::move(onProcessGone)) {}

void Network::start() {
  auto [ours, theirs] = createSocketPair();
  std::vector<std::string> args;
  if (!dataDirectory_.empty()) args.insert(args.end(), {"--data-dir", dataDirectory_});
  if (!cacheDirectory_.empty()) args.insert(args.end(), {"--cache-dir", cacheDirectory_});
  process_ = browser_.launch("twb-network", Browser::Isolation::Network, std::move(args), std::move(theirs),
                             [this](const std::string& how) {
                               TWB_LOG(Error) << "the network process ended with " << how;
                               channel_ = nullptr;
                               process_ = nullptr;
                               for (auto& [id, handler] : std::exchange(navigations_, {})) {
                                 handler.onFailed({id, "", "the network process has crashed", how});
                               }
                               for (auto& [id, handler] : std::exchange(saves_, {})) handler.onEnd(0, "the network process has crashed");
                               // Its cookies and clients are gone, so the workers that depend on it are too.
                               onProcessGone_();
                             });
  if (!process_) return browser_.quit(1);
  channel_ = std::make_unique<Channel<NetworkToBrowser, BrowserToNetwork>>(
      browser_.loop(), std::move(ours),
      [this](NetworkToBrowser m) {
        std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
      },
      // Its exit handler deals with the consequences.
      [](std::string_view reason) { TWB_LOG(Info) << "network channel: " << reason; });
  applySettings();
}

void Network::send(BrowserToNetwork m) {
  if (!channel_) start();
  if (channel_) channel_->send(std::move(m));
}

NavigationId Network::navigate(Navigate request, Handler handler) {
  const NavigationId id = request.navigation = browser_.newId();
  navigations_.emplace(id, std::move(handler));
  send(std::move(request));
  return id;
}

void Network::cancel(NavigationId id) {
  navigations_.erase(id);
  saves_.erase(id);
  if (channel_) channel_->send(CancelNavigation{id});
}

void Network::save(NavigationId id, UniqueFd file, SaveHandler handler) {
  saves_.insert_or_assign(id, std::move(handler));
  send(SaveNavigation{id, std::move(file)});
}

void Network::deliver(NavigationId id, ClientId client) { send(Deliver{id, client}); }
void Network::addClient(ClientId client, UniqueFd channel) { send(AddClient{client, std::move(channel)}); }
void Network::hostPage(ClientId client, std::string url, bool isOpaque) { send(HostPage{client, std::move(url), isOpaque}); }

void Network::applySettings() {
  if (channel_) channel_->send(SetCookiePolicy{browser_.profile().settings().allowsThirdPartyCookies()});
}

void Network::clear(bool cookies, bool cache) { send(ClearData{cookies, cache}); }

void Network::on(NavigationReady m) {
  if (auto n = navigations_.extract(m.navigation)) n.mapped().onReady(std::move(m));
}
void Network::on(NavigationFailed m) {
  if (auto n = navigations_.extract(m.navigation)) n.mapped().onFailed(std::move(m));
}
void Network::on(DownloadFound m) {
  if (!browser_.onDownloadFound(m.client, m.ready)) cancel(m.ready.navigation);
}
void Network::on(SaveProgress m) {
  if (const auto s = saves_.find(m.navigation); s != saves_.end()) s->second.onProgress(m.received);
}
void Network::on(SaveEnded m) {
  if (auto s = saves_.extract(m.navigation)) s.mapped().onEnd(m.received, m.error);
}
void Network::on(ClientMisbehaved m) { browser_.onPageMisbehaved(m.client, "invalid request to the network process"); }

}  // namespace twb::browser
