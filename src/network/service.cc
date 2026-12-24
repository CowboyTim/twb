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

  bool isReady() const { return ready_; }
  std::unique_ptr<Loader> takeLoader() { return std::move(loader_); }

 private:
  void onResponse(const Response& r) override {
    ready_ = true;
    service_.browser_.send(ipc::NavigationReady{id_, r.url, r.status, r.mimeType});
  }
  void onBody(std::span<const uint8_t>) override { TWB_CHECK(false) << "not released"; }
  void onEnd(const std::string& error, const std::string& detail) override {
    service_.browser_.send(ipc::NavigationFailed{id_, loader_->url().href(), error, detail});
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

Service::~Service() = default;

void Service::on(ipc::AddClient m) {
  const ipc::ClientId id = m.client;
  clients_.insert_or_assign(
      id, std::make_unique<Client>(session_, std::move(m.channel), [this, id](bool misbehaved) {
        if (misbehaved) browser_.send(ipc::ClientMisbehaved{id});
        clients_.erase(id);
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
  if (!m.post.empty()) {
    const auto body = m.post[0].map(ipc::kMaxRequestBody);
    if (!body) {
      return browser_.send(ipc::NavigationFailed{m.navigation, std::move(m.url), "the form is too large", ""});
    }
    request.method = "POST";
    request.body.assign(body->bytes().begin(), body->bytes().end());
    if (!m.contentType.empty()) request.headers.push_back({"Content-Type", std::move(m.contentType)});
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

void Service::on(ipc::CancelNavigation m) { navigations_.erase(m.navigation); }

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
