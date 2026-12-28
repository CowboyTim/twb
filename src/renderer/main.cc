// twb-renderer: turns one page into frames.

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <set>
#include <string_view>

#include "base/event_loop.h"
#include "base/log.h"
#include "bindings/messages.h"
#include "bindings/worker.h"
#include "ipc/messages.h"
#include "ipc/serialize.h"
#include "js/heap.h"
#include "renderer/data_url.h"
#include "renderer/fetch_router.h"
#include "renderer/page.h"
#include "renderer/remote_ports.h"
#include "renderer/storage_copy.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

namespace {

using namespace twb;
using namespace twb::ipc;

class RendererProcess final : public renderer::PageHost {
 public:
  RendererProcess()
      : browser_(
            loop_, UniqueFd(sandbox::kChannelFd),
            [this](BrowserToRenderer m) {
              std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
            },
            [](std::string_view) { ::_exit(0); }) {
    browser_.waitWhenFull();  // a script can say a lot at once
  }

  void run() { loop_.run(); }

 private:
  // ---- From the browser ----

  void on(Start m) {
    if (page_) return;
    connectGpu(std::move(m.gpu));
    connectChannels(std::move(m.network), std::move(m.decoder));
    viewport_ = m.viewport;
    page_ = std::make_unique<renderer::Page>(*this, viewport_,
                                             renderer::PageOptions{.javascript = m.javascript,
                                                                   .historyLength = m.historyLength,
                                                                   .historyState = m.state.take(kMaxHistoryState).value_or(""),
                                                                   .referrer = std::move(m.referrer)});
    page_->scrollLater(m.scrollX, m.scrollY);
  }
  // A worker host: an empty page that is never shown, at the address of the script, whose worker runs
  // on a thread. It has no GPU, as nothing of it is painted.
  void on(StartWorker m) {
    if (page_) return;
    // The browser has checked these; a message that cannot be read is from a browser that is misbehaving.
    const auto address = m.url.take(ipc::kMaxWorkerSource);
    const auto encodedPolicies = m.policies.take(ipc::kMaxWorkerPolicyBytes);
    const auto policies = encodedPolicies ? ipc::decode<std::vector<PolicyText>>({reinterpret_cast<const uint8_t*>(encodedPolicies->data()), encodedPolicies->size()}) : std::nullopt;
    if (!address || !policies || m.mimeType.size() > ipc::kMaxWorkerMimeType) {
      browser_.send(WorkerGone{.hasFailed = true});
      return;
    }
    connectChannels(std::move(m.network), std::move(m.decoder));
    viewport_ = Viewport{400, 300, 1};
    page_ = std::make_unique<renderer::Page>(*this, viewport_, renderer::PageOptions{.javascript = true});
    page_->setVisible(false);
    page_->startAsHost(m.pageUrl);
    bindings::SharedRequest request{.url = *address,
                                    .name = m.name,
                                    .isModule = m.isModule,
                                    .credentials = static_cast<bindings::FetchRequest::Credentials>(m.credentials),
                                    .referrerPolicy = m.referrerPolicy};
    for (const PolicyText& p : *policies) request.policies.emplace_back(p.text, p.isReportOnly);
    const auto script = url::Url::parse(*address);
    if (script && script->scheme() == "data") {
      // A data: address holds its script itself, and is decoded here. A malformed one has no source: it fails.
      if (const auto data = renderer::parseDataUrl(*script)) {
        request.source = std::string(data->bytes.begin(), data->bytes.end());
        request.mimeType = data->mimeType;
      }
    } else if (script && script->scheme() == "blob") {
      // The bytes that the page had; none if they are too many, which fails the worker.
      request.source = m.source.take(ipc::kMaxWorkerSource);
      request.mimeType = m.mimeType;
    }
    // Errors that the script does not take care of are only for the console.
    page_->runSharedWorker(request, bindings::WorkerHandler{.onFailed = [this] { browser_.send(WorkerGone{.hasFailed = true}); },
                                                            .onError = [this](const bindings::ScriptError& e) { console("error", e.message); },
                                                            .onEnd = [this] { browser_.send(WorkerGone{.hasFailed = false}); }});
  }
  // The channels to the network and decoder processes, which are the same for pages and worker hosts.
  void connectChannels(UniqueFd network, UniqueFd decoder) {
    network_ = std::make_unique<Channel<NetworkToRenderer, RendererToNetwork>>(
        loop_, std::move(network),
        [this](NetworkToRenderer message) {
          std::visit([this](auto&& r) { onResponse(std::move(r)); }, std::move(message));
        },
        [this](std::string_view reason) {
          TWB_LOG(Info) << "network channel: " << reason;
          fetches_.networkGone();
          for (const SocketId id : std::exchange(openSockets_, {})) page_->onSocket(SocketClosed{id, 1006, "", false, "network process gone"});
        });
    network_->waitWhenFull();
    decoder_ = std::make_unique<Channel<DecoderToRenderer, RendererToDecoder>>(
        loop_, std::move(decoder),
        [this](DecoderToRenderer message) {
          page_->onImageDecoded(std::get<ImageDecoded>(std::move(message)));
        },
        [this](std::string_view reason) {
          TWB_LOG(Warning) << "decoder channel: " << reason;
          page_->onDecoderGone();
        });
    decoder_->waitWhenFull();
  }
  void on(ReplaceGpu m) {
    if (!page_) return;
    connectGpu(std::move(m.gpu));
    page_->surfaceLost();
    scheduleFrame();
  }
  void on(ReturnTo m) {
    if (page_) page_->returnTo(m.url, m.scrollX, m.scrollY, m.state.take(kMaxHistoryState).value_or(""));
  }
  void connectGpu(UniqueFd fd) {
    frameInFlight_ = wantsFrame_ = false;
    gpu_ = std::make_unique<Channel<GpuToRenderer, RendererToGpu>>(
        loop_, std::move(fd), [this](GpuToRenderer) { onFrameDone(); },
        // The browser sends a new one, or ends this process.
        [](std::string_view reason) { TWB_LOG(Info) << "GPU channel: " << reason; });
    gpu_->waitWhenFull();
  }
  void on(Resize m) {
    viewport_ = m.viewport;
    if (page_) page_->resize(viewport_);
  }
  void on(FontFound m) {
    if (page_) {
      page_->onFont(m.request, m.file, {.faceIndex = m.faceIndex,
                                        .syntheticBold = m.syntheticBold,
                                        .syntheticItalic = m.syntheticItalic});
    }
  }
  void on(FontMissing m) {
    if (page_) page_->onFont(m.request, UniqueFd(), {});
  }
  void on(PointerEvent m) {
    if (page_) page_->onPointer(m);
  }
  void on(WheelEvent m) {
    if (page_) page_->onWheel(m);
  }
  void on(KeyPressed m) {
    if (page_) page_->onKey(m);
  }
  void on(TextInput m) {
    if (page_) page_->onText(m.text);
  }
  void on(PasteText m) {
    if (page_) page_->onPaste(m.text);
  }
  void on(HistoryChanged m) {
    if (page_) page_->onHistoryChanged(m.length);
  }
  // The browser asks whether the page may be left; the answer comes at once, unless the user is asked.
  void on(AskToLeave m) {
    const bool isAllowed = !page_ || page_->askToLeave();
    browser_.send(MayLeave{m.request, isAllowed});
  }
  void on(Unload) {
    if (page_) page_->unload();
    sendQueued();
    browser_.send(Unloaded{});
  }
  // A page has connected to the shared worker of this host, with a port that is new to it.
  void on(WorkerConnected m) {
    if (!page_ || m.port < kFirstGivenPort) return;
    auto [stand, end] = bindings::makeChannel();
    remotePorts_.bridge(stand, m.port);
    page_->acceptConnection(std::move(end));
  }
  void on(WorkerFailed m) { remotePorts_.onWorkerFailed(m); }
  void on(PortMessage m) { remotePorts_.onPortMessage(m); }
  // The fetches that a page asks of the browser, which asks the worker in charge.
  void on(ServiceFetchAnswer m) { fetches_.onBrowser(std::move(m)); }
  void on(ServiceFetchData m) { fetches_.onBrowser(std::move(m)); }
  void on(ServiceFetchEnd m) { fetches_.onBrowser(std::move(m)); }
  // The fetches that a worker of this process answers, from the browser.
  // A process without a worker has none to ask: the event is over, as failed.
  void on(ServiceWorkerFetch m) {
    if (page_) return page_->serviceFetch(std::move(m));
    toBrowser(ServiceFetchAnswer{.number = m.event, .result = ServiceFetchResult::Error, .head = {}});
    toBrowser(ServiceWorkerEventDone{.event = m.event, .isOk = false});
  }
  void on(StopServiceFetch m) {
    if (page_) page_->stopServiceFetch(m.event);
  }
  void on(ServicePieceUsed m) {
    if (page_) page_->servicePieceUsed(m.event);
  }
  void on(CacheFound m) { cacheRouter_.onFound(std::move(m)); }
  void on(CacheAnswer m) { cacheRouter_.onAnswer(std::move(m)); }
  // ---- Service workers: the page of a document, or the host of a service worker ----

  void on(ClientAdded m) {
    if (page_) page_->clientAdded(m);
  }
  void on(ControllerChanged m) {
    if (page_) page_->controllerChanged(m);
  }
  void on(MessageFromServiceWorker m) {
    if (page_) page_->messageFromServiceWorker(std::move(m));
  }
  void on(RegistrationChanged m) {
    if (page_) page_->registrationChanged(m);
  }
  void on(ServiceWorkerAnswer m) {
    if (page_) page_->serviceAnswered(m);
  }
  void on(ClientsFound m) {
    if (page_) page_->clientsFound(m);
  }
  void on(StoredImport m) {
    if (page_) page_->storedImport(m);
  }
  void on(ServiceWorkerEvent m) {
    if (page_) page_->serviceWorkerEvent(m);
  }
  // A service worker host: like a worker host, an empty page at the address of the script, which runs the worker.
  void on(StartServiceWorker m) {
    if (page_) return;
    // The browser has checked the address; one too long is from a browser that is misbehaving, and the worker fails.
    if (m.url.size() > ipc::kMaxServiceWorkerUrl) {
      browser_.send(WorkerGone{.hasFailed = true});
      return;
    }
    connectChannels(std::move(m.network), std::move(m.decoder));
    viewport_ = Viewport{400, 300, 1};
    page_ = std::make_unique<renderer::Page>(*this, viewport_, renderer::PageOptions{.javascript = true});
    page_->setVisible(false);
    page_->startAsHost(m.url);
    page_->runServiceWorker(m, bindings::WorkerHandler{.onFailed = [this] { browser_.send(WorkerGone{.hasFailed = true}); },
                                                       .onError = [this](const bindings::ScriptError& e) { console("error", e.message); },
                                                       .onEnd = [this] { browser_.send(WorkerGone{.hasFailed = false}); }});
  }
  void on(PortClosed m) { remotePorts_.onPortClosed(m); }
  void on(UserAnswered) {}  // only as answers, see askUser()
  void on(ClipboardAnswer m) {
    if (page_) page_->onClipboardAnswer(m);
  }
  void on(VisibilityChanged m) {
    if (page_) page_->setVisible(m.isVisible);
  }
  void on(StorageContents) {}  // only as answers
  void on(StorageSynced) {}
  void on(Broadcast m) {
    const auto name = m.name.take(kMaxBroadcast), message = m.message.take(kMaxBroadcast);
    if (page_ && name && message) page_->onBroadcast(*name, *message);
  }
  void on(GiveFile m) {
    if (page_) page_->onFile(std::move(m));
  }
  void on(FilesGiven m) {
    if (page_) page_->onFilesGiven(m);
  }
  void on(StorageMissed) { localStorage_.reload(); }
  void on(StorageChanged m) {
    const auto change = (m.isSession ? sessionStorage_ : localStorage_).onChanged(m);
    if (page_ && change && !m.isOwn && !m.isSession) {
      page_->onStorageChanged(change->key, change->oldValue, change->value, m.url);
    }
  }

  // ---- From the network process ----

  void onResponse(ResponseStart m) { fetches_.onNetwork(std::move(m)); }
  void onResponse(FetchProgress m) { fetches_.onNetwork(m); }
  void onResponse(ResponseData m) { fetches_.onNetwork(std::move(m)); }
  void onResponse(AnswerUsed m) { fetches_.onNetwork(m); }
  void onResponse(Cookies) {}  // only as an answer
  void onResponse(SocketOpened m) { page_->onSocket(m); }
  void onResponse(SocketData m) {
    page_->onSocket(m);
    network_->send(SocketDataUsed{m.socket, static_cast<uint32_t>(m.bytes.size())});
  }
  void onResponse(SocketSent m) { page_->onSocket(m); }
  void onResponse(SocketClosed m) {
    openSockets_.erase(m.socket);
    page_->onSocket(m);
  }
  void onResponse(ResponseEnd m) { fetches_.onNetwork(std::move(m)); }

  // ---- For the page ----

  // The page of the process gets what the router has for it; the page may be gone by then.
  void deliverFetch(NetworkToRenderer m) {
    if (!page_) return;
    std::visit(
        [this](auto&& message) {
          using T = std::decay_t<decltype(message)>;
          if constexpr (std::is_same_v<T, ResponseStart>) page_->onResponseStart(message);
          if constexpr (std::is_same_v<T, ResponseData>) page_->onResponseData(message);
          if constexpr (std::is_same_v<T, ResponseEnd>) page_->onResponseEnd(message);
          if constexpr (std::is_same_v<T, FetchProgress>) page_->onFetchProgress(message);
        },
        m);
  }

  FetchId fetch(StartFetch request) override { return fetches_.fetch(std::move(request)); }
  void cancelFetch(FetchId id) override { fetches_.cancel(id); }
  FetchId fetchFor(DocumentId client, std::function<ServiceFetchHead(const StartFetch&)> head, StartFetch request) override {
    return fetches_.fetchFor(client, std::move(head), std::move(request));
  }
  void setControlled(DocumentId client, Controlled how) override { fetches_.setControlled(client, how); }
  SocketId openSocket(OpenSocket request) override {
    const SocketId id = request.socket = nextSocket_++;
    openSockets_.insert(id);
    size_t size = request.url.size();
    for (const std::string& p : request.protocols) size += p.size() + 8;
    if (size < kMaxMessageSize / 2) {
      network_->send(std::move(request));
    } else {
      loop_.post([this, id] {
        if (openSockets_.erase(id)) page_->onSocket(SocketClosed{id, 1006, "", false, "the request is too long"});
      });
    }
    return id;
  }
  void sendToSocket(SocketId id, bool isText, std::string message) override {
    if (openSockets_.contains(id)) network_->send(SendToSocket{id, isText, Bytes::of(std::move(message))});
  }
  void closeSocket(SocketId id, uint16_t code, const std::string& reason) override {
    if (openSockets_.contains(id)) network_->send(CloseSocket{id, code, reason});
  }
  void addPolicy(const std::string& text, DocumentId document) override {
    if (text.size() < kMaxMessageSize / 2) network_->send(AddPolicy{text, document});
  }
  void addDocument(const AddDocument& m) override { fetches_.addDocument(m); }
  void removeDocument(DocumentId document) override { fetches_.removeDocument(document); }
  void decodeImage(uint32_t request, std::span<const uint8_t> file) override {
    decoder_->send(DecodeImage{request, SharedBlob::create(file)});
  }
  void nextFrame(uint32_t request) override { decoder_->send(NextFrame{request}); }
  void closeImage(uint32_t request) override { decoder_->send(CloseImage{request}); }
  void requestFont(RequestFont request) override { browser_.send(std::move(request)); }
  bool waitForFont() override {
    auto m = browser_.waitForAny<FontFound, FontMissing>();
    if (!m) return false;
    std::visit([this](auto&& message) { on(std::move(message)); }, std::move(*m));
    return true;
  }
  // Blocks until the browser answers this one. Nothing comes if it has gone; then nothing is accepted.
  UserAnswered askUser(AskUser m) override {
    const uint32_t request = m.request;
    browser_.send(std::move(m));
    for (;;) {
      auto answer = browser_.waitFor<UserAnswered>(std::chrono::hours(24));
      if (!answer) return {request, false};
      if (answer->request == request) return *answer;
    }
  }
  void followLink(FollowLink link) override {
    if (link.url.size() < kMaxMessageSize / 2) browser_.send(std::move(link));
  }
  void askForFiles(AskForFiles m) override { browser_.send(std::move(m)); }
  void askClipboard(AskClipboard m) override { browser_.send(m); }
  void saveBytes(const std::string& name, const std::string& type, std::string_view bytes) override {
    if (bytes.size() > kMaxSavedBytes) return console("error", "This is too large to be saved.");
    SaveBytes m{.fileName = shortened(name, 1000), .type = shortened(type, 200), .bytes = {}};
    m.bytes.push_back(SharedBlob::create({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}));
    browser_.send(std::move(m));
  }
  void wentToPart(WentToPart m) override {
    if (m.url.size() < kMaxMessageSize / 2) browser_.send(std::move(m));
  }
  void goInHistory(int offset) override { browser_.send(GoInHistory{offset}); }
  void setTextInput(bool isOn, const gfx::Rect& field) override { browser_.send(SetTextInput{isOn, field}); }
  void setClipboard(const std::string& text) override { browser_.send(SetClipboard{shortened(text, kMaxMessageSize / 2)}); }
  void console(const std::string& level, const std::string& text) override {
    browser_.send(ConsoleMessage{level, shortened(text, 4000)});
  }

  // A page without a network process has no cookies.
  std::string cookies(const std::string& url, DocumentId document) override {
    network_->send(GetCookies{url, document});
    auto answer = network_->waitFor<Cookies>();
    return answer ? std::move(answer->text) : "";
  }
  void broadcast(const std::string& name, const std::string& message) override {
    if (std::max(name.size(), message.size()) <= kMaxBroadcast) browser_.send(Broadcast{Bytes::of(name), Bytes::of(message)});
  }
  void setCookie(const std::string& url, const std::string& cookie, DocumentId document) override {
    if (url.size() + cookie.size() < kMaxMessageSize / 2) network_->send(SetCookie{url, cookie, document});
  }
  bindings::StorageArea* storage(bool isSession) override { return isSession ? &sessionStorage_ : &localStorage_; }
  void setTitle(const std::string& title) override { browser_.send(TitleChanged{title.substr(0, 1000)}); }
  void setCursor(Cursor cursor) override { browser_.send(SetCursor{cursor}); }
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override {
    loop_.addTimer(delay, std::move(task));
  }
  bool hasServiceWorkers() override { return true; }
  bindings::Poster poster() override {
    return [this](std::function<void()> task) { loop_.post(std::move(task)); };
  }
  renderer::RemotePorts& remotePorts() override { return remotePorts_; }
  renderer::CacheRouter& cacheRouter() override { return cacheRouter_; }
  void toBrowser(RendererToBrowser m) override {
    std::visit([this](auto&& message) { browser_.send(std::move(message)); }, std::move(m));
  }

  // Only one frame at a time is under way, so whatever happens meanwhile ends
  // up in a single next one.
  void scheduleFrame() override {
    if (!gpu_) return;  // a worker host paints nothing, and has no GPU to paint with
    if (frameInFlight_) {
      wantsFrame_ = true;
    } else if (!frameScheduled_) {
      frameScheduled_ = true;
      loop_.post([this] {
        frameScheduled_ = false;
        paint();
      });
    }
  }

  void paint() {
    if (!gpu_) return;
    // Painting may itself have asked for another frame.
    if (frameInFlight_) {
      wantsFrame_ = true;
      return;
    }
    if (auto frame = page_->paint()) {
      frameInFlight_ = true;
      painted_ = {viewport_.width, viewport_.height, page_->scrollX(), page_->scrollY()};
      gpu_->send(SubmitFrame{gfx::packFrame(std::move(*frame))});
    } else {
      reportLoaded();
    }
  }

  void onFrameDone() {
    if (!std::exchange(frameInFlight_, false)) return;
    browser_.send(painted_);
    if (std::exchange(wantsFrame_, false)) {
      scheduleFrame();
    } else {
      reportLoaded();
    }
  }

  static std::string shortened(const std::string& s, size_t most) {
    size_t end = std::min(s.size(), most);
    while (end > 0 && end < s.size() && (static_cast<uint8_t>(s[end]) & 0xC0) == 0x80) --end;
    return s.substr(0, end);
  }

  std::optional<StorageContents> loadStorage(bool isSession) {
    browser_.send(GetStorage{isSession});
    return browser_.waitFor<StorageContents>();
  }
  void changeStorage(ChangeStorage m) {
    browser_.send(std::move(m));
    if (++storageChanges_ % 256 != 0) return;
    browser_.send(SyncStorage{});
    browser_.waitFor<StorageSynced>();
  }

  // The browser may end this process as soon as it has Unloaded, so what is queued for the network process (beacons,
  // for one) goes out first. The browser waits only 500 ms, so this gives up after 300. Waiting on the channel
  // flushes its queue and runs no handler, unlike running the event loop here.
  void sendQueued() {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (network_ && network_->queued() > 0 && std::chrono::steady_clock::now() < end) {
      network_->waitFor<Cookies>(std::chrono::milliseconds(10));
    }
  }

  void reportLoaded() {
    if (!page_->isComplete() || std::exchange(isLoaded_, true)) return;
    browser_.send(Loaded{});
  }

  EventLoop loop_;
  Channel<BrowserToRenderer, RendererToBrowser> browser_;
  // One for the whole process, as the numbers of its ports are its own. Destroyed after page_, whose ports
  // post what they release, and before browser_ and loop_, which those posts need.
  renderer::RemotePorts remotePorts_{[this](std::function<void()> task) { loop_.post(std::move(task)); },
                                     [this](RendererToBrowser m) { toBrowser(std::move(m)); }};
  renderer::CacheRouter cacheRouter_{[this](RendererToBrowser m) { toBrowser(std::move(m)); }};
  // Every fetch of the process goes through here; see FetchRouter. The network channel is made when the page starts.
  renderer::FetchRouter fetches_{{
      .toNetwork = [this](RendererToNetwork m) { network_->send(std::move(m)); },
      .toBrowser = [this](RendererToBrowser m) { toBrowser(std::move(m)); },
      .toPage = [this](NetworkToRenderer m) { deliverFetch(std::move(m)); },
      .post = [this](std::function<void()> task) { loop_.post(std::move(task)); },
  }};
  std::unique_ptr<Channel<GpuToRenderer, RendererToGpu>> gpu_;
  std::unique_ptr<Channel<NetworkToRenderer, RendererToNetwork>> network_;
  std::unique_ptr<Channel<DecoderToRenderer, RendererToDecoder>> decoder_;
  renderer::StorageCopy localStorage_{false, [this] { return loadStorage(false); }, [this](ChangeStorage m) { changeStorage(std::move(m)); }};
  renderer::StorageCopy sessionStorage_{true, [this] { return loadStorage(true); }, [this](ChangeStorage m) { changeStorage(std::move(m)); }};
  std::unique_ptr<renderer::Page> page_;
  Viewport viewport_;
  Painted painted_;
  SocketId nextSocket_ = 1;
  std::set<SocketId> openSockets_;
  uint32_t storageChanges_ = 0;
  bool frameScheduled_ = false;
  bool frameInFlight_ = false;
  bool wantsFrame_ = false;
  bool isLoaded_ = false;
};

}  // namespace

int main(int argc, char** argv) {
  const bool sandboxed = !(argc > 1 && std::string_view(argv[1]) == "--no-sandbox");
  js::Heap::prepareForSandbox();
  if (sandboxed) sandbox::enter(sandbox::Policy::Renderer);
  RendererProcess().run();
}
