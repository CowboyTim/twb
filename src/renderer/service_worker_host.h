#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bindings/context.h"
#include "bindings/service_worker.h"
#include "ipc/service_worker_messages.h"
#include "url/url.h"

// The host side of service workers, in the renderer. A host is an empty page (as for shared workers) whose one worker
// runs the script of a service worker on a thread of its own. What the worker says to the browser goes through the page;
// see service_worker_host.cc.
namespace twb::renderer {

// The worker's side of the ServiceWorkerClient of its context: the document is the worker itself, number 0. Used on the
// thread of the worker only. The ports of a message are numbered by the page, in the task that sends the message: see
// numbersOf().
class ServiceSide final : public bindings::ServiceWorkerClient {
 public:
  struct Hooks {
    // To the browser, through the page, in order: the message, and the ends of the ports that it carries.
    std::function<void(ipc::RendererToBrowser, std::vector<std::shared_ptr<bindings::PortEnd>> ends)> send;
    std::function<bool(const std::string& url)> mayLoad;
    // The install of this worker has failed; the browser is told by the page.
    std::function<void()> failInstall;
  };
  explicit ServiceSide(Hooks hooks) : hooks_(std::move(hooks)) {}

  // Before an event whose ports are `ends`, numbered as `numbers`: they are what endsOf() gives for those numbers.
  void setEnds(std::vector<uint32_t> numbers, std::vector<std::shared_ptr<bindings::PortEnd>> ends);
  void failInstall() { hooks_.failInstall(); }

  uint32_t document() override { return 0; }
  // Sends the message with the ports that numbersOf() was last given for it.
  void send(ipc::RendererToBrowser message) override { hooks_.send(std::move(message), std::exchange(pending_, {})); }
  bool mayLoadWorker(const std::string& url) override { return hooks_.mayLoad(url); }
  // Keeps `ends` for the next send(), and returns placeholder numbers, which the page replaces with the real ones. The
  // real numbers are taken and sent on the page's thread in the same task, so that no other port can get a number between.
  std::vector<uint32_t> numbersOf(const std::vector<std::shared_ptr<bindings::PortEnd>>& ends) override;
  std::vector<std::shared_ptr<bindings::PortEnd>> endsOf(const std::vector<uint32_t>& numbers) override;

 private:
  Hooks hooks_;
  std::vector<uint32_t> numbers_;
  std::vector<std::shared_ptr<bindings::PortEnd>> ends_;
  std::vector<std::shared_ptr<bindings::PortEnd>> pending_;  // of the message that is sent next
};

// A host's start of its service worker, held until the imports that the browser sends with it are all there.
struct ServiceWorkerStart {
  url::Url url;
  bool isModule = false;
  ipc::ServiceWorkerId worker = 0;
  std::string source;  // of the script, as the browser has it
  std::string policy;  // the Content-Security-Policy of the script, one per line
  std::string referrerPolicy;
  ipc::RegistrationInfo registration;
  uint32_t expected = 0;  // imports that come
  uint32_t received = 0;
  std::map<std::string, std::string> imports;  // by URL, as the browser has them; too large ones are left out
  bindings::WorkerHandler handler;
};

}  // namespace twb::renderer
