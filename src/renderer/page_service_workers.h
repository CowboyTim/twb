#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "bindings/service_worker.h"
#include "ipc/messages.h"
#include "ipc/network_messages.h"

namespace twb::renderer {

class Page;

// What a document says to the browser about its service workers, through its page. The page keeps one of these for as
// long as it lives; the copy of the service workers of its context refers to it, so it may be used after the page is
// gone, and then it does nothing.
class PageServiceWorkers final : public bindings::ServiceWorkerClient {
 public:
  PageServiceWorkers(Page& page, ipc::DocumentId document);

  uint32_t document() override { return document_; }
  void send(ipc::RendererToBrowser message) override;
  bool mayLoadWorker(const std::string& url) override;
  std::vector<uint32_t> numbersOf(const std::vector<std::shared_ptr<bindings::PortEnd>>& ends) override;
  std::vector<std::shared_ptr<bindings::PortEnd>> endsOf(const std::vector<uint32_t>& numbers) override;

 private:
  Page* page_;
  std::weak_ptr<int> alive_;  // of the page: expires with it, and then page_ must not be used
  ipc::DocumentId document_;
};

}  // namespace twb::renderer
