#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <vector>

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
  // For a message that is sent with ports: the numbers of `ends`, which are made forwarded here. What is sent on these
  // ports from now on is held until releaseDeferred(), which the sender calls once the message that carries them is sent.
  std::vector<ipc::PortId> numbersOf(const std::vector<std::shared_ptr<bindings::PortEnd>>& ends);
  // The ends for numbers that came with a message: forwarded here, and each is returned for the script to hold.
  std::vector<std::shared_ptr<bindings::PortEnd>> endsOf(const std::vector<ipc::PortId>& numbers);
  // Sends what numbersOf() held back, in order.
  void releaseDeferred();
  // Closes the ports with these numbers at the browser, for a message that could not be delivered.
  void closeNumbers(const std::vector<ipc::PortId>& numbers);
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
  // Removes what is kept for `number` from ends_ and numberOf_. Returns false if it was not open.
  bool forget(ipc::PortId number);

  const bindings::Poster post_;
  const Send send_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);  // what the tasks check
  // What is still open: the forwarded end of each, which keeps its peer's `other` alive.
  std::map<ipc::PortId, std::shared_ptr<bindings::PortEnd>> ends_;
  // The number of each forwarded end, the reverse of ends_. Only for the ends in ends_.
  std::map<const bindings::PortEnd*, ipc::PortId> numberOf_;
  std::map<ipc::PortId, std::function<void()>> onFailed_;
  // What numbersOf() has held back, per number, until releaseDeferred().
  std::map<ipc::PortId, std::deque<bindings::Message>> deferred_;
  ipc::PortId last_ = 0;
};

}  // namespace twb::renderer
