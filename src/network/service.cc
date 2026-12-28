#include "network/service.h"

#include <algorithm>
#include <utility>

#include "base/log.h"
#include "network/client.h"

namespace twb::network {

class Service::Navigation final : public Loader::Delegate {
 public:
  Navigation(Service& service, ipc::NavigationId id, LoadRequest request)
      : service_(service),
        id_(id),
        loader_(std::make_unique<Loader>(service.session_, std::move(request), this)) {}

  // Something that a frame has come upon. It has a response already.
  Navigation(Service& service, ipc::NavigationId id, std::unique_ptr<Loader> loader)
      : service_(service), id_(id), loader_(std::move(loader)), ready_(true) {}

  static ipc::NavigationReady messageFor(ipc::NavigationId id, const Response& r) {
    return {.navigation = id, .url = r.url, .status = r.status, .mimeType = r.mimeType, .isDownload = r.isDownload, .fileName = r.fileName, .length = r.length};
  }
  bool isReady() const { return ready_; }
  std::unique_ptr<Loader> takeLoader() { return std::move(loader_); }

 private:
  void onResponse(const Response& r) override {
    ready_ = true;
    service_.browser_.send(messageFor(id_, r));
  }
  void onBody(std::span<const uint8_t>) override { TWB_CHECK(false) << "not released"; }
  void onEnd(const std::string& error, const std::string& detail) override {
    service_.browser_.send(ipc::NavigationFailed{id_, loader_->url().href(), error, detail});
    service_.answers_.erase(id_);
    service_.navigations_.erase(id_);  // destroys this
  }

  Service& service_;
  const ipc::NavigationId id_;
  std::unique_ptr<Loader> loader_;
  bool ready_ = false;
};

Service::Service(Session& session, UniqueFd browser, std::function<void()> onBrowserGone)
    : session_(session),
      browser_(
          session.loop, std::move(browser),
          [this](ipc::BrowserToNetwork m) {
            std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
          },
          [gone = std::move(onBrowserGone)](std::string_view) { gone(); }) {}

// The loaders of the navigations let go of their answers when they are destroyed, after the browser is gone.
Service::~Service() { alive_.reset(); }

void Service::on(ipc::AddClient m) {
  const ipc::ClientId id = m.client;
  // The browser has checked the address already; a page that does not fit is left out, as a client without one.
  auto url = m.page.size() == 1 && m.page[0].size() <= kMaxUrlLength ? url::Url::parse(m.page[0]) : std::nullopt;
  // An opaque host has the address of no site, which is data:.
  const bool fits = url && (m.isOpaque ? url->scheme() == "data" : url->isHttp());
  clients_.insert_or_assign(
      id, std::make_unique<Client>(
              session_, std::move(m.channel), fits ? url : std::nullopt, fits && m.isOpaque,
              [this, id](bool misbehaved) {
                if (misbehaved) browser_.send(ipc::ClientMisbehaved{id});
                clients_.erase(id);
              },
              [this, id](std::unique_ptr<Loader> loader) {
                const ipc::NavigationId found = ++lastFound_;
                browser_.send(ipc::DownloadFound{id, Navigation::messageFor(found, loader->response())});
                navigations_.emplace(found, std::make_unique<Navigation>(*this, found, std::move(loader)));
              }));
}

void Service::on(ipc::Navigate m) {
  auto url = m.url.size() <= kMaxUrlLength ? url::Url::parse(m.url) : std::nullopt;
  if (!url || !url->isHttp() || url->href().size() > kMaxUrlLength) {
    m.url.resize(std::min(m.url.size(), kMaxUrlLength));
    return browser_.send(ipc::NavigationFailed{m.navigation, std::move(m.url), "invalid URL", ""});
  }
  LoadRequest request{.kind = LoadKind::Navigation,
                      .url = std::move(*url),
                      .page = url::Url::parse(m.initiator),
                      .referrerPolicy = m.referrerPolicy,
                      .cacheMode = m.cacheMode};
  if (m.answer.size() > 1) return browser_.send(ipc::NavigationFailed{m.navigation, std::move(m.url), "invalid answer", ""});
  // The form is taken with an answer too: a redirect that is followed sends it again.
  if (!m.post.empty()) {
    auto body = m.post[0].take();
    if (!body) {
      return browser_.send(ipc::NavigationFailed{m.navigation, std::move(m.url), "the form cannot be read", ""});
    }
    request.method = "POST";
    request.body = std::move(*body);
    if (!m.contentType.empty()) request.headers.push_back({"Content-Type", std::move(m.contentType)});
  }
  if (!m.answer.empty()) {
    // An answer replaces the request: the page is the answer, and nothing is posted unless it is redirected.
    request.answerHead = readAnswer(m.answer[0]);
    if (!request.answerHead) return browser_.send(ipc::NavigationFailed{m.navigation, std::move(m.url), "invalid answer", ""});
    const ipc::NavigationId id = m.navigation;
    request.answer = std::make_shared<AnswerFeed>([alive = std::weak_ptr<int>(alive_), this, id] {
      if (!alive.expired()) browser_.send(ipc::NavigationAnswerUsed{id});
    });
    answers_.insert_or_assign(id, request.answer);
  }
  navigations_.insert_or_assign(m.navigation, std::make_unique<Navigation>(*this, m.navigation, std::move(request)));
}

void Service::on(ipc::Deliver m) {
  auto navigation = navigations_.extract(m.navigation);
  const auto client = clients_.find(m.client);
  // The renderer may have died in the meantime. The browser hears of that from
  // the renderer's process.
  if (navigation.empty() || client == clients_.end()) return;
  if (!navigation.mapped()->isReady() || client->second->hasPage()) {
    TWB_LOG(Error) << "the browser delivered navigation " << m.navigation << " to client "
                   << m.client << " out of turn";
    return;
  }
  client->second->deliver(navigation.mapped()->takeLoader());
}

void Service::on(ipc::SaveNavigation m) {
  auto navigation = navigations_.extract(m.navigation);
  if (navigation.empty() || !navigation.mapped()->isReady()) return void(browser_.send(ipc::SaveEnded{m.navigation, 0, "the connection is gone"}));
  const ipc::NavigationId id = m.navigation;
  auto download = std::make_unique<Download>(
      session_, navigation.mapped()->takeLoader(), std::move(m.file),
      Download::Handler{[this, id](uint64_t received) { browser_.send(ipc::SaveProgress{id, received}); },
                        [this, id](uint64_t received, const std::string& error) {
                          browser_.send(ipc::SaveEnded{id, received, error});
                          downloads_.erase(id);
                        }});
  downloads_.emplace(id, std::move(download)).first->second->start();
}

void Service::on(ipc::CancelNavigation m) {
  answers_.erase(m.navigation);
  navigations_.erase(m.navigation);
  downloads_.erase(m.navigation);
}

void Service::on(ipc::NavigationAnswerData m) {
  const auto it = answers_.find(m.navigation);
  // Nothing waits for it if the navigation was cancelled.
  if (it == answers_.end()) return;
  const std::shared_ptr<AnswerFeed> feed = it->second;
  auto data = m.data.take(ipc::kMaxServiceFetchPiece);
  if (!data || feed->isEnded() || feed->pending() >= ipc::kServiceFetchWindow) {
    return abortAnswer(m.navigation, "the answer is wrong");
  }
  const auto* bytes = reinterpret_cast<const uint8_t*>(data->data());
  feed->push(std::vector<uint8_t>(bytes, bytes + data->size()));
}

void Service::on(ipc::NavigationAnswerEnd m) {
  const auto it = answers_.find(m.navigation);
  if (it == answers_.end()) return;
  const std::shared_ptr<AnswerFeed> feed = it->second;
  answers_.erase(it);  // no more pieces come after the end
  feed->end(m.isOk);
}

void Service::abortAnswer(ipc::NavigationId id, const std::string& why) {
  const auto it = answers_.find(id);
  if (it == answers_.end()) return;
  const std::shared_ptr<AnswerFeed> feed = it->second;
  answers_.erase(it);
  // Before the page is delivered, the navigation fails; afterwards, the page's response ends with an error.
  if (navigations_.contains(id)) {
    browser_.send(ipc::NavigationFailed{id, "", why, ""});
    navigations_.erase(id);  // destroys the loader, which lets go of the feed
  }
  feed->end(false);
}

void Service::on(ipc::SetCookiePolicy m) { session_.cookies.setThirdPartyAllowed(m.allowThirdParty); }
void Service::on(ipc::ClearData m) {
  if (m.cookies) {
    session_.cookies.clear();
    // Sites could recognise someone by these, too.
    session_.hsts.clear();
    session_.permissions.clear();
  }
  if (m.cache) session_.cache.clear();
  browser_.send(ipc::DataCleared{});
}

}  // namespace twb::network
