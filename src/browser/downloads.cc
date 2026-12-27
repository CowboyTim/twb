#include "browser/downloads.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "base/log.h"
#include "browser/browser.h"
#include "browser/session.h"
#include "files/names.h"
#include "url/url.h"

namespace twb::browser {

using namespace ipc;

namespace {
constexpr size_t kMaxItems = 500;
}

std::string sizeText(uint64_t bytes) {
  constexpr const char* kUnits[] = {"bytes", "kB", "MB", "GB", "TB"};
  auto n = static_cast<double>(bytes);
  size_t unit = 0;
  while (n >= 999.5 && unit + 1 < std::size(kUnits)) n /= 1000, ++unit;
  char text[40];
  std::snprintf(text, sizeof text, unit > 0 && n < 9.95 ? "%.1f %s" : "%.0f %s", n, kUnits[unit]);
  return text;
}

Download* Downloads::find(DownloadId id) {
  const auto it = std::find_if(items_.begin(), items_.end(), [&](const Download& d) { return d.id == id; });
  return it == items_.end() ? nullptr : &*it;
}

Download& Downloads::add(const std::shared_ptr<Session>& session, bool isIncognito, const std::string& name, const std::string& url) {
  if (items_.size() >= kMaxItems) {
    const auto old = std::find_if(items_.begin(), items_.end(), [](const Download& d) { return d.state != Download::State::Running; });
    if (old != items_.end()) items_.erase(old);
  }
  Download d;
  d.id = browser_.newId();
  d.name = name;
  if (const auto from = url::Url::parse(url); from && from->isHttp()) d.from = from->host();
  d.isIncognito = isIncognito;
  d.owner = session;
  items_.push_back(std::move(d));
  return items_.back();
}

void Downloads::create(Download& d) {
  if (!files_.send(CreateDownload{d.id, d.name})) end(d, Download::State::Failed, "TWB cannot save anything until it is started again");
  changed();
}

void Downloads::save(std::shared_ptr<Session> session, bool isIncognito, NavigationReady ready, const std::string& name) {
  Download& d = add(session, isIncognito, files::downloadName(ready.fileName.empty() ? name : ready.fileName, ready.url, ready.mimeType), ready.url);
  d.length = ready.length;
  d.navigation = ready.navigation;
  d.session = std::move(session);
  create(d);
}

void Downloads::load(std::shared_ptr<Session> session, bool isIncognito, Navigate request, const std::string& name) {
  Network& network = session->network;
  const std::string url = request.url;
  network.navigate(std::move(request), {[this, session, isIncognito, name](NavigationReady m) {
                                          if (m.status < 400) return save(session, isIncognito, std::move(m), name);
                                          session->network.cancel(m.navigation);
                                          end(add(session, isIncognito, files::downloadName(name, m.url, ""), m.url), Download::State::Failed,
                                              "the server answers " + std::to_string(m.status));
                                        },
                                        [this, session, isIncognito, name, url](const NavigationFailed& m) {
                                          end(add(session, isIncognito, files::downloadName(name, url, ""), url), Download::State::Failed, m.error);
                                        }});
}

void Downloads::saveBytes(std::shared_ptr<Session> session, bool isIncognito, const std::string& name, const std::string& type,
                          std::vector<SharedBlob> bytes) {
  Download& d = add(session, isIncognito, files::downloadName(name, "", type), "");
  for (const SharedBlob& b : bytes) d.received += b.size;
  d.length = static_cast<int64_t>(d.received);
  d.bytes = std::move(bytes);
  create(d);
}

void Downloads::on(DownloadCreated m) {
  Download* const d = find(m.download);
  if (!d || d->state != Download::State::Running) return void(files_.send(DiscardDownload{m.download}));
  d->name = std::move(m.name);
  browser_.onEvent("download " + d->name);
  if (d->navigation) {
    const DownloadId id = d->id;
    d->session->network.save(d->navigation, std::move(m.file),
                             {[this, id](uint64_t received) {
                                Download* const running = find(id);
                                if (!running) return;
                                running->received = received;
                                changed();
                              },
                              [this, id](uint64_t received, const std::string& error) {
                                Download* const running = find(id);
                                if (!running) return;
                                running->received = received;
                                running->navigation = 0;
                                if (error.empty()) return void(files_.send(FinishDownload{id}));
                                files_.send(DiscardDownload{id});
                                end(*running, Download::State::Failed, error);
                              }});
  } else {
    for (SharedBlob& b : std::exchange(d->bytes, {})) files_.send(WriteDownload{d->id, std::move(b)});
    files_.send(FinishDownload{d->id});
  }
  changed();
}

void Downloads::on(const DownloadFinished& m) {
  Download* const d = find(m.download);
  if (!d || d->state != Download::State::Running) return;
  d->name = m.name;
  end(*d, Download::State::Done);
}

void Downloads::on(const DownloadFailed& m) {
  if (Download* const d = find(m.download); d && d->state == Download::State::Running) end(*d, Download::State::Failed, m.error);
}

void Downloads::onFilesGone() {
  for (Download& d : items_) {
    if (d.state == Download::State::Running) end(d, Download::State::Failed, "the files process has crashed");
  }
}

void Downloads::end(Download& d, Download::State state, const std::string& error) {
  d.state = state;
  d.error = error;
  if (d.navigation) d.session->network.cancel(std::exchange(d.navigation, 0));
  d.bytes.clear();
  // It may be the last one that needs it, and this may be called from there.
  if (d.session) browser_.loop().post([keep = std::exchange(d.session, nullptr)] {});
  const char* const what = state == Download::State::Done ? "downloaded " : state == Download::State::Failed ? "download-failed " : "download-cancelled ";
  browser_.onEvent(what + d.name + (error.empty() ? "" : ": " + error));
  changed();
}

void Downloads::cancel(DownloadId id) {
  Download* const d = find(id);
  if (!d || d->state != Download::State::Running) return;
  files_.send(DiscardDownload{id});
  end(*d, Download::State::Cancelled);
}

void Downloads::remove(DownloadId id) {
  cancel(id);
  std::erase_if(items_, [&](const Download& d) { return d.id == id; });
  changed();
}

void Downloads::open(DownloadId id, bool isFolder) {
  if (const Download* const d = find(id); d && d->state == Download::State::Done) files_.send(OpenDownload{id, isFolder});
}

void Downloads::onIncognitoEnded() {
  std::erase_if(items_, [](const Download& d) { return d.isIncognito && d.state != Download::State::Running; });
}

void Downloads::changed() { browser_.onDownloadsChanged(); }

}  // namespace twb::browser
