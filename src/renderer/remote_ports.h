#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>

#include "bindings/context.h"
#include "bindings/messages.h"
#include "ipc/messages.h"

// The ports of one page whose other end is in another process. The browser process knows which two
// ends belong together and passes the messages on. Here, such an end is a forwarded PortEnd (see
// bindings/messages.h): what is sent to it goes to the browser under its number, and what comes from the
// browser under that number goes to its peer, which scripts have.
namespace twb::renderer {

class RemotePorts {
 public:
  using Send = std::function<void(ipc::RendererToBrowser)>;
  // `post` runs a task on the thread of the page; `send` gives a message to the browser.
  RemotePorts(bindings::Poster post, Send send);
  ~RemotePorts();
  RemotePorts(const RemotePorts&) = delete;
  RemotePorts& operator=(const RemotePorts&) = delete;

  // A number for a port that this process opens itself. They count upwards from 1.
  ipc::PortId newNumber() { return ++last_; }
  // Makes `end` the port with `number`, whose peer is the one that scripts hold. `onFailed` runs when the
  // browser says that the worker behind it could not be loaded. Runs on the thread of the page.
  void bridge(const std::shared_ptr<bindings::PortEnd>& end, ipc::PortId number, std::function<void()> onFailed = {});
  // The rest comes from the browser, on the thread of the page.
  void onPortMessage(const ipc::PortMessage& m);
  void onPortClosed(const ipc::PortClosed& m);
  void onWorkerFailed(const ipc::WorkerFailed& m);

 private:
  // Makes `end` forwarded under `number`. What was waiting for it is returned, to be sent after the message that gives it.
  std::deque<bindings::Message> attach(const std::shared_ptr<bindings::PortEnd>& end, ipc::PortId number);
  // Sends what the page has sent to a port that is forwarded. On the thread of the page.
  void sendOut(ipc::PortId number, bindings::Message m);
  // Nobody has the end on this side any more.
  void closeLocal(ipc::PortId number);

  const bindings::Poster post_;
  const Send send_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);  // what the tasks check
  // What is still open: the forwarded end of each, which keeps its peer's `other` alive.
  std::map<ipc::PortId, std::shared_ptr<bindings::PortEnd>> ends_;
  std::map<ipc::PortId, std::function<void()>> onFailed_;
  ipc::PortId last_ = 0;
};

}  // namespace twb::renderer
